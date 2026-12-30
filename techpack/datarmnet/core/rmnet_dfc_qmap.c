// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QMAP flow control over the dedicated IPA control channel.
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/ipa_rmnet.h>
#include <linux/rtnetlink.h>
#include <linux/workqueue.h>
#include "rmnet_config.h"
#include "rmnet_dfc.h"
#include "rmnet_map.h"

#define DFC_QMAP_VERSION		1
#define DFC_QMAP_CONFIG		10
#define DFC_QMAP_INDICATION	11
#define DFC_QMAP_QUERY		12
#define DFC_QMAP_END_MARKER	13

#define DFC_QMAP_REQUEST		0
#define DFC_QMAP_ACK		1
#define DFC_QMAP_UNSUPPORTED	2
#define DFC_QMAP_INVALID	3
#define DFC_QMAP_CMD_TYPE	GENMASK(1, 0)

#define DFC_QMAP_TX_INFO_VALID	BIT(0)
#define DFC_QMAP_TX_ENABLED	BIT(1)
#define DFC_QMAP_QUERY_TCP	BIT(0)
#define DFC_QMAP_QUERY_RX_BYTES	BIT(1)
#define DFC_QMAP_QUERY_INVALID	BIT(0)

#define DFC_QMAP_CONFIG_TRIES	3
#define DFC_QMAP_CONFIG_DELAY	msecs_to_jiffies(250)

struct dfc_qmap_header {
	struct rmnet_map_header map;
	u8 command;
	u8 type;
	__be16 reserved;
	__be32 transaction;
} __packed;

struct dfc_qmap_config {
	struct dfc_qmap_header header;
	u8 version;
	u8 indication;
	u8 reserved;
	u8 tx_info;
	__be32 endpoint;
	__be32 interface;
	__be32 reserved2;
} __packed;

struct dfc_qmap_ind {
	struct dfc_qmap_header header;
	u8 version;
	u8 reserved;
	__be16 sequence;
	u8 reserved2;
	u8 tx_info;
	u8 bearer;
	u8 bearer_info;
	__be32 grant;
	__be32 rx_bytes;
	__be32 reserved3;
} __packed;

struct dfc_qmap_query {
	struct dfc_qmap_header header;
	u8 version;
	u8 reserved;
	u8 bearer;
	u8 reserved2;
	__be32 reserved3;
} __packed;

struct dfc_qmap_query_ack {
	struct dfc_qmap_header header;
	u8 version;
	u8 bearer;
	u8 grant_info;
	u8 status;
	__be32 grant;
	__be32 rx_bytes;
	__be32 reserved;
} __packed;

struct dfc_qmap_end {
	struct dfc_qmap_header header;
	u8 version;
	u8 reserved;
	u8 bearer;
	u8 reserved2;
	__be16 reserved3;
	__be16 sequence;
	__be32 reserved4;
} __packed;

struct rmnet_dfc_qmap {
	struct ipa_rmnet_ctl ctl;
	struct rmnet_port *port;
	struct delayed_work configure;
	struct delayed_work watchdog;
	atomic_t transaction;
	u32 config_transaction;
	u32 endpoint;
	u32 interface;
	u8 tries;
	bool online;
	bool configured;
};

static struct sk_buff *dfc_qmap_message(struct rmnet_port *port, size_t size,
				       u8 command, u8 mux, u8 type, u32 transaction)
{
	unsigned int reserve = LL_RESERVED_SPACE(port->dev);
	struct dfc_qmap_header *header;
	struct sk_buff *skb;

	skb = alloc_skb(reserve + size, GFP_ATOMIC);
	if (!skb)
		return NULL;

	skb_reserve(skb, reserve);
	header = skb_put_zero(skb, size);
	header->map.flags = MAP_CMD_FLAG;
	header->map.mux_id = mux;
	header->map.pkt_len = htons(size - sizeof(header->map));
	header->command = command;
	header->type = type;
	header->transaction = htonl(transaction);
	skb->dev = port->dev;
	skb->protocol = htons(ETH_P_MAP);
	skb_reset_network_header(skb);

	return skb;
}

static int dfc_qmap_send(struct rmnet_dfc_qmap *qmap, struct sk_buff *skb)
{
	int ret = ipa_rmnet_ctl_send(qmap->port->dev, &qmap->ctl, skb);

	if (ret)
		kfree_skb(skb);
	return ret;
}

static u32 dfc_qmap_next_transaction(struct rmnet_dfc_qmap *qmap)
{
	u32 transaction = atomic_inc_return(&qmap->transaction);

	return transaction ?: (u32)atomic_inc_return(&qmap->transaction);
}

