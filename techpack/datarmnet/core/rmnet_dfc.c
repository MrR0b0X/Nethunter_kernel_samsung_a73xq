// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm dynamic flow control for RMNET. The bearer grant rules, userspace
 * tcmsg ABI and in-band acknowledgements follow the LAHAINA DFC driver.
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2021-2022 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/hashtable.h>
#include <linux/icmpv6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/rtnetlink.h>
#include <linux/tcp.h>
#include <net/ip.h>
#include <net/netlink.h>
#include <net/tcp.h>
#include "rmnet_config.h"
#include "rmnet_dfc.h"
#include "rmnet_genl.h"
#include "rmnet_handlers.h"
#include "rmnet_map.h"
#include "rmnet_private.h"

#define DFC_MAX_FLOWS		32
#define DFC_ALL_BEARERS		U8_MAX
#define DFC_DEFAULT_GRANT	20480
#define DFC_TCP_BIDIR		BIT(0)
#define DFC_RAT_SWITCH		BIT(1)
#define DFC_ACK_DISABLE		1
#define DFC_ACK_THRESHOLD	2

#define DFC_FLOW_ACTIVATE	1
#define DFC_FLOW_DEACTIVATE	2
#define DFC_CLIENT_SETUP	4
#define DFC_CLIENT_DELETE	5
#define DFC_SCALE_FACTOR	6
#define DFC_WORK_FREQUENCY	7
#define DFC_MODE_MASK		GENMASK(3, 0)
#define DFC_MODE_SA		4
#define DFC_FLAG_POWERSAVE	BIT(4)
#define DFC_FLAG_QMAP		BIT(5)

struct rmnet_dfc_flow {
	u32 mark;
	u8 family;
	u8 bearer;
	u8 queue;
};

struct rmnet_dfc_bearer {
	u32 grant;
	u32 threshold;
	u32 in_flight;
	u32 query_transaction;
	u32 end_transaction;
	unsigned long query_deadline;
	u16 sequence;
	u8 refs;
	u8 queue;
	bool valid;
	bool modem_grant;
	bool ack;
	bool tcp_bidir;
	bool switching;
	bool tx_off;
	bool query_pending;
};

struct rmnet_dfc_qos {
	struct rcu_head rcu;
	/* Serialize modem indications, flow mappings and transmit accounting. */
	spinlock_t lock;
	struct rmnet_dfc_flow flows[DFC_MAX_FLOWS];
	struct rmnet_dfc_bearer bearers[DFC_ALL_BEARERS];
	u32 transaction;
	u8 nflows;
	unsigned long removed_queues;
};

struct rmnet_dfc_ack {
	struct rmnet_map_header map;
	u8 command;
	u8 type;
	__be16 reserved;
	__be32 transaction;
	u8 version;
	u8 ack_type;
	__be16 sequence;
	u8 reserved2[3];
	u8 bearer;
} __packed;

static struct rmnet_dfc_flow *
rmnet_dfc_find_flow(struct rmnet_dfc_qos *qos, u32 mark, u8 family)
{
	unsigned int i;

	for (i = 0; i < qos->nflows; i++) {
		struct rmnet_dfc_flow *flow = &qos->flows[i];

		if (flow->mark == mark && flow->family == family)
			return flow;
	}
	return NULL;
}

static bool rmnet_dfc_queue_available(struct net_device *dev, u32 queue)
{
	return queue && queue + RMNET_DFC_ACK_OFFSET < dev->real_num_tx_queues;
}

static void rmnet_dfc_queue_state(struct net_device *dev, u8 queue, bool wake)
{
	struct netdev_queue *txq = netdev_get_tx_queue(dev, queue);

	if (wake)
		netif_tx_wake_queue(txq);
	else
		netif_tx_stop_queue(txq);
}

static void rmnet_dfc_apply_queues(struct net_device *dev, struct rmnet_dfc_bearer *bearer)
{
	if (!bearer->queue)
		return;

	rmnet_dfc_queue_state(dev, bearer->queue + RMNET_DFC_ACK_OFFSET,
			      !bearer->tx_off && (bearer->grant || bearer->tcp_bidir));
	rmnet_dfc_queue_state(dev, bearer->queue, !bearer->tx_off && bearer->grant);
}

