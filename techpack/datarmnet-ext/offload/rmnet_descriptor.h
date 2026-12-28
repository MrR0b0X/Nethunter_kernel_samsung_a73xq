/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _RMNET_OFFLOAD_DESCRIPTOR_H_
#define _RMNET_OFFLOAD_DESCRIPTOR_H_

#include <linux/skbuff.h>

/* Qualcomm's flow engine stores packet metadata with each queued skb. */
struct rmnet_frag_descriptor {
	struct list_head list;
	struct sk_buff *skb;
	struct sk_buff *tail;
	u32 len;
	u32 hash;
	u16 gso_size;
	u16 gso_segs;
	u16 ip_len;
	u16 trans_len;
	u8 ip_proto;
	u8 trans_proto;
	bool fixed_id;
};

struct rmnet_frag_descriptor *rmnet_offload_describe(struct sk_buff *skb);
void *rmnet_frag_header_ptr(struct rmnet_frag_descriptor *desc, u32 off, u32 len, void *buf);
int rmnet_frag_descriptor_add_frags_from(struct rmnet_frag_descriptor *to,
					struct rmnet_frag_descriptor *from, u32 off, u32 len);
void rmnet_recycle_frag_descriptor(struct rmnet_frag_descriptor *desc);
void rmnet_frag_deliver(struct rmnet_frag_descriptor *desc);

#endif