static void dfc_qmap_configure(struct work_struct *work)
{
	struct rmnet_dfc_qmap *qmap = container_of(to_delayed_work(work), struct rmnet_dfc_qmap,
						    configure);
	struct dfc_qmap_config *request;
	struct sk_buff *skb;

	if (!READ_ONCE(qmap->online) || READ_ONCE(qmap->configured))
		return;

	skb = dfc_qmap_message(qmap->port, sizeof(*request), DFC_QMAP_CONFIG, 0,
			       DFC_QMAP_REQUEST, READ_ONCE(qmap->config_transaction));
	if (skb) {
		request = (void *)skb->data;
		request->version = DFC_QMAP_VERSION;
		request->indication = DFC_QMAP_INDICATION;
		request->tx_info = 1;
		request->endpoint = htonl(qmap->endpoint);
		request->interface = htonl(qmap->interface);
		dfc_qmap_send(qmap, skb);
	}

	if (++qmap->tries < DFC_QMAP_CONFIG_TRIES && READ_ONCE(qmap->online))
		queue_delayed_work(system_wq, &qmap->configure, DFC_QMAP_CONFIG_DELAY);
}

u32 rmnet_dfc_qmap_query(struct rmnet_port *port, u8 mux, u8 bearer)
{
	struct rmnet_dfc_qmap *qmap;
	struct dfc_qmap_query *request;
	struct sk_buff *skb;
	u32 transaction;

	guard(rcu)();
	qmap = rcu_dereference(port->dfc_qmap);
	if (!qmap || !READ_ONCE(qmap->online))
		return 0;

	transaction = dfc_qmap_next_transaction(qmap);
	skb = dfc_qmap_message(port, sizeof(*request), DFC_QMAP_QUERY, mux,
			       DFC_QMAP_REQUEST, transaction);
	if (!skb)
		return 0;

	request = (void *)skb->data;
	request->version = DFC_QMAP_VERSION;
	request->bearer = bearer;

	return dfc_qmap_send(qmap, skb) ? 0 : transaction;
}

struct sk_buff *rmnet_dfc_qmap_end_ack(struct rmnet_port *port, u8 mux, u8 bearer,
				       u16 sequence, u32 transaction)
{
	struct dfc_qmap_end *reply;
	struct sk_buff *skb;

	skb = dfc_qmap_message(port, sizeof(*reply), DFC_QMAP_END_MARKER, mux,
			       DFC_QMAP_ACK, transaction);
	if (!skb)
		return NULL;

	reply = (void *)skb->data;
	reply->version = DFC_QMAP_VERSION;
	reply->bearer = bearer;
	reply->sequence = htons(sequence);

	return skb;
}

static u8 dfc_qmap_indication(struct rmnet_port *port, struct sk_buff *skb)
{
	const struct dfc_qmap_ind *ind;

	if (skb->len != sizeof(*ind) || !pskb_may_pull(skb, sizeof(*ind)))
		return DFC_QMAP_INVALID;

	ind = (const void *)skb->data;
	if (ind->version != DFC_QMAP_VERSION)
		return DFC_QMAP_INVALID;

	rmnet_wda_activity(port, false);
	if (ind->tx_info & DFC_QMAP_TX_INFO_VALID)
		rmnet_dfc_tx_status(port, ind->header.map.mux_id, ind->bearer,
				    ind->tx_info & DFC_QMAP_TX_ENABLED);
	else
		rmnet_dfc_qmap_grant(port, ind->header.map.mux_id, ind->bearer, ntohl(ind->grant),
				     ntohs(ind->sequence), ind->bearer_info & BIT(0), 0, false, 0);
	return DFC_QMAP_ACK;
}

static void dfc_qmap_query_response(struct rmnet_port *port, struct sk_buff *skb)
{
	const struct dfc_qmap_query_ack *ack;
	u32 transaction;

	if (skb->len != sizeof(*ack) || !pskb_may_pull(skb, sizeof(*ack)))
		return;

	ack = (const void *)skb->data;
	transaction = ntohl(ack->header.transaction);
	if (!transaction || ack->version != DFC_QMAP_VERSION ||
	    (ack->status & DFC_QMAP_QUERY_INVALID))
		return;

	rmnet_dfc_qmap_grant(port, ack->header.map.mux_id, ack->bearer, ntohl(ack->grant),
			     0, ack->grant_info & DFC_QMAP_QUERY_TCP,
			     transaction, ack->grant_info & DFC_QMAP_QUERY_RX_BYTES,
			     ntohl(ack->rx_bytes));
}

static u8 dfc_qmap_end_marker(struct rmnet_port *port, struct sk_buff *skb)
{
	const struct dfc_qmap_end *req;

	if (skb->len != sizeof(*req) || !pskb_may_pull(skb, sizeof(*req)))
		return DFC_QMAP_INVALID;
	req = (const void *)skb->data;
	if (req->version != DFC_QMAP_VERSION)
		return DFC_QMAP_INVALID;

	rmnet_dfc_qmap_end(port, req->header.map.mux_id, req->bearer,
			   ntohs(req->sequence), ntohl(req->header.transaction));
	return DFC_QMAP_REQUEST;
}