static void rmnet_dfc_add_ack(struct net_device *dev, struct sk_buff_head *acks,
			      u8 bearer_id, u8 type)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_qos *qos = priv->dfc;
	struct rmnet_dfc_bearer *bearer = &qos->bearers[bearer_id];
	unsigned int reserve = LL_RESERVED_SPACE(priv->real_dev);
	struct rmnet_dfc_ack *msg;
	struct sk_buff *skb;

	skb = alloc_skb(reserve + sizeof(*msg), GFP_ATOMIC);
	if (!skb)
		return;

	skb_reserve(skb, reserve);
	msg = skb_put_zero(skb, sizeof(*msg));
	msg->map.flags = MAP_CMD_FLAG;
	msg->map.mux_id = READ_ONCE(priv->mux_id);
	msg->map.pkt_len = htons(sizeof(*msg) - sizeof(msg->map));
	msg->command = 4;
	msg->transaction = htonl(qos->transaction++);
	msg->version = 2;
	msg->ack_type = type;
	msg->sequence = htons(bearer->sequence);
	msg->bearer = bearer_id;
	skb->dev = priv->real_dev;
	skb->protocol = htons(ETH_P_MAP);
	skb_reset_network_header(skb);
	__skb_queue_tail(acks, skb);
}

static void rmnet_dfc_send_acks(struct sk_buff_head *acks, struct rmnet_port *port)
{
	struct sk_buff *skb;

	while ((skb = __skb_dequeue(acks)))
		rmnet_map_tx_command(skb, port);
}

static void rmnet_dfc_complete_bearer(struct rmnet_port *port, struct net_device *dev,
				      struct sk_buff_head *acks, u8 id)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[id];
	struct sk_buff *skb;

	if (!rcu_access_pointer(port->dfc_qmap)) {
		rmnet_dfc_add_ack(dev, acks, id, DFC_ACK_DISABLE);
		return;
	}

	skb = rmnet_dfc_qmap_end_ack(port, READ_ONCE(priv->mux_id), id, bearer->sequence,
				     bearer->end_transaction);
	if (skb) {
		__skb_queue_tail(acks, skb);
		bearer->ack = false;
	}
}

static void rmnet_dfc_query_bearer(struct rmnet_port *port, u8 mux, u8 id,
				   struct rmnet_dfc_bearer *bearer)
{
	if (bearer->query_pending)
		return;

	bearer->query_transaction = rmnet_dfc_qmap_query(port, mux, id);
	bearer->query_deadline = jiffies + RMNET_DFC_QMAP_TIMEOUT;
	bearer->query_pending = true;
	rmnet_dfc_qmap_schedule(port);
}

static void rmnet_dfc_drop_mapping(struct net_device *dev, struct rmnet_dfc_qos *qos,
				   const struct rmnet_dfc_flow *flow)
{
	struct rmnet_dfc_bearer *bearer = &qos->bearers[flow->bearer];
	bool release_queue = true;
	unsigned int i;

	bearer->refs--;
	if (bearer->queue) {
		if (bearer->refs) {
			for (i = 0; i < qos->nflows; i++) {
				const struct rmnet_dfc_flow *other = &qos->flows[i];

				if (other != flow && other->bearer == flow->bearer &&
				    other->queue) {
					release_queue = false;
					break;
				}
			}
		}
		if (release_queue) {
			__set_bit(bearer->queue, &qos->removed_queues);
			rmnet_dfc_queue_state(dev, bearer->queue, true);
			rmnet_dfc_queue_state(dev, bearer->queue + RMNET_DFC_ACK_OFFSET, true);
			bearer->queue = 0;
		}
	}

	if (!bearer->refs)
		*bearer = (struct rmnet_dfc_bearer){};
}

