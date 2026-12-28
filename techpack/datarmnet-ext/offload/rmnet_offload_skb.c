// SPDX-License-Identifier: GPL-2.0-only

#include <linux/if_ether.h>
#include <linux/netdevice.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <net/ip.h>
#include <net/ipv6.h>

#include "rmnet_descriptor.h"
#include "rmnet_handlers.h"
#include "rmnet_map.h"

struct rmnet_frag_descriptor *rmnet_offload_describe(struct sk_buff *skb)
{
	struct rmnet_frag_descriptor *desc;
	unsigned int ip_len, trans_len;
	u8 version, protocol;

	if (skb_shared(skb) || skb_is_nonlinear(skb) || skb_is_gso(skb) || skb->sk ||
	    skb->encapsulation || skb_zcopy(skb) || skb->ip_summed != CHECKSUM_UNNECESSARY)
		return NULL;

	switch (skb->protocol) {
	case htons(ETH_P_IP): {
		const struct iphdr *iph = (const void *)skb->data;

		if (skb->len < sizeof(*iph) || iph->version != 4 || iph->ihl != 5 ||
		    ip_is_fragment(iph) || skb->len != ntohs(iph->tot_len) ||
		    ip_fast_csum(iph, iph->ihl))
			return NULL;
		ip_len = sizeof(*iph);
		version = 4;
		protocol = iph->protocol;
		break;
	}
	case htons(ETH_P_IPV6): {
		const struct ipv6hdr *ip6h = (const void *)skb->data;

		if (skb->len < sizeof(*ip6h) || ip6h->version != 6 ||
		    skb->len != sizeof(*ip6h) + ntohs(ip6h->payload_len))
			return NULL;
		ip_len = sizeof(*ip6h);
		version = 6;
		protocol = ip6h->nexthdr;
		break;
	}
	default:
		return NULL;
	}

	switch (protocol) {
	case IPPROTO_TCP: {
		const struct tcphdr *th = (const void *)(skb->data + ip_len);

		if (skb->len < ip_len + sizeof(*th) || th->doff < 5)
			return NULL;
		trans_len = th->doff * 4;
		break;
	}
	case IPPROTO_UDP: {
		const struct udphdr *uh = (const void *)(skb->data + ip_len);

		if (skb->len < ip_len + sizeof(*uh) || !uh->check ||
		    skb->len - ip_len != ntohs(uh->len))
			return NULL;
		trans_len = sizeof(*uh);
		break;
	}
	default:
		return NULL;
	}
	if (skb->len <= ip_len + trans_len || skb->len > U16_MAX)
		return NULL;

	desc = kzalloc_obj(*desc, GFP_ATOMIC);
	if (!desc)
		return NULL;
	INIT_LIST_HEAD(&desc->list);
	desc->skb = skb;
	desc->len = skb->len;
	desc->ip_len = ip_len;
	desc->trans_len = trans_len;
	desc->ip_proto = version;
	desc->trans_proto = protocol;
	return desc;
}

void *rmnet_frag_header_ptr(struct rmnet_frag_descriptor *desc, u32 off, u32 len, void *buf)
{
	if (off > desc->len || len > desc->len - off)
		return NULL;

	return skb_header_pointer(desc->skb, off, len, buf);
}

int rmnet_frag_descriptor_add_frags_from(struct rmnet_frag_descriptor *to,
					struct rmnet_frag_descriptor *from, u32 off, u32 len)
{
	struct sk_buff *head = to->skb;
	struct sk_buff *payload = from->skb;
	bool fixed_id = false;

	if (!len || off != from->ip_len + from->trans_len || off > payload->len ||
	    len != payload->len - off || len != to->gso_size ||
	    head->len + len > U16_MAX || head->pp_recycle != payload->pp_recycle)
		return -EINVAL;

	if (to->ip_proto == 4) {
		const struct iphdr *first = (const void *)head->data;
		const struct iphdr *next = (const void *)payload->data;

		fixed_id = to->trans_proto == IPPROTO_TCP &&
			   (first->frag_off & htons(IP_DF)) && first->id == next->id;
		if ((to->gso_segs > 1 && fixed_id != to->fixed_id) ||
		    (!fixed_id && ntohs(next->id) != (u16)(ntohs(first->id) + to->gso_segs)))
			return -EINVAL;
	} else {
		const struct ipv6hdr *first = (const void *)head->data;
		const struct ipv6hdr *next = (const void *)payload->data;

		if (first->hop_limit != next->hop_limit ||
		    ip6_flowinfo(first) != ip6_flowinfo(next))
			return -EINVAL;
	}

	if (to->trans_proto == IPPROTO_TCP) {
		const struct tcphdr *first = (const void *)(head->data + to->ip_len);
		const struct tcphdr *next = (const void *)(payload->data + from->ip_len);

		if (first->ack_seq != next->ack_seq || tcp_flag_word(first) != tcp_flag_word(next) ||
		    first->urg_ptr != next->urg_ptr)
			return -EINVAL;
	}

	/* The engine retains ownership of both descriptors on failure. */
	if (skb_unclone(head, GFP_ATOMIC))
		return -ENOMEM;

	if (!skb_pull(payload, off))
		return -EINVAL;
	payload->next = NULL;
	if (to->tail)
		to->tail->next = payload;
	else
		skb_shinfo(head)->frag_list = payload;

	to->tail = payload;
	to->fixed_id = fixed_id;
	from->skb = NULL;
	head->len += len;
	head->data_len += len;
	head->truesize += payload->truesize;
	to->len = head->len;
	return 0;
}

void rmnet_recycle_frag_descriptor(struct rmnet_frag_descriptor *desc)
{
	list_del_init(&desc->list);
	consume_skb(desc->skb);
	kfree(desc);
}

void rmnet_frag_deliver(struct rmnet_frag_descriptor *desc)
{
	struct sk_buff *skb = desc->skb;

	if (desc->hash)
		skb_set_hash(skb, desc->hash, PKT_HASH_TYPE_L4);
	if (desc->gso_segs > 1) {
		skb_set_transport_header(skb, desc->ip_len);
		rmnet_map_gso_complete(skb, desc->ip_len, desc->ip_proto, desc->trans_proto,
				       desc->gso_size, desc->gso_segs);
		if (desc->fixed_id)
			skb_shinfo(skb)->gso_type |= SKB_GSO_TCP_FIXEDID;
	}

	list_del_init(&desc->list);
	kfree(desc);
	rmnet_receive_skb(skb);
}