static void dfc_qmap_receive(struct ipa_rmnet_ctl *ctl, struct sk_buff *skb)
{
	struct rmnet_dfc_qmap *qmap = container_of(ctl, struct rmnet_dfc_qmap, ctl);
	struct rmnet_port *port = qmap->port;
	struct dfc_qmap_header *header;
	u8 command, type, reply;

	if (!READ_ONCE(qmap->online) || !pskb_may_pull(skb, sizeof(*header)))
		goto drop;

	header = (void *)skb->data;
	if (!(header->map.flags & MAP_CMD_FLAG) ||
	    skb->len != ntohs(header->map.pkt_len) + sizeof(header->map))
		goto drop;

	type = header->type & DFC_QMAP_CMD_TYPE;
	command = header->command;
	if (type == DFC_QMAP_ACK) {
		if (command == DFC_QMAP_CONFIG && header->map.mux_id == 0 &&
		    ntohl(header->transaction) == READ_ONCE(qmap->config_transaction))
			WRITE_ONCE(qmap->configured, true);
		else if (command == DFC_QMAP_QUERY)
			dfc_qmap_query_response(port, skb);
		goto drop;
	}
	if (type != DFC_QMAP_REQUEST)
		goto drop;

	switch (command) {
	case DFC_QMAP_INDICATION:
		reply = dfc_qmap_indication(port, skb);
		break;
	case DFC_QMAP_END_MARKER:
		reply = dfc_qmap_end_marker(port, skb);
		break;
	default:
		reply = DFC_QMAP_UNSUPPORTED;
		break;
	}
	if (reply == DFC_QMAP_REQUEST)
		goto drop;

	header = (void *)skb->data;
	header->type = reply;
	if (command == DFC_QMAP_INDICATION && reply == DFC_QMAP_ACK) {
		skb->dev = port->dev;
		skb->protocol = htons(ETH_P_MAP);
		dev_queue_xmit(skb);
	} else {
		dfc_qmap_send(qmap, skb);
	}
	return;

drop:
	kfree_skb(skb);
}

static void dfc_qmap_watchdog(struct work_struct *work)
{
	struct rmnet_dfc_qmap *qmap = container_of(to_delayed_work(work), struct rmnet_dfc_qmap,
						    watchdog);

	if (READ_ONCE(qmap->online) && rmnet_dfc_qmap_recover(qmap->port))
		queue_delayed_work(system_wq, &qmap->watchdog, RMNET_DFC_QMAP_TIMEOUT);
}

void rmnet_dfc_qmap_schedule(struct rmnet_port *port)
{
	struct rmnet_dfc_qmap *qmap;

	guard(rcu)();
	qmap = rcu_dereference(port->dfc_qmap);
	if (qmap && READ_ONCE(qmap->online))
		queue_delayed_work(system_wq, &qmap->watchdog, RMNET_DFC_QMAP_TIMEOUT);
}

static void dfc_qmap_state(struct ipa_rmnet_ctl *ctl, bool online)
{
	struct rmnet_dfc_qmap *qmap = container_of(ctl, struct rmnet_dfc_qmap, ctl);

	if (online == READ_ONCE(qmap->online))
		return;

	if (!online) {
		WRITE_ONCE(qmap->online, false);
		cancel_delayed_work_sync(&qmap->configure);
		cancel_delayed_work_sync(&qmap->watchdog);
		rmnet_dfc_session(qmap->port, false);
		return;
	}

	qmap->tries = 0;
	WRITE_ONCE(qmap->configured, false);
	WRITE_ONCE(qmap->config_transaction, dfc_qmap_next_transaction(qmap));
	rmnet_dfc_session(qmap->port, true);
	WRITE_ONCE(qmap->online, true);
	queue_delayed_work(system_wq, &qmap->configure, 0);
}

int rmnet_dfc_qmap_start(struct rmnet_port *port, u32 endpoint, u32 interface)
{
	struct rmnet_dfc_qmap *qmap;
	int ret;

	ASSERT_RTNL();
	qmap = kzalloc_obj(*qmap);
	if (!qmap)
		return -ENOMEM;
	qmap->port = port;
	qmap->endpoint = endpoint;
	qmap->interface = interface;
	qmap->ctl.receive = dfc_qmap_receive;
	qmap->ctl.state = dfc_qmap_state;
	atomic_set(&qmap->transaction, 0);
	INIT_DELAYED_WORK(&qmap->configure, dfc_qmap_configure);
	INIT_DELAYED_WORK(&qmap->watchdog, dfc_qmap_watchdog);

	rcu_assign_pointer(port->dfc_qmap, qmap);
	ret = ipa_rmnet_ctl_register(port->dev, &qmap->ctl);
	if (ret) {
		RCU_INIT_POINTER(port->dfc_qmap, NULL);
		kfree_rcu_mightsleep(qmap);
	}

	return ret;
}

void rmnet_dfc_qmap_stop(struct rmnet_port *port)
{
	struct rmnet_dfc_qmap *qmap = rtnl_dereference(port->dfc_qmap);

	if (!qmap)
		return;
	ipa_rmnet_ctl_unregister(port->dev, &qmap->ctl);
	RCU_INIT_POINTER(port->dfc_qmap, NULL);
	synchronize_rcu();
	cancel_delayed_work_sync(&qmap->configure);
	cancel_delayed_work_sync(&qmap->watchdog);
	kfree(qmap);
}