static int rmnet_dfc_flow_configure(struct net_device *dev, const struct tcmsg *tcm,
				   u32 scale)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_qos *qos = priv->dfc;
	u8 id = tcm->tcm__pad1;
	struct rmnet_dfc_bearer *bearer;
	struct rmnet_dfc_flow *flow;
	unsigned int i;

	if ((tcm->tcm_ifindex != AF_INET && tcm->tcm_ifindex != AF_INET6) ||
	    id == DFC_ALL_BEARERS)
		return -EINVAL;

	guard(spinlock_bh)(&qos->lock);
	flow = rmnet_dfc_find_flow(qos, tcm->tcm_parent, tcm->tcm_ifindex);
	if (tcm->tcm_family == DFC_FLOW_DEACTIVATE) {
		if (flow && flow->bearer == id) {
			rmnet_dfc_drop_mapping(dev, qos, flow);
			WRITE_ONCE(qos->nflows, qos->nflows - 1);
			*flow = qos->flows[qos->nflows];
		}
		return 0;
	}

	if (tcm->tcm_handle >= RMNET_DFC_QUEUES ||
	    (tcm->tcm_handle && !rmnet_dfc_queue_available(dev, tcm->tcm_handle)))
		return -EINVAL;
	if (!flow && qos->nflows == DFC_MAX_FLOWS)
		return -ENOSPC;

	bearer = &qos->bearers[id];
	if (flow && flow->bearer == id && flow->queue == tcm->tcm_handle)
		return 0;
	if (tcm->tcm_handle) {
		for (i = 0; i < qos->nflows; i++) {
			const struct rmnet_dfc_flow *other = &qos->flows[i];
			bool same_queue = other->queue == tcm->tcm_handle;

			if (other == flow || !other->queue)
				continue;
			if (same_queue != (other->bearer == id))
				return -EBUSY;
		}
	}

	if (flow)
		rmnet_dfc_drop_mapping(dev, qos, flow);
	else {
		flow = &qos->flows[qos->nflows];
		WRITE_ONCE(qos->nflows, qos->nflows + 1);
	}

	*flow = (struct rmnet_dfc_flow) {
		.mark = tcm->tcm_parent,
		.family = tcm->tcm_ifindex,
		.bearer = id,
		.queue = tcm->tcm_handle,
	};
	bearer->refs++;
	if (flow->queue)
		bearer->queue = flow->queue;
	if (!bearer->valid) {
		bearer->valid = true;
		bearer->grant = DFC_DEFAULT_GRANT;
		bearer->threshold = DFC_DEFAULT_GRANT / scale;
	}
	__clear_bit(flow->queue, &qos->removed_queues);
	rmnet_dfc_apply_queues(dev, bearer);
	return 0;
}

static struct net_device *rmnet_dfc_vnd(struct rmnet_port *port, u8 mux)
{
	struct rmnet_endpoint *ep;

	if (mux >= RMNET_MAX_LOGICAL_EP)
		return NULL;

	ep = rmnet_get_endpoint(port, mux);
	return ep ? READ_ONCE(ep->egress_dev) : NULL;
}

static void rmnet_dfc_set_grant(struct net_device *dev, struct sk_buff_head *acks,
				u8 id, u32 bytes, u16 seq, bool ack, u32 ancillary, u32 scale)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[id];

	if (ancillary & DFC_RAT_SWITCH)
		bearer->switching = !bytes;
	else if (bearer->switching)
		return;

	if (bearer->tx_off && bytes)
		return;

	bearer->valid = true;
	bearer->modem_grant = true;
	bearer->grant = bytes;
	bearer->threshold = bytes / scale;
	bearer->sequence = seq;
	bearer->ack = ack;
	bearer->tcp_bidir = ancillary & DFC_TCP_BIDIR;
	rmnet_dfc_apply_queues(dev, bearer);
	if (bearer->refs && !bytes && ack)
		rmnet_dfc_add_ack(dev, acks, id, DFC_ACK_DISABLE);
}

void rmnet_dfc_grant(struct rmnet_port *port, u8 mux, u8 id, u32 bytes,
		     u16 seq, bool ack, u32 ancillary, bool queried)
{
	struct sk_buff_head acks;
	struct net_device *dev;
	struct rmnet_priv *priv;
	unsigned int i;
	u32 scale = READ_ONCE(port->dfc_scale);

	guard(rcu)();
	dev = rmnet_dfc_vnd(port, mux);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	__skb_queue_head_init(&acks);
	scoped_guard(spinlock_bh, &priv->dfc->lock) {
		if (READ_ONCE(port->dfc_powersave))
			return;
		if (id == DFC_ALL_BEARERS) {
			for (i = 0; i < ARRAY_SIZE(priv->dfc->bearers); i++)
				if (!queried && priv->dfc->bearers[i].valid)
					rmnet_dfc_set_grant(dev, &acks, i, bytes, seq,
							    ack, ancillary, scale);
		} else if (!queried || !priv->dfc->bearers[id].modem_grant) {
			rmnet_dfc_set_grant(dev, &acks, id, bytes, seq, ack, ancillary, scale);
		}
	}
	rmnet_dfc_send_acks(&acks, port);
}

