// SPDX-License-Identifier: GPL-2.0-only
/*
 * QMAP v5 receive coalescing, based on the Qualcomm RMNET implementation.
 * Copyright (c) 2013-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023-2024 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/if_rmnet.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ip6_checksum.h>

#include "rmnet_map.h"

struct rmnet_coal_flow {
	u16 ip_len;
	u16 hdr_len;
	u8 protocol;
	bool ipv6;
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
			     bool last)
{
	unsigned int l4_len = skb->len - flow->ip_len;
	void *l4 = skb->data + flow->ip_len;
	__sum16 *check;
	__wsum sum;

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
		sum = csum_partial(l4, l4_len, 0);
		*check = csum_ipv6_magic(&ip6h->saddr, &ip6h->daddr, l4_len,
					flow->protocol, sum);
	} else {
		struct iphdr *iph = (void *)skb->data;

		iph->tot_len = htons(skb->len);
		iph->id = htons(ntohs(iph->id) + index);
		ip_send_check(iph);
		if (flow->protocol == IPPROTO_UDP && !*check)
			return;
		*check = 0;
		sum = csum_partial(l4, l4_len, 0);
		*check = csum_tcpudp_magic(iph->saddr, iph->daddr, l4_len,
					  flow->protocol, sum);
	}

	if (flow->protocol == IPPROTO_UDP && !*check)
		*check = CSUM_MANGLED_0;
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
					 index + 1 == num_packets);
			__skb_queue_tail(list, packet);
		}
	}

	return 0;
}
