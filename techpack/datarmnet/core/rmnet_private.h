/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, 2016-2018 The Linux Foundation. All rights reserved.
 */

#ifndef _RMNET_PRIVATE_H_
#define _RMNET_PRIVATE_H_

#include <linux/if_link.h>

#define RMNET_MAX_PACKET_SIZE      16384
#define RMNET_DFLT_PACKET_SIZE     1500
#define RMNET_NEEDED_HEADROOM      16
#define RMNET_TX_QUEUE_LEN         1000
#define RMNET_MAX_AGG_FRAMES       64U
#define RMNET_MAX_AGG_BYTES        32768U

#define RMNET_EGRESS_FORMAT_AGGREGATION BIT(31)
#define RMNET_INGRESS_FORMAT_DL_MARKER_V2 BIT(29)
#define RMNET_INGRESS_FORMAT_PS BIT(27)
#define RMNET_FORMAT_PS_NOTIF BIT(26)

/* Replace skb->dev to a virtual rmnet device and pass up the stack */
#define RMNET_EPMODE_VND (1)
/* Pass the frame directly to another device with dev_queue_xmit() */
#define RMNET_EPMODE_BRIDGE (2)

/* Qualcomm's userspace uses bit 6 for MAPv5 TX and bit 5 for MAPv5 RX.
 * Its bit 4 enables receive coalescing, which also uses MAPv5.
 */
#define RMNET_FLAGS_STOCK_EGRESS_MAP_CKSUMV5 BIT(6)

static inline bool rmnet_map_v5_rx(u32 format)
{
	if (format & RMNET_FLAGS_INGRESS_MAP_CKSUMV4)
		return false;
	if (format & RMNET_FLAGS_INGRESS_MAP_CKSUMV5)
		return true;
	return (format & RMNET_FLAGS_STOCK_EGRESS_MAP_CKSUMV5) &&
	       (format & RMNET_FLAGS_EGRESS_MAP_CKSUMV5);
}

static inline bool rmnet_map_v5_tx(u32 format)
{
	return format & (RMNET_FLAGS_EGRESS_MAP_CKSUMV5 |
			 RMNET_FLAGS_STOCK_EGRESS_MAP_CKSUMV5);
}

#endif /* _RMNET_PRIVATE_H_ */