void rmnet_dfc_tx_status(struct rmnet_port *port, u8 mux, u8 id, bool enabled)
{
	struct rmnet_dfc_bearer *bearer;
	struct net_device *dev;
	struct rmnet_priv *priv;
	struct sk_buff_head acks;

	if (id == DFC_ALL_BEARERS)
		return;

	guard(rcu)();
	dev = rmnet_dfc_vnd(port, mux);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	__skb_queue_head_init(&acks);
	scoped_guard(spinlock_bh, &priv->dfc->lock) {
		bearer = &priv->dfc->bearers[id];
		if (bearer->tx_off == !enabled)
			return;

		bearer->valid = true;
		bearer->tx_off = !enabled;
		if (!enabled) {
			bearer->grant = 0;
		if (bearer->refs && bearer->ack)
			rmnet_dfc_complete_bearer(port, dev, &acks, id);
		} else if (!bearer->grant && !bearer->switching) {
			bearer->grant = 1;
			bearer->threshold = 0;
			bearer->sequence = 0;
			bearer->ack = false;
		}
		rmnet_dfc_apply_queues(dev, bearer);
	}
	rmnet_dfc_send_acks(&acks, port);
}

static void rmnet_dfc_qmap_update(struct rmnet_port *port, struct net_device *dev,
				  struct sk_buff_head *acks, u8 id, u32 bytes,
				  u16 seq, bool tcp, u32 transaction, bool rx_valid, u32 rx_bytes)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[id];
	u32 available = bytes;

	if (bearer->tx_off && bytes)
		return;

	if (transaction) {
		if (transaction != bearer->query_transaction)
			return;
		if (rx_valid) {
			bearer->in_flight -= min(bearer->in_flight, rx_bytes);
			available -= min(available, bearer->in_flight);
		}
	} else {
		if (bearer->ack)
			rmnet_dfc_complete_bearer(port, dev, acks, id);
		bearer->sequence = seq;
		bearer->in_flight = 0;
	}

	bearer->valid = true;
	bearer->modem_grant = true;
	bearer->grant = available;
	bearer->threshold = available / READ_ONCE(port->dfc_scale);
	bearer->tcp_bidir = tcp;
	bearer->query_transaction = 0;
	bearer->query_pending = transaction && available < bytes / 5;
	if (bearer->query_pending) {
		bearer->threshold = available;
		bearer->query_deadline = jiffies + RMNET_DFC_QMAP_TIMEOUT;
		rmnet_dfc_qmap_schedule(port);
	}
	if (!available && bearer->ack)
		rmnet_dfc_complete_bearer(port, dev, acks, id);
	rmnet_dfc_apply_queues(dev, bearer);
}

void rmnet_dfc_qmap_grant(struct rmnet_port *port, u8 mux, u8 id, u32 bytes,
			 u16 sequence, bool tcp, u32 transaction, bool rx_valid, u32 rx_bytes)
{
	struct sk_buff_head acks;
	struct net_device *dev;
	struct rmnet_priv *priv;
	unsigned int i;

	guard(rcu)();
	dev = rmnet_dfc_vnd(port, mux);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	__skb_queue_head_init(&acks);
	scoped_guard(spinlock_bh, &priv->dfc->lock) {
		if (READ_ONCE(port->dfc_powersave))
			return;
		if (id == DFC_ALL_BEARERS) {
			if (!transaction)
				for (i = 0; i < ARRAY_SIZE(priv->dfc->bearers); i++)
					if (priv->dfc->bearers[i].valid)
						rmnet_dfc_qmap_update(port, dev, &acks, i, bytes,
								      sequence, tcp, 0, false, 0);
		} else {
			rmnet_dfc_qmap_update(port, dev, &acks, id, bytes, sequence, tcp,
					      transaction, rx_valid, rx_bytes);
		}
	}
	rmnet_dfc_send_acks(&acks, port);
}

