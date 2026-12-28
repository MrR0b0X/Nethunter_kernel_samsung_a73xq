// SPDX-License-Identifier: GPL-2.0-only
/*
 * QMAP v5 receive coalescing, based on the Qualcomm RMNET implementation.
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/if_rmnet.h>
#include <linux/netdev_features.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>

#include "rmnet_config.h"
#include "rmnet_map.h"

#define RMNET_COAL_CLOSE_TYPE	GENMASK(3, 0)
#define RMNET_COAL_CLOSE_VALUE	GENMASK(7, 4)
#define RMNET_COAL_IP_MISS	1
#define RMNET_COAL_HW_CLOSE	3
#define RMNET_COAL_HW_EVICT	4

struct rmnet_coal_flow {
	u16 ip_len;
	u16 hdr_len;
	u8 protocol;
	bool ipv6;
	bool udp_zero_csum;
};

static int rmnet_coal_read_flow(const u8 *data, u16 len,
				struct rmnet_coal_flow *flow)
{
	switch (data[0] >> 4) {
	case 4: {
		const struct iphdr *iph = (const void *)data;

		if (len < sizeof(*iph) || iph->ihl != 5 || ip_is_fragment(iph))
			return -EINVAL;
		flow->ip_len = sizeof(*iph);
		flow->protocol = iph->protocol;
		break;
	}
	case 6: {
		const struct ipv6hdr *ip6h = (const void *)data;

		if (len < sizeof(*ip6h))
			return -EINVAL;
		flow->ip_len = sizeof(*ip6h);
		flow->protocol = ip6h->nexthdr;
		flow->ipv6 = true;
		break;
	}
	default:
		return -EINVAL;
	}

	switch (flow->protocol) {
	case IPPROTO_TCP: {
		const struct tcphdr *th = (const void *)(data + flow->ip_len);

		if (len < flow->ip_len + sizeof(*th) || th->doff < 5)
			return -EINVAL;
		flow->hdr_len = flow->ip_len + th->doff * 4;
		break;
	}
	case IPPROTO_UDP: {
		const struct udphdr *uh = (const void *)(data + flow->ip_len);

		if (len < flow->ip_len + sizeof(*uh) || (flow->ipv6 && !uh->check))
			return -EINVAL;
		flow->hdr_len = flow->ip_len + sizeof(*uh);
		flow->udp_zero_csum = !uh->check;
		break;
	}
	default:
		return -EINVAL;
	}

	return flow->hdr_len <= len ? 0 : -EINVAL;
}

static void rmnet_coal_fixup(struct sk_buff *skb,
			     const struct rmnet_coal_flow *flow,
			     unsigned int sequence_offset, unsigned int index,
			     bool last, bool partial)
{
	unsigned int l4_len = skb->len - flow->ip_len;
	void *l4 = skb->data + flow->ip_len;
	__sum16 *check;
	__wsum sum = 0;

	if (flow->protocol == IPPROTO_TCP) {
		struct tcphdr *th = l4;

		th->seq = htonl(ntohl(th->seq) + sequence_offset);
		if (!last) {
			th->fin = 0;
			th->psh = 0;
		}
		check = &th->check;
	} else {
		struct udphdr *uh = l4;

		uh->len = htons(l4_len);
		check = &uh->check;
	}

	if (flow->ipv6) {
		struct ipv6hdr *ip6h = (void *)skb->data;

		ip6h->payload_len = htons(l4_len);
		*check = 0;
		if (!partial)
			sum = csum_partial(l4, l4_len, 0);
		*check = csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr, l4_len,
					flow->protocol, sum);
	} else {
		struct iphdr *iph = (void *)skb->data;

		iph->tot_len = htons(skb->len);
		iph->id = htons(ntohs(iph->id) + index);
		ip_send_check(iph);
		if (flow->udp_zero_csum)
			return;
		*check = 0;
		if (!partial)
			sum = csum_partial(l4, l4_len, 0);
		*check = csum_tcpudp_magic(iph->saddr, iph->daddr, l4_len,
					  flow->protocol, sum);
	}

	if (partial) {
		*check = ~*check;
		skb->ip_summed = CHECKSUM_PARTIAL;
		skb->csum_start = (u8 *)l4 - skb->head;
		skb->csum_offset = (u8 *)check - (u8 *)l4;
	} else if (flow->protocol == IPPROTO_UDP && !*check) {
		*check = CSUM_MANGLED_0;
	}
}

static void rmnet_coal_set_gso(struct sk_buff *skb, const struct rmnet_coal_flow *flow,
			      u16 size, u16 packets)
{
	if (flow->protocol == IPPROTO_UDP)
		skb_shinfo(skb)->gso_type = SKB_GSO_UDP_L4;
	else
		skb_shinfo(skb)->gso_type = flow->ipv6 ? SKB_GSO_TCPV6 : SKB_GSO_TCPV4;
	skb_shinfo(skb)->gso_size = size;
	skb_shinfo(skb)->gso_segs = packets;
}

static struct sk_buff *rmnet_coal_packet(struct net_device *dev,
					const struct rmnet_coal_flow *flow,
					const u8 *data, unsigned int offset,
					unsigned int index, u16 size,
					u8 packets, bool last)
{
	unsigned int payload = size * packets;
	struct sk_buff *skb;

	skb = netdev_alloc_skb_ip_align(dev, flow->hdr_len + payload);
	if (!skb)
		return NULL;

	skb_put_data(skb, data, flow->hdr_len);
	skb_put_data(skb, data + flow->hdr_len + offset, payload);
	rmnet_coal_fixup(skb, flow, offset, index, last, packets > 1);
	if (packets > 1)
		rmnet_coal_set_gso(skb, flow, size, packets);
	return skb;
}

#if IS_ENABLED(CONFIG_RMNET_OFFLOAD)
void rmnet_map_gso_complete(struct sk_buff *skb, u16 ip_len, u8 ip_version, u8 protocol,
			    u16 size, u16 packets)
{
	struct rmnet_coal_flow flow = {
		.ip_len = ip_len,
		.protocol = protocol,
		.ipv6 = ip_version == 6,
	};

	rmnet_coal_fixup(skb, &flow, 0, 0, true, true);
	rmnet_coal_set_gso(skb, &flow, size, packets);
}
#endif

static void rmnet_coal_count(struct net_device *dev, u8 close_info,
			     u8 protocol, u16 len, unsigned int packets)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_coal_stats *stats = &priv->coal;
	u8 type = u8_get_bits(close_info, RMNET_COAL_CLOSE_TYPE);
	u8 value = u8_get_bits(close_info, RMNET_COAL_CLOSE_VALUE);

	atomic64_add(packets, &stats->coal_pkts);
	if (type == RMNET_COAL_IP_MISS)
		atomic64_inc(&stats->ip_miss);
	else if (type == RMNET_COAL_HW_CLOSE && value == RMNET_COAL_HW_EVICT)
		atomic64_inc(&stats->hw_evict);

	if (protocol == IPPROTO_TCP) {
		atomic64_inc(&stats->coal_tcp);
		atomic64_add(len, &stats->coal_tcp_bytes);
	} else if (protocol == IPPROTO_UDP) {
		atomic64_inc(&stats->coal_udp);
		atomic64_add(len, &stats->coal_udp_bytes);
	}
}

int rmnet_map_coalesce(struct sk_buff *skb, u16 len, struct sk_buff_head *list)
{
	const struct rmnet_map_v5_coal_header *coal;
	const unsigned int map_len = sizeof(struct rmnet_map_header) +
				     sizeof(*coal);
	struct rmnet_coal_flow flow = {};
	unsigned int payload_len, offset = 0, index = 0, num_packets = 0;
	struct sk_buff *packet;
	u8 num_nlos, i;
	const u8 *data;
	bool gro;

	if (!len || skb_headlen(skb) < map_len + len)
		return -EINVAL;

	coal = (const void *)(skb->data + sizeof(struct rmnet_map_header));
	data = skb->data + map_len;
	num_nlos = u8_get_bits(coal->nlo_info, MAPV5_COAL_NLOS_MASK);
	if (!num_nlos || num_nlos > ARRAY_SIZE(coal->nlo))
		return -EINVAL;

	/* The modem sometimes reports a false checksum error on a lone packet.
	 * Pass its original headers and checksum to the network stack.
	 */
	if (num_nlos == 1 && coal->nlo[0].num_packets == 1) {
		if (ntohs(coal->nlo[0].pkt_len) != len)
			return -EINVAL;
		/* The stock driver classifies only frames it needs to segment. */
		rmnet_coal_count(skb->dev, coal->close_info, 0, len, 1);
		packet = skb_clone(skb, GFP_ATOMIC);
		if (!packet)
			return -ENOMEM;
		skb_pull(packet, map_len);
		skb_trim(packet, len);
		packet->ip_summed = CHECKSUM_NONE;
		packet->csum_level = 0;
		__skb_queue_tail(list, packet);
		return 0;
	}

	if (rmnet_coal_read_flow(data, len, &flow))
		return -EINVAL;

	/* Each NLO length includes the shared IP and transport headers. */
	payload_len = len - flow.hdr_len;
	for (i = 0; i < num_nlos; i++) {
		const struct rmnet_map_v5_nlo *nlo = &coal->nlo[i];
		unsigned int pkt_len = ntohs(nlo->pkt_len);

		if (!nlo->num_packets || nlo->num_packets > RMNET_MAP_V5_NLO_PACKETS ||
		    pkt_len < flow.hdr_len)
			return -EINVAL;

		offset += (pkt_len - flow.hdr_len) * nlo->num_packets;
		num_packets += nlo->num_packets;
	}
	if (offset != payload_len)
		return -EINVAL;
	rmnet_coal_count(skb->dev, coal->close_info, flow.protocol, len, num_packets);

	gro = !flow.udp_zero_csum && (coal->nlo_info & MAPV5_COAL_CSUM_VALID) &&
	      (READ_ONCE(skb->dev->features) & NETIF_F_GRO_HW);

	offset = 0;
	for (i = 0; i < num_nlos; i++) {
		const struct rmnet_map_v5_nlo *nlo = &coal->nlo[i];
		unsigned int pkt_len = ntohs(nlo->pkt_len);
		unsigned int size = pkt_len - flow.hdr_len;
		unsigned int j;

		for (j = 0; j < nlo->num_packets;) {
			u8 packets = 1;

			/* Only rebuild checksums for packets the modem validated. */
			if (nlo->csum_error_bitmap & BIT(j)) {
				j++;
				index++;
				offset += size;
				continue;
			}

			/* GRO can keep each run of equal-sized, valid segments. */
			while (gro && size && j + packets < nlo->num_packets &&
			       !(nlo->csum_error_bitmap & BIT(j + packets)))
				packets++;

			packet = rmnet_coal_packet(skb->dev, &flow, data, offset,
						   index, size, packets,
						   index + packets == num_packets);
			if (!packet && packets > 1) {
				packets = 1;
				packet = rmnet_coal_packet(skb->dev, &flow, data, offset,
							   index, size, packets,
							   index + packets == num_packets);
			}
			if (!packet)
				goto no_memory;
			__skb_queue_tail(list, packet);
			j += packets;
			index += packets;
			offset += size * packets;
		}
	}

	return 0;

no_memory:
	__skb_queue_purge(list);
	return -ENOMEM;
}
