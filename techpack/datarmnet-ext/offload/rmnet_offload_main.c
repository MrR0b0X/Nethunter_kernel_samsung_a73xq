/* Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 * Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#include <linux/compiler.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/jhash.h>
#include <linux/spinlock.h>
#include "rmnet_descriptor.h"
#include "rmnet_handlers.h"
#include "rmnet_map.h"
#include "rmnet_offload_main.h"
#include "rmnet_offload_state.h"
#include "rmnet_offload_engine.h"
#include "rmnet_offload_stats.h"
static const char*DATARMNET9be3ddbe97[]__always_unused={
"\x49\x35\x39\x30\x66\x36\x32\x30\x63\x65\x61\x33\x37\x37\x30\x65\x66\x62\x38\x62\x63\x33\x31\x39\x65\x33\x61\x30\x33\x32\x32\x62\x62\x63\x38\x61\x63\x61\x66\x38\x35"
,
"\x49\x33\x38\x33\x35\x64\x61\x37\x38\x66\x30\x33\x30\x63\x31\x37\x35\x62\x62\x36\x63\x65\x31\x35\x63\x62\x63\x62\x37\x33\x63\x35\x30\x32\x37\x32\x64\x64\x37\x66\x32"
,
"\x49\x37\x32\x31\x62\x64\x36\x39\x35\x32\x31\x66\x65\x34\x61\x61\x38\x64\x61\x65\x62\x65\x66\x62\x32\x38\x30\x64\x38\x64\x31\x35\x30\x39\x66\x39\x31\x65\x36\x37\x33"
,
"\x49\x36\x64\x36\x66\x39\x32\x35\x66\x33\x65\x33\x32\x31\x65\x31\x32\x32\x38\x64\x33\x38\x37\x33\x66\x63\x37\x38\x32\x31\x38\x62\x61\x39\x30\x65\x39\x34\x35\x30\x36"
,
"\x49\x36\x61\x62\x39\x37\x30\x65\x36\x62\x65\x65\x34\x33\x39\x34\x63\x36\x31\x30\x33\x38\x31\x62\x62\x38\x39\x66\x36\x33\x36\x31\x61\x34\x66\x30\x33\x36\x63\x66\x30"
,
"\x49\x38\x63\x31\x65\x62\x39\x62\x63\x35\x37\x36\x33\x33\x66\x34\x33\x63\x30\x38\x64\x32\x66\x62\x35\x35\x37\x32\x37\x34\x65\x61\x33\x31\x36\x65\x35\x66\x61\x30\x63"
,
"\x49\x30\x64\x64\x66\x33\x66\x66\x30\x34\x36\x66\x31\x62\x39\x33\x66\x63\x31\x39\x62\x62\x38\x35\x62\x31\x38\x64\x30\x34\x30\x63\x33\x34\x33\x62\x39\x39\x66\x37\x33"
,
"\x49\x33\x62\x36\x31\x30\x37\x35\x34\x33\x32\x32\x61\x66\x30\x39\x30\x66\x65\x39\x61\x65\x31\x34\x61\x61\x31\x38\x61\x35\x33\x34\x30\x66\x62\x61\x38\x36\x36\x64\x62"
,
"\x49\x35\x31\x34\x36\x62\x33\x61\x30\x31\x36\x65\x66\x36\x35\x62\x33\x65\x36\x34\x35\x31\x33\x38\x64\x31\x34\x38\x31\x66\x37\x35\x35\x63\x66\x31\x31\x33\x34\x61\x32"
,
"\x49\x63\x62\x64\x62\x30\x34\x62\x62\x62\x38\x31\x61\x32\x36\x62\x61\x32\x62\x37\x31\x64\x37\x64\x39\x34\x35\x66\x62\x30\x39\x34\x61\x65\x39\x63\x37\x63\x64\x35\x30"
,
"\x49\x39\x35\x33\x30\x37\x35\x62\x30\x62\x36\x66\x65\x62\x34\x39\x33\x61\x35\x32\x61\x33\x36\x64\x33\x33\x32\x65\x63\x65\x35\x62\x64\x66\x35\x37\x31\x65\x34\x65\x36"
,
"\x49\x65\x32\x33\x63\x62\x66\x36\x31\x35\x35\x39\x34\x32\x35\x30\x66\x34\x31\x31\x61\x34\x66\x32\x37\x37\x66\x30\x64\x32\x35\x30\x65\x61\x61\x36\x66\x65\x64\x37\x65"
,
"\x49\x38\x32\x35\x34\x30\x39\x61\x64\x37\x64\x39\x32\x31\x66\x66\x64\x65\x38\x37\x65\x61\x34\x32\x31\x62\x30\x66\x31\x37\x36\x37\x33\x65\x63\x38\x64\x63\x30\x39\x36"
,};static DEFINE_SPINLOCK(DATARMNET0b5e447f18);static u32 DATARMNETcb7325e02d(
struct DATARMNETd812bcdbb5*DATARMNET458b70e7e5){struct DATARMNET4287f07234*
DATARMNET8814564ab9=&DATARMNET458b70e7e5->DATARMNET144d119066;__be32
DATARMNETdfd47b00ff[(0xd20+231-0xdfc)];u32 DATARMNET5ebf661879;__be16
DATARMNET08e913477e=(0xd2d+202-0xdf7),DATARMNETda7f7fa492=(0xd2d+202-0xdf7);if(
DATARMNET8814564ab9->DATARMNET7fa8b2acbf==DATARMNETa656f324b2||
DATARMNET8814564ab9->DATARMNET7fa8b2acbf==DATARMNETfd5c3d30e5){
DATARMNET08e913477e=DATARMNET8814564ab9->DATARMNETa60d2ae3f6;DATARMNETda7f7fa492
=DATARMNET8814564ab9->DATARMNET5e7452ec23;}if(DATARMNET8814564ab9->
DATARMNET388842c721==(0xd11+230-0xdf3)){DATARMNETdfd47b00ff[(0xd2d+202-0xdf7)]=
DATARMNET8814564ab9->DATARMNET0a28fa80f4;DATARMNETdfd47b00ff[(0xd26+209-0xdf6)]=
DATARMNET8814564ab9->DATARMNET1a2be7b6c2;DATARMNETdfd47b00ff[(0xd1f+216-0xdf5)]=
DATARMNET8814564ab9->DATARMNET7fa8b2acbf;DATARMNETdfd47b00ff[(0xd18+223-0xdf4)]=
DATARMNETda7f7fa492;DATARMNETdfd47b00ff[(0xd11+230-0xdf3)]=DATARMNET08e913477e;
DATARMNET5ebf661879=(0xd0a+237-0xdf2);}else{memcpy(&DATARMNETdfd47b00ff[
(0xd2d+202-0xdf7)],&DATARMNET8814564ab9->DATARMNET45ec858bc5[(0xd2d+202-0xdf7)],
sizeof(DATARMNET8814564ab9->DATARMNET45ec858bc5));memcpy(&DATARMNETdfd47b00ff[
(0xd0a+237-0xdf2)],&DATARMNET8814564ab9->DATARMNET949c2754de[(0xd2d+202-0xdf7)],
sizeof(DATARMNET8814564ab9->DATARMNET45ec858bc5));DATARMNETdfd47b00ff[
(0xd35+210-0xdff)]=DATARMNET8814564ab9->DATARMNET7fa8b2acbf;DATARMNETdfd47b00ff[
9]=DATARMNETda7f7fa492;DATARMNETdfd47b00ff[(0xd27+224-0xdfd)]=
DATARMNET08e913477e;DATARMNET5ebf661879=(0xd20+231-0xdfc);}return jhash2(
DATARMNETdfd47b00ff,DATARMNET5ebf661879,(0xd2d+202-0xdf7));}static void
DATARMNETe26a68d20e(u32 DATARMNET5affe290b8){u32 DATARMNET2991ac9aa9;if(
DATARMNET5affe290b8>50000)DATARMNET2991ac9aa9=DATARMNETa121404606;else if(
DATARMNET5affe290b8>30000)DATARMNET2991ac9aa9=DATARMNET787b04223a;else if(
DATARMNET5affe290b8>23000)DATARMNET2991ac9aa9=DATARMNET8e1480cff2;else if(
DATARMNET5affe290b8>14500)DATARMNET2991ac9aa9=DATARMNETf335e26298;else if(
DATARMNET5affe290b8>7000)DATARMNET2991ac9aa9=DATARMNET3067ea3199;else if(
DATARMNET5affe290b8>(0x5b4+1875-0x78f))DATARMNET2991ac9aa9=DATARMNETa76d93355c;
else DATARMNET2991ac9aa9=DATARMNET92f3434694;DATARMNETa00cda79d0(
DATARMNET2991ac9aa9);}

void rmnet_offload_process_desc(struct rmnet_frag_descriptor *desc)
{
	struct DATARMNETd812bcdbb5 packet = {};
	struct DATARMNET4287f07234 *headers = &packet.DATARMNET144d119066;
	const struct udphdr *ports = (const void *)(desc->skb->data + desc->ip_len);

	headers->DATARMNET388842c721 = desc->ip_proto;
	headers->DATARMNET4ca5ac9de1 = desc->ip_len;
	headers->DATARMNET7fa8b2acbf = desc->trans_proto;
	headers->DATARMNET0aeee57ceb = desc->trans_len;
	headers->DATARMNETa60d2ae3f6 = ports->source;
	headers->DATARMNET5e7452ec23 = ports->dest;
	if (desc->ip_proto == 4) {
		const struct iphdr *iph = (const void *)desc->skb->data;

		headers->DATARMNET1a2be7b6c2 = iph->daddr;
		headers->DATARMNET0a28fa80f4 = iph->saddr;
		headers->DATARMNET19b03754c4 = iph->tos;
		headers->DATARMNET57bf608183 = iph->ttl;
		headers->DATARMNETcf915688f5 = iph->frag_off;
	} else {
		const struct ipv6hdr *ip6h = (const void *)desc->skb->data;

		memcpy(headers->DATARMNET949c2754de, &ip6h->daddr, sizeof(ip6h->daddr));
		memcpy(headers->DATARMNET45ec858bc5, &ip6h->saddr, sizeof(ip6h->saddr));
		headers->DATARMNETabd58f7f89 = *(__be32 *)ip6h;
	}
	if (desc->trans_proto == IPPROTO_TCP) {
		const struct tcphdr *th = (const void *)ports;

		headers->DATARMNETbc28a5970f = ntohl(th->seq);
	}

	packet.DATARMNET719f68fb88 = desc;
	packet.DATARMNET1ef22e4c76 = desc->len - desc->ip_len - desc->trans_len;
	packet.DATARMNET645e8912b8 = DATARMNETcb7325e02d(&packet);

	DATARMNET664568fcd0();
	DATARMNETa00cda79d0(DATARMNET9b3fdb0e16);
	if (!DATARMNETfbf5798e15(&packet))
		DATARMNET19d190f2bd(&packet);
	DATARMNET6a76048590();
}

void DATARMNET664568fcd0(void)
{
	spin_lock_bh(&DATARMNET0b5e447f18);
}

void DATARMNET6a76048590(void)
{
	spin_unlock_bh(&DATARMNET0b5e447f18);
}

void DATARMNET58a244b2fe(struct rmnet_frag_descriptor *desc, u32 len)
{
	DATARMNETe26a68d20e(len);
	DATARMNETa00cda79d0(DATARMNET65843ad009);
	rmnet_frag_deliver(desc);
}

void DATARMNET19d190f2bd(struct DATARMNETd812bcdbb5 *packet)
{
	struct rmnet_frag_descriptor *desc = packet->DATARMNET719f68fb88;

	desc->hash = packet->DATARMNET645e8912b8;
	DATARMNET58a244b2fe(desc, desc->len);
}

void rmnet_offload_burst_start(u32 seq, u32 packets)
{
	struct DATARMNET74bb35b8f2 *burst = &DATARMNETc2a630b113()->DATARMNETa9f2b2f677;

	DATARMNET664568fcd0();
	if (burst->DATARMNETb165d2c5c4 && DATARMNETae70636c90())
		DATARMNETa00cda79d0(DATARMNET372ef39ae4);
	burst->DATARMNETb165d2c5c4 = true;
	burst->DATARMNETe2251ce433 = seq;
	burst->DATARMNET7f59b108db = packets;
	DATARMNET6a76048590();
}

void rmnet_offload_burst_end(u32 seq)
{
	struct DATARMNET74bb35b8f2 *burst = &DATARMNETc2a630b113()->DATARMNETa9f2b2f677;

	DATARMNET664568fcd0();
	if (burst->DATARMNETe2251ce433 != seq)
		DATARMNETa00cda79d0(DATARMNET30a4d88ea6);
	if (DATARMNETae70636c90())
		DATARMNETa00cda79d0(DATARMNETa03ed3629e);
	*burst = (struct DATARMNET74bb35b8f2){};
	DATARMNET6a76048590();
}