void rmnet_dfc_qmap_end(struct rmnet_port *port, u8 mux, u8 id, u16 sequence, u32 transaction)
{
	struct rmnet_dfc_bearer *bearer;
	struct rmnet_priv *priv;
	struct net_device *dev;
	struct sk_buff *skb;

	guard(rcu)();
	dev = rmnet_dfc_vnd(port, mux);
	if (!dev)
		return;

	priv = netdev_priv(dev);
	scoped_guard(spinlock_bh, &priv->dfc->lock) {
		if (id != DFC_ALL_BEARERS) {
			bearer = &priv->dfc->bearers[id];
			if (bearer->valid && bearer->sequence == sequence && bearer->grant &&
			    !READ_ONCE(port->dfc_powersave)) {
				bearer->ack = true;
				bearer->end_transaction = transaction;
				return;
			}
		}
	}

	skb = rmnet_dfc_qmap_end_ack(port, mux, id, sequence, transaction);
	if (skb)
		rmnet_map_tx_command(skb, port);
}

bool rmnet_dfc_qmap_recover(struct rmnet_port *port)
{
	struct rmnet_endpoint *ep;
	bool pending = false;
	unsigned int bucket;
	u32 scale = READ_ONCE(port->dfc_scale);

	guard(rcu)();
	hash_for_each_rcu(port->muxed_ep, bucket, ep, hlnode) {
		struct net_device *dev = READ_ONCE(ep->egress_dev);
		struct rmnet_priv *priv;
		unsigned int i;

		if (!dev)
			continue;
		priv = netdev_priv(dev);
		scoped_guard(spinlock_bh, &priv->dfc->lock) {
			for (i = 0; i < ARRAY_SIZE(priv->dfc->bearers); i++) {
				struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[i];

				if (!bearer->query_pending)
					continue;
				if (time_before(jiffies, bearer->query_deadline)) {
					pending = true;
					continue;
				}

				/* Restore the stock call grant if the modem stalls. */
				bearer->query_pending = false;
				bearer->query_transaction = 0;
				bearer->in_flight = 0;
				if (!bearer->grant && !bearer->tx_off)
					bearer->grant = DFC_DEFAULT_GRANT;
				bearer->threshold = bearer->grant / scale;
				rmnet_dfc_apply_queues(dev, bearer);
			}
		}
	}
	return pending;
}

static bool rmnet_dfc_tcp_ack(struct sk_buff *skb)
{
	struct ipv6hdr ipv6, *ip6;
	struct iphdr ipv4, *ip;
	struct tcphdr tcp, *th;
	unsigned int off = skb_network_offset(skb);
	unsigned int len;

	if (skb_is_tcp_pure_ack(skb))
		return true;

	if (skb->protocol == htons(ETH_P_IP)) {
		ip = skb_header_pointer(skb, off, sizeof(ipv4), &ipv4);
		if (!ip || ip->ihl < 5 || ip->protocol != IPPROTO_TCP || ip_is_fragment(ip))
			return false;
		off += ip->ihl * 4;
		len = ntohs(ip->tot_len) - ip->ihl * 4;
	} else {
		ip6 = skb_header_pointer(skb, off, sizeof(ipv6), &ipv6);
		if (!ip6 || ip6->nexthdr != IPPROTO_TCP)
			return false;
		off += sizeof(ipv6);
		len = ntohs(ip6->payload_len);
	}
	th = skb_header_pointer(skb, off, sizeof(tcp), &tcp);
	return th && th->doff >= 5 && len == th->doff * 4 &&
	       (tcp_flag_word(th) & cpu_to_be32(0x00ff0000)) == TCP_FLAG_ACK;
}

u16 rmnet_dfc_select_queue(struct net_device *dev, struct sk_buff *skb, struct net_device *sb_dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_qos *qos = priv->dfc;
	struct rmnet_dfc_flow *flow;
	u8 family;

	switch (skb->protocol) {
	case htons(ETH_P_IP):
		family = AF_INET;
		break;
	case htons(ETH_P_IPV6): {
		struct ipv6hdr ipv6, *ip6;
		struct icmp6hdr icmp, *ih;
		unsigned int off = skb_network_offset(skb);

		ip6 = skb_header_pointer(skb, off, sizeof(ipv6), &ipv6);
		if (ip6 && ip6->nexthdr == IPPROTO_ICMPV6) {
			ih = skb_header_pointer(skb, off + sizeof(ipv6), sizeof(icmp), &icmp);
			if (ih && ih->icmp6_type >= 133 && ih->icmp6_type <= 137)
				return 0;
		}
		family = AF_INET6;
		break;
	}
	default:
		return 0;
	}

	if (!READ_ONCE(qos->nflows))
		return 0;

	guard(spinlock_bh)(&qos->lock);
	flow = rmnet_dfc_find_flow(qos, skb->mark, family);
	if (!flow || !flow->queue)
		return 0;
	return flow->queue + (rmnet_dfc_tcp_ack(skb) ? RMNET_DFC_ACK_OFFSET : 0);
}

