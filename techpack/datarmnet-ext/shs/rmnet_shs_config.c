/* Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 */

#include <linux/module.h>
#include <linux/netdevice.h>
#include <net/rtnetlink.h>

#include "rmnet_private.h"
#include "rmnet_shs.h"
#include "rmnet_shs_core.h"
#include "rmnet_shs_wq_genl.h"

static struct net_device __rcu *rmnet_shs_vnd;
static bool rmnet_shs_ready;

bool rmnet_shs_active(void)
{
	return rtnl_dereference(rmnet_shs_vnd) != NULL;
}

/* The stock scheduler has one shared flow table and an eight-CPU mask. */
void rmnet_shs_vnd_up(struct net_device *dev, struct rmnet_port *port)
{
	ASSERT_RTNL();

	if (!rmnet_shs_ready || rcu_access_pointer(rmnet_shs_vnd) ||
	    port->rmnet_mode != RMNET_EPMODE_VND ||
	    !net_eq(dev_net(dev), &init_net) || nr_cpu_ids != DATARMNETc6782fed88 ||
	    !strstarts(dev->name, "rmnet_data") ||
	    !(READ_ONCE(port->data_format) & RMNET_INGRESS_FORMAT_DL_MARKER_V2))
		return;

	if (DATARMNETe6e8431304())
		return;
	rmnet_shs_init_state(port, dev);
	if (DATARMNET3ae0d614d6()) {
		DATARMNET9297340f58(0);
		return;
	}
	if (rmnet_shs_attach_endpoint(dev)) {
		DATARMNETf7dcab9a9e();
		DATARMNET9297340f58(0);
		return;
	}
	DATARMNETe1f95274f1();
	DATARMNETecc0627c70.DATARMNETf5ab31b9b0 = 1;
	DATARMNETe46c480d71();
	DATARMNET7b6c061b06();
	rcu_assign_pointer(rmnet_shs_vnd, dev);
	rmnet_shs_powersave(port);
}

void rmnet_shs_vnd_down(struct net_device *dev)
{
	unsigned int mode;

	ASSERT_RTNL();
	if (rtnl_dereference(rmnet_shs_vnd) != dev)
		return;

	RCU_INIT_POINTER(rmnet_shs_vnd, NULL);
	synchronize_net();
	mode = DATARMNET02cdd9b125();
	DATARMNETf7dcab9a9e();
	rmnet_shs_genl_reset();
	DATARMNET9297340f58(mode);
}

void rmnet_shs_port_exit(struct rmnet_port *port)
{
	struct net_device *dev = rtnl_dereference(rmnet_shs_vnd);

	if (dev && DATARMNETecc0627c70.port == port)
		rmnet_shs_vnd_down(dev);
}

bool rmnet_shs_ingress(struct sk_buff *skb)
{
	struct rmnet_shs_clnt_s config = {};

	guard(rcu)();
	if (rcu_dereference(rmnet_shs_vnd) != skb->dev ||
	    !rmnet_shs_can_steer(skb))
		return false;

	config.config = RMNET_SHS_STMP_ALL;
	DATARMNET756778f14f(skb, &config);
	return true;
}

void rmnet_shs_marker(struct rmnet_port *port, bool start, u32 seq, u32 packets)
{
	guard(rcu)();
	if (!rcu_dereference(rmnet_shs_vnd) || READ_ONCE(DATARMNETecc0627c70.port) != port)
		return;

	if (start)
		rmnet_shs_burst_start(seq, packets);
	else
		rmnet_shs_burst_end(seq);
}

void rmnet_shs_powersave(struct rmnet_port *port)
{
#if IS_ENABLED(CONFIG_RMNET_DFC)
	guard(rcu)();
	if (rcu_dereference(rmnet_shs_vnd) && READ_ONCE(DATARMNETecc0627c70.port) == port)
		rmnet_shs_wq_powersave(READ_ONCE(port->dfc_powersave) &&
				      (READ_ONCE(port->data_format) & RMNET_FORMAT_PS_NOTIF));
#endif
}

static int __init rmnet_shs_init(void)
{
	int ret = DATARMNET0dbc627e8f();

	if (ret)
		return ret;
	rmnet_shs_ready = true;
	return 0;
}
device_initcall(rmnet_shs_init);
