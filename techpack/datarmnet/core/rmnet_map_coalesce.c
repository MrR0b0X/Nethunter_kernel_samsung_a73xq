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

		if (len - flow->ip_len < sizeof(*th) || th->doff < 5)
			return -EINVAL;
		flow->hdr_len = flow->ip_len + th->doff * 4;
		break;
	}
	case IPPROTO_UDP: {
		const struct udphdr *uh = (const void *)(data + flow->ip_len);

		if (len - flow->ip_len < sizeof(*uh) || (flow->ipv6 && !uh->check))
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

static struct sk_buff *rmnet_coal_gso(struct net_device *dev,
				     const struct rmnet_coal_flow *flow,
				     const u8 *data, u16 len,
				     u16 gso_size, u8 gso_segs)
{
	struct sk_buff *skb;

	skb = netdev_alloc_skb_ip_align(dev, len);
	if (!skb)
		return NULL;

	skb_put_data(skb, data, len);
	rmnet_coal_fixup(skb, flow, 0, 0, true, true);
	if (flow->protocol == IPPROTO_UDP)
		skb_shinfo(skb)->gso_type = SKB_GSO_UDP_L4;
	else
		skb_shinfo(skb)->gso_type = flow->ipv6 ? SKB_GSO_TCPV6 : SKB_GSO_TCPV4;
	skb_shinfo(skb)->gso_size = gso_size;
	skb_shinfo(skb)->gso_segs = gso_segs;
	return skb;
}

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

	/* A single NLO describes equal-sized segments with a common header. */
	if (num_nlos == 1 && payload_len && !flow.udp_zero_csum &&
	    (coal->nlo_info & MAPV5_COAL_CSUM_VALID) &&
	    !coal->nlo[0].csum_error_bitmap &&
	    (READ_ONCE(skb->dev->features) & NETIF_F_GRO_HW)) {
		packet = rmnet_coal_gso(skb->dev, &flow, data, len,
				       payload_len / num_packets, num_packets);
		if (packet) {
			__skb_queue_tail(list, packet);
			return 0;
		}
	}

	offset = 0;
	for (i = 0; i < num_nlos; i++) {
		const struct rmnet_map_v5_nlo *nlo = &coal->nlo[i];
		unsigned int pkt_len = ntohs(nlo->pkt_len);
		unsigned int size = pkt_len - flow.hdr_len;
		unsigned int j;

		for (j = 0; j < nlo->num_packets; j++, index++, offset += size) {
			/* Only rebuild checksums for packets the modem validated. */
			if (nlo->csum_error_bitmap & BIT(j))
				continue;
			packet = netdev_alloc_skb_ip_align(skb->dev, pkt_len);
			if (!packet) {
				__skb_queue_purge(list);
				return -ENOMEM;
			}
			skb_put_data(packet, data, flow.hdr_len);
			skb_put_data(packet, data + flow.hdr_len + offset, size);
			rmnet_coal_fixup(packet, &flow, offset, index,
					 index + 1 == num_packets, false);
			__skb_queue_tail(list, packet);
		}
	}

	return 0;
}