static int rmnet_dfc_charge(struct rmnet_port *port, struct net_device *dev, struct sk_buff *skb,
			    struct sk_buff_head *acks)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_dfc_qos *qos = priv->dfc;
	u8 mapping = skb_get_queue_mapping(skb);
	bool ack_queue = mapping > RMNET_DFC_ACK_OFFSET;
	u8 queue = ack_queue ? mapping - RMNET_DFC_ACK_OFFSET : mapping;
	u8 family = skb->protocol == htons(ETH_P_IPV6) ? AF_INET6 : AF_INET;
	struct rmnet_dfc_bearer *bearer;
	struct rmnet_dfc_flow *flow;
	u32 old_grant;
	bool qmap = rcu_access_pointer(port->dfc_qmap) != NULL;

	if (!queue || queue >= RMNET_DFC_QUEUES)
		return 0;

	guard(spinlock_bh)(&qos->lock);
	flow = rmnet_dfc_find_flow(qos, skb->mark, family);
	if (!flow || flow->queue != queue)
		return test_bit(queue, &qos->removed_queues) ? -ENODEV : 0;

	bearer = &qos->bearers[flow->bearer];
	old_grant = bearer->grant;
	if (bearer->tx_off)
		return -EAGAIN;
	if (READ_ONCE(port->dfc_powersave))
		return 0;
	if (!old_grant && !(ack_queue && bearer->tcp_bidir))
		return -EAGAIN;

	if (qmap)
		bearer->in_flight += min_t(u32, U32_MAX - bearer->in_flight, skb->len);
	if (!old_grant)
		return 0;

	bearer->grant = skb->len < old_grant ? old_grant - skb->len : 0;
	if (old_grant > bearer->threshold && bearer->grant <= bearer->threshold) {
		if (qmap)
			rmnet_dfc_query_bearer(port, READ_ONCE(priv->mux_id), flow->bearer, bearer);
		else
			rmnet_dfc_add_ack(dev, acks, flow->bearer, DFC_ACK_THRESHOLD);
	}
	if (!bearer->grant) {
		rmnet_dfc_apply_queues(dev, bearer);
		if (bearer->ack)
			rmnet_dfc_complete_bearer(port, dev, acks, flow->bearer);
	}
	return 0;
}

netdev_tx_t rmnet_dfc_start_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);
	struct rmnet_port *port;
	struct sk_buff_head acks;
	int ret;

	__skb_queue_head_init(&acks);
	guard(rcu)();
	port = rmnet_get_port_rcu(priv->real_dev);
	if (unlikely(!port))
		goto drop;

	ret = rmnet_dfc_charge(port, dev, skb, &acks);
	if (ret == -EAGAIN)
		return NETDEV_TX_BUSY;
	if (ret)
		goto drop;

	rmnet_core_account_tx(skb->len);
	rmnet_egress_handler(skb);
	rmnet_dfc_send_acks(&acks, port);
	return NETDEV_TX_OK;

drop:
	this_cpu_inc(priv->pcpu_stats->stats.tx_drops);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

void rmnet_dfc_session(struct rmnet_port *port, bool up)
{
	struct rmnet_endpoint *ep;
	unsigned int bucket;

	guard(spinlock_bh)(&port->dfc_lock);
	if (up) {
		port->dfc_sessions++;
		return;
	}
	if (--port->dfc_sessions)
		return;

	guard(rcu)();
	hash_for_each_rcu(port->muxed_ep, bucket, ep, hlnode) {
		struct net_device *dev = READ_ONCE(ep->egress_dev);
		struct rmnet_priv *priv;
		unsigned int i;

		if (!dev)
			continue;
		priv = netdev_priv(dev);
		scoped_guard(spinlock_bh, &priv->dfc->lock) {
			for (i = 0; i < priv->dfc->nflows; i++)
				rmnet_dfc_drop_mapping(dev, priv->dfc, &priv->dfc->flows[i]);
			WRITE_ONCE(priv->dfc->nflows, 0);
			memset(priv->dfc->bearers, 0, sizeof(priv->dfc->bearers));
		}
	}
}

