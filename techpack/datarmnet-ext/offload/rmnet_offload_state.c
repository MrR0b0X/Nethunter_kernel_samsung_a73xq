/* Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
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

#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <net/rtnetlink.h>

#include "rmnet_config.h"
#include "rmnet_descriptor.h"
#include "rmnet_offload_core.h"
#include "rmnet_offload_state.h"
#include "rmnet_private.h"

static struct DATARMNET70f3b87b5d *offload_state;
static struct net_device __rcu *offload_vnd;

struct DATARMNET70f3b87b5d *DATARMNETc2a630b113(void)
{
	return READ_ONCE(offload_state);
}

void rmnet_offload_vnd_up(struct net_device *dev, struct rmnet_port *port)
{
	struct DATARMNET70f3b87b5d *state;

	ASSERT_RTNL();
	if (rcu_access_pointer(offload_vnd) || port->rmnet_mode != RMNET_EPMODE_VND ||
	    !net_eq(dev_net(dev), &init_net) || !strstarts(dev->name, "rmnet_data"))
		return;

	state = kzalloc_obj(*state);
	if (!state)
		return;

	state->DATARMNET403589239f = port;
	DATARMNET664568fcd0();
	WRITE_ONCE(offload_state, state);
	DATARMNETdbcaf01255();
	DATARMNET6a76048590();
	rcu_assign_pointer(offload_vnd, dev);
}

static void rmnet_offload_stop(void)
{
	struct DATARMNET70f3b87b5d *state = DATARMNETc2a630b113();

	RCU_INIT_POINTER(offload_vnd, NULL);
	synchronize_net();
	DATARMNET664568fcd0();
	DATARMNETae70636c90();
	DATARMNETb98b78b8e3();
	WRITE_ONCE(offload_state, NULL);
	DATARMNET6a76048590();
	kfree(state);
}

void rmnet_offload_vnd_down(struct net_device *dev)
{
	ASSERT_RTNL();
	if (rcu_access_pointer(offload_vnd) == dev)
		rmnet_offload_stop();
}

void rmnet_offload_port_exit(struct rmnet_port *port)
{
	ASSERT_RTNL();
	if (rcu_access_pointer(offload_vnd) &&
	    DATARMNETc2a630b113()->DATARMNET403589239f == port)
		rmnet_offload_stop();
}

bool rmnet_offload_ingress(struct sk_buff *skb, struct rmnet_port *port)
{
	struct rmnet_frag_descriptor *desc;
	struct net_device *dev;
	netdev_features_t features;
	bool consumed = false;

	rcu_read_lock();
	dev = rcu_dereference(offload_vnd);
	if (!dev || DATARMNETc2a630b113()->DATARMNET403589239f != port)
		goto out;

	features = READ_ONCE(dev->features);
	if (dev == skb->dev && (features & NETIF_F_RXCSUM) && (features & NETIF_F_GRO)) {
		desc = rmnet_offload_describe(skb);
		if (desc) {
			rmnet_offload_process_desc(desc);
			consumed = true;
			goto out;
		}
	}

	/* Flush before delivering a packet that bypasses the vendor engine. */
	rmnet_offload_flush_chain();
out:
	rcu_read_unlock();
	return consumed;
}

void rmnet_offload_chain_end(struct rmnet_port *port)
{
	rcu_read_lock();
	if (rcu_dereference(offload_vnd) &&
	    DATARMNETc2a630b113()->DATARMNET403589239f == port)
		rmnet_offload_flush_chain();
	rcu_read_unlock();
}

void rmnet_offload_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets)
{
	rcu_read_lock();
	if (rcu_dereference(offload_vnd) &&
	    DATARMNETc2a630b113()->DATARMNET403589239f == port) {
		if (start)
			rmnet_offload_burst_start(seq, packets);
		else
			rmnet_offload_burst_end(seq);
	}
	rcu_read_unlock();
}

MODULE_LICENSE("GPL v2");