bool rmnet_dfc_flows_enabled(struct rmnet_port *port)
{
	struct rmnet_endpoint *ep;
	unsigned int bucket;

	guard(rcu)();
	hash_for_each_rcu(port->muxed_ep, bucket, ep, hlnode) {
		struct net_device *dev = READ_ONCE(ep->egress_dev);
		struct rmnet_priv *priv;
		unsigned int i;

		if (!dev)
			continue;
		priv = netdev_priv(dev);
		scoped_guard(spinlock_bh, &priv->dfc->lock) {
			for (i = 0; i < ARRAY_SIZE(priv->dfc->bearers); i++) {
				const struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[i];

				if (bearer->refs && !bearer->grant)
					return false;
			}
		}
	}
	return true;
}

void rmnet_dfc_powersave(struct rmnet_port *port, bool enabled)
{
	struct rmnet_endpoint *ep;
	unsigned int bucket, i;
	u32 scale = READ_ONCE(port->dfc_scale);

	guard(spinlock_bh)(&port->dfc_lock);
	WRITE_ONCE(port->dfc_powersave, enabled);
	if (!enabled && !rcu_access_pointer(port->dfc_qmap)) {
		for (i = 0; i < ARRAY_SIZE(port->dfc_clients); i++)
			if (port->dfc_clients[i])
				rmnet_dfc_qmi_requery(port->dfc_clients[i]);
		return;
	}

	guard(rcu)();
	hash_for_each_rcu(port->muxed_ep, bucket, ep, hlnode) {
		struct net_device *dev = READ_ONCE(ep->egress_dev);
		struct rmnet_priv *priv;

		if (!dev)
			continue;
		priv = netdev_priv(dev);
		scoped_guard(spinlock_bh, &priv->dfc->lock) {
			for (i = 0; i < ARRAY_SIZE(priv->dfc->bearers); i++) {
				struct rmnet_dfc_bearer *bearer = &priv->dfc->bearers[i];

				if (!bearer->valid)
					continue;
				if (!enabled) {
					if (bearer->refs)
						rmnet_dfc_query_bearer(port, ep->mux_id, i, bearer);
					continue;
				}
				bearer->sequence = 0;
				bearer->in_flight = 0;
				bearer->query_transaction = 0;
				bearer->query_pending = false;
				bearer->modem_grant = false;
				bearer->ack = false;
				bearer->tcp_bidir = false;
				bearer->switching = false;
				if (!bearer->tx_off) {
					bearer->grant = DFC_DEFAULT_GRANT;
					bearer->threshold = DFC_DEFAULT_GRANT / scale;
				}
				rmnet_dfc_apply_queues(dev, bearer);
			}
		}
	}
}

static void rmnet_dfc_delete_client(struct rmnet_port *port, unsigned int slot)
{
	struct rmnet_dfc_client *client;

	scoped_guard(spinlock_bh, &port->dfc_lock) {
		client = port->dfc_clients[slot];
		port->dfc_clients[slot] = NULL;
	}
	if (client)
		rmnet_dfc_qmi_stop(client);
}

int rmnet_dfc_changelink(struct net_device *dev, struct rmnet_port *port,
			 const struct tcmsg *tcm, struct netlink_ext_ack *extack)
{
	struct rmnet_dfc_client *client;
	unsigned int slot = !!tcm->tcm_handle;
	bool dfc = (tcm->tcm_ifindex & DFC_MODE_MASK) == DFC_MODE_SA;
	bool wda = !slot && (tcm->tcm_ifindex & DFC_FLAG_POWERSAVE);
	bool qmap = tcm->tcm_ifindex & DFC_FLAG_QMAP;
	bool started_qmap = false;
	int ret;

	ASSERT_RTNL();
	if (!net_eq(dev_net(dev), &init_net))
		return -EOPNOTSUPP;

	switch (tcm->tcm_family) {
	case DFC_CLIENT_SETUP:
		if (!dfc && (!wda || qmap)) {
			NL_SET_ERR_MSG_MOD(extack, "unsupported dynamic flow control mode");
			return -EOPNOTSUPP;
		}
		if (tcm->tcm_handle > U16_MAX || tcm->tcm_info < 1 || tcm->tcm_info > 4)
			return -EINVAL;
		client = NULL;
		if (qmap) {
			if (port->dfc_clients[0] || port->dfc_clients[1])
				return -EBUSY;
			if (!rtnl_dereference(port->dfc_qmap)) {
				ret = rmnet_dfc_qmap_start(port, tcm->tcm_info, tcm->tcm_parent);
				if (ret) {
					NL_SET_ERR_MSG_MOD(extack, "IPA QMAP control channels unavailable");
					return ret;
				}
				port->dfc_qmap_slot = slot;
				started_qmap = true;
			}
		} else if (dfc && rtnl_dereference(port->dfc_qmap)) {
			return -EBUSY;
		} else if (dfc && !port->dfc_clients[slot]) {
			client = rmnet_dfc_qmi_start(port, tcm->tcm_handle, tcm->tcm_info,
						     tcm->tcm_parent);
			if (IS_ERR(client))
				return PTR_ERR(client);
			scoped_guard(spinlock_bh, &port->dfc_lock)
				port->dfc_clients[slot] = client;
		}
		if (!wda)
			return 0;
		ret = rmnet_wda_start(port, tcm->tcm_info, tcm->tcm_parent);
		if (ret && client)
			rmnet_dfc_delete_client(port, slot);
		if (ret && started_qmap)
			rmnet_dfc_qmap_stop(port);
		if (!ret)
			WRITE_ONCE(port->data_format, port->data_format | RMNET_INGRESS_FORMAT_PS);
		return ret;

	case DFC_CLIENT_DELETE:
		if (!slot) {
			rmnet_wda_stop(port);
			WRITE_ONCE(port->data_format, port->data_format & ~RMNET_INGRESS_FORMAT_PS);
		}
		if (rtnl_dereference(port->dfc_qmap) && slot == port->dfc_qmap_slot)
			rmnet_dfc_qmap_stop(port);
		rmnet_dfc_delete_client(port, slot);
		return 0;

	case DFC_SCALE_FACTOR:
		if (tcm->tcm_ifindex <= 0)
			return -EINVAL;
		WRITE_ONCE(port->dfc_scale, tcm->tcm_ifindex);
		return 0;

	case DFC_WORK_FREQUENCY:
		if (tcm->tcm_ifindex < 0)
			return -EINVAL;
		WRITE_ONCE(port->wda_interval, tcm->tcm_ifindex);
		return 0;

	case DFC_FLOW_ACTIVATE:
	case DFC_FLOW_DEACTIVATE:
		scoped_guard(spinlock_bh, &port->dfc_lock) {
			if (tcm->tcm_family == DFC_FLOW_ACTIVATE && !port->dfc_sessions)
				return -ENOTCONN;
			return rmnet_dfc_flow_configure(dev, tcm, READ_ONCE(port->dfc_scale));
		}
		break;
	}
	return -EOPNOTSUPP;
}

void rmnet_dfc_port_init(struct rmnet_port *port)
{
	spin_lock_init(&port->dfc_lock);
	port->dfc_scale = 5;
	port->wda_interval = 1000;
}

void rmnet_dfc_port_exit(struct rmnet_port *port)
{
	unsigned int i;

	rmnet_wda_stop(port);
	rmnet_dfc_qmap_stop(port);
	for (i = 0; i < ARRAY_SIZE(port->dfc_clients); i++)
		rmnet_dfc_delete_client(port, i);
}

int rmnet_dfc_vnd_init(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);

	priv->dfc = kvzalloc(sizeof(*priv->dfc), GFP_KERNEL);
	if (!priv->dfc)
		return -ENOMEM;
	spin_lock_init(&priv->dfc->lock);
	return 0;
}

void rmnet_dfc_vnd_uninit(struct net_device *dev)
{
	struct rmnet_priv *priv = netdev_priv(dev);

	kvfree_rcu(priv->dfc, rcu);
}
