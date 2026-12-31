// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2014-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2018-2024 Linaro Ltd.
 */

#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/if_rmnet.h>
#include <linux/ipa_rmnet.h>
#include <linux/rtnetlink.h>
#include <linux/netdevice.h>
#include <linux/pm_runtime.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>
#include <net/pkt_sched.h>
#include <uapi/linux/msm_rmnet.h>

#include <linux/remoteproc/qcom_rproc.h>

#include "ipa.h"
#include "ipa_endpoint.h"
#include "ipa_intf.h"
#include "ipa_mem.h"
#include "ipa_modem.h"
#include "ipa_smp2p.h"
#include "ipa_table.h"
#include "ipa_uc.h"

#define IPA_NETDEV_NAME		"rmnet_ipa%d"
#define IPA_NETDEV_TAILROOM	0	/* for padding by mux layer */
#define IPA_NETDEV_TIMEOUT	10	/* seconds */
#define IPA_CTL_QUEUE_LIMIT	512
#define IPA_RMNET_EPID		1	/* Logical IPA endpoint in the modem ABI */

enum ipa_modem_state {
	IPA_MODEM_STATE_STOPPED	= 0,
	IPA_MODEM_STATE_STARTING,
	IPA_MODEM_STATE_RUNNING,
	IPA_MODEM_STATE_STOPPING,
};

/**
 * struct ipa_priv - IPA network device private data
 * @ipa:	IPA pointer
 * @tx:		Transmit endpoint pointer
 * @rx:		Receive endpoint pointer
 * @work:	Work structure used to wake the modem netdev TX queue
 * @ctl_tx:	Dedicated control TX endpoint
 * @ctl_rx:	Dedicated control RX endpoint
 * @ctl:	Control packet client, protected by RCU for RX
 * @ctl_queue:	Pending control packets, also serializes changes to ctl_online
 * @ctl_work:	Drain the control queue with the hardware powered
 * @ctl_online:	Both endpoints running and advertised to the modem
 */
struct ipa_priv {
	struct ipa *ipa;
	struct ipa_endpoint *tx;
	struct ipa_endpoint *rx;
	struct work_struct work;
	struct ipa_endpoint *ctl_tx;
	struct ipa_endpoint *ctl_rx;
	struct ipa_rmnet_ctl __rcu *ctl;
	struct sk_buff_head ctl_queue;
	struct delayed_work ctl_work;
	bool ctl_online;
};

static int ipa_ctl_enable(struct ipa_priv *priv)
{
	struct ipa_rmnet_ctl *ctl = rtnl_dereference(priv->ctl);
	int ret;

	ret = ipa_endpoint_enable_one(priv->ctl_tx);
	if (ret)
		return ret;
	ret = ipa_endpoint_enable_one(priv->ctl_rx);
	if (ret)
		goto disable_tx;

	ret = ipa_qmi_ctl_notify(priv->ipa, true);
	if (ret)
		goto disable_rx;

	scoped_guard(spinlock_bh, &priv->ctl_queue.lock)
		WRITE_ONCE(priv->ctl_online, true);
	ctl->state(ctl, true);
	return 0;

disable_rx:
	ipa_endpoint_disable_one(priv->ctl_rx);
disable_tx:
	ipa_endpoint_disable_one(priv->ctl_tx);
	return ret;
}

static void ipa_ctl_disable(struct ipa_priv *priv)
{
	struct ipa_rmnet_ctl *ctl = rtnl_dereference(priv->ctl);
	struct ipa *ipa = priv->ipa;
	int ret;

	if (!priv->ctl_online)
		return;

	scoped_guard(spinlock_bh, &priv->ctl_queue.lock)
		WRITE_ONCE(priv->ctl_online, false);
	synchronize_net();
	ctl->state(ctl, false);
	cancel_delayed_work_sync(&priv->ctl_work);
	skb_queue_purge(&priv->ctl_queue);

	ret = pm_runtime_resume_and_get(ipa->dev);
	if (ret < 0)
		return;
	ipa_qmi_ctl_notify(ipa, false);
	ipa_endpoint_disable_one(priv->ctl_rx);
	ipa_endpoint_disable_one(priv->ctl_tx);
	pm_runtime_put_autosuspend(ipa->dev);
}

static void ipa_ctl_xmit_work(struct work_struct *work)
{
	struct ipa_priv *priv = container_of(to_delayed_work(work), struct ipa_priv, ctl_work);
	struct device *dev = priv->ipa->dev;
	struct sk_buff *skb;
	int ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0) {
		skb_queue_purge(&priv->ctl_queue);
		return;
	}

	while (READ_ONCE(priv->ctl_online) && (skb = skb_dequeue(&priv->ctl_queue))) {
		local_bh_disable();
		ret = ipa_endpoint_skb_tx(priv->ctl_tx, skb);
		local_bh_enable();
		if (!ret)
			continue;
		if (ret == -EBUSY) {
			guard(spinlock_bh)(&priv->ctl_queue.lock);
			if (priv->ctl_online) {
				__skb_queue_head(&priv->ctl_queue, skb);
				mod_delayed_work(system_wq, &priv->ctl_work, 1);
				break;
			}
		}
		dev_kfree_skb_any(skb);
	}
	pm_runtime_put_autosuspend(dev);
}

/** ipa_open() - Opens the modem network interface */
static int ipa_open(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	dev = ipa->dev;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(priv->tx);
	if (ret)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(priv->rx);
	if (ret)
		goto err_disable_tx;

	netif_start_queue(netdev);

	if (rtnl_dereference(priv->ctl)) {
		ret = ipa_ctl_enable(priv);
		if (ret)
			netdev_warn(netdev, "error %d reopening IPA control channels\n", ret);
	}

	(void)pm_runtime_put_autosuspend(dev);

	return 0;

err_disable_tx:
	ipa_endpoint_disable_one(priv->tx);
err_power_put:
	pm_runtime_put_noidle(dev);

	return ret;
}

/** ipa_stop() - Stops the modem network interface. */
static int ipa_stop(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	ipa_ctl_disable(priv);

	dev = ipa->dev;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto out_power_put;

	netif_stop_queue(netdev);

	ipa_endpoint_disable_one(priv->rx);
	ipa_endpoint_disable_one(priv->tx);
out_power_put:
	(void)pm_runtime_put_autosuspend(dev);

	return 0;
}

/** ipa_start_xmit() - Transmit an skb
 * @skb:	Socket buffer to be transmitted
 * @netdev:	Network device
 *
 * Return: NETDEV_TX_OK if successful (or dropped), NETDEV_TX_BUSY otherwise

 * Normally NETDEV_TX_OK indicates the buffer was successfully transmitted.
 * If the buffer has an unexpected protocol or its size is out of range it
 * is quietly dropped, returning NETDEV_TX_OK.  NETDEV_TX_BUSY indicates
 * the buffer cannot be sent at this time and should retried later.
 */
static netdev_tx_t
ipa_start_xmit(struct sk_buff *skb, struct net_device *netdev)
{
	struct net_device_stats *stats = &netdev->stats;
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa_endpoint *endpoint;
	struct ipa *ipa = priv->ipa;
	u32 skb_len = skb->len;
	struct device *dev;
	int ret;

	if (!skb_len)
		goto err_drop_skb;

	endpoint = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	if (endpoint->config.qmap && skb->protocol != htons(ETH_P_MAP))
		goto err_drop_skb;

	/* The hardware must be powered for us to transmit, so if we're not
	 * ready we want the network stack to stop queueing until power is
	 * ACTIVE.  Once runtime resume has completed, we inform the network
	 * stack it's OK to try transmitting again.
	 *
	 * We learn from pm_runtime_get() whether the hardware is powered.
	 * If it was not, powering up is either started or already underway.
	 * And in that case we want to disable queueing, expecting it to be
	 * re-enabled once power is ACTIVE.  But runtime PM and network
	 * transmit run concurrently, and if we're not careful the requests
	 * to stop and start queueing could occur in the wrong order.
	 *
	 * For that reason we *always* stop queueing here, *before* the call
	 * to pm_runtime_get().  If we determine here that power is ACTIVE,
	 * we restart queueing before transmitting the SKB.  Otherwise
	 * queueing will eventually be enabled after resume completes.
	 */
	netif_stop_queue(netdev);

	dev = ipa->dev;
	ret = pm_runtime_get(dev);
	if (ret < 1) {
		/* If a resume won't happen, just drop the packet */
		if (ret < 0 && ret != -EINPROGRESS) {
			netif_wake_queue(netdev);
			pm_runtime_put_noidle(dev);
			goto err_drop_skb;
		}

		pm_runtime_put_noidle(dev);

		return NETDEV_TX_BUSY;
	}

	netif_wake_queue(netdev);

	ret = ipa_endpoint_skb_tx(endpoint, skb);

	(void)pm_runtime_put_autosuspend(dev);

	if (ret) {
		if (ret != -E2BIG)
			return NETDEV_TX_BUSY;
		goto err_drop_skb;
	}

	stats->tx_packets++;
	stats->tx_bytes += skb_len;

	return NETDEV_TX_OK;

err_drop_skb:
	dev_kfree_skb_any(skb);
	stats->tx_dropped++;

	return NETDEV_TX_OK;
}

void ipa_modem_skb_rx(struct ipa_endpoint *endpoint, struct sk_buff *skb)
{
	struct net_device *netdev = endpoint->netdev;
	struct net_device_stats *stats = &netdev->stats;
	struct ipa_priv *priv = netdev_priv(netdev);

	if (endpoint == priv->ctl_rx) {
		struct ipa_rmnet_ctl *ctl;

		guard(rcu)();
		ctl = rcu_dereference(priv->ctl);
		if (skb && ctl && READ_ONCE(priv->ctl_online))
			ctl->receive(ctl, skb);
		else
			kfree_skb(skb);
		return;
	}

	if (skb) {
		skb->dev = netdev;
		skb->protocol = htons(ETH_P_MAP);
		stats->rx_packets++;
		stats->rx_bytes += skb->len;

		(void)netif_receive_skb(skb);
	} else {
		stats->rx_dropped++;
	}
}

static int ipa_rmnet_ioctl_extended(struct net_device *netdev, void __user *data)
{
	struct rmnet_ioctl_extended_s reply = {};
	struct ipa_priv *priv = netdev_priv(netdev);

	if (!ns_capable(dev_net(netdev)->user_ns, CAP_NET_ADMIN))
		return -EPERM;
	if (copy_from_user(&reply.extended_ioctl, data, sizeof(reply.extended_ioctl)))
		return -EFAULT;

	switch (reply.extended_ioctl) {
	case RMNET_IOCTL_GET_SUPPORTED_FEATURES:
		/* The IPA driver owns ingress and egress pipe setup. */
		if (priv->ipa->wan && net_eq(dev_net(netdev), &init_net))
			reply.u.data = RMNET_IOCTL_FEAT_NOTIFY_MUX_CHANNEL;
		break;
	case RMNET_IOCTL_ADD_MUX_CHANNEL:
	case RMNET_IOCTL_GET_MTU:
	case RMNET_IOCTL_SET_MTU:
	case RMNET_IOCTL_SET_OFFLOAD:
	case RMNET_IOCTL_SET_SLEEP_STATE:
		/* /dev/ipa and its power votes belong to the host modem. */
		if (!net_eq(dev_net(netdev), &init_net))
			return -EOPNOTSUPP;
		return ipa_wan_ioctl(priv->ipa->wan, &reply, data);
	case RMNET_IOCTL_GET_EPID:
		reply.u.data = IPA_RMNET_EPID;
		break;
	case RMNET_IOCTL_GET_DRIVER_NAME:
		strscpy(reply.u.if_name, netdev->name, sizeof(reply.u.if_name));
		break;
	case RMNET_IOCTL_GET_EP_PAIR:
		reply.u.ipa_ep_pair.consumer_pipe_num = priv->tx->endpoint_id;
		reply.u.ipa_ep_pair.producer_pipe_num = priv->rx->endpoint_id;
		break;
	case RMNET_IOCTL_GET_SG_SUPPORT:
		reply.u.data = !!(netdev->hw_features & NETIF_F_SG);
		break;
	default:
		return -EOPNOTSUPP;
	}

	return copy_to_user(data, &reply, sizeof(reply)) ? -EFAULT : 0;
}

static int ipa_rmnet_ioctl(struct net_device *netdev, struct ifreq *ifr,
			   void __user *data, int cmd)
{
	struct rmnet_ioctl_data_s reply = {};
	struct ipa_priv *priv = netdev_priv(netdev);

	if (!priv->ctl_tx || !priv->ctl_rx)
		return -EOPNOTSUPP;

	switch (cmd) {
	case RMNET_IOCTL_GET_LLP:
	case RMNET_IOCTL_GET_OPMODE:
		reply.u.operation_mode = RMNET_MODE_LLP_IP;
		break;
	case RMNET_IOCTL_GET_QOS:
		reply.u.operation_mode = RMNET_MODE_NONE;
		break;
	case RMNET_IOCTL_EXTENDED:
		return ipa_rmnet_ioctl_extended(netdev, data);
	default:
		return -EOPNOTSUPP;
	}

	return copy_to_user(data, &reply, sizeof(reply)) ? -EFAULT : 0;
}

static const struct net_device_ops ipa_modem_ops = {
	.ndo_open	= ipa_open,
	.ndo_stop	= ipa_stop,
	.ndo_start_xmit	= ipa_start_xmit,
	.ndo_siocdevprivate = ipa_rmnet_ioctl,
};

int ipa_rmnet_ctl_register(struct net_device *dev, struct ipa_rmnet_ctl *ctl)
{
	struct ipa_priv *priv;
	int ret;

	ASSERT_RTNL();
	if (dev->netdev_ops != &ipa_modem_ops)
		return -EOPNOTSUPP;
	priv = netdev_priv(dev);
	if (!priv->ctl_tx || !priv->ctl_rx)
		return -EOPNOTSUPP;
	if (!netif_running(dev))
		return -ENETDOWN;
	if (rtnl_dereference(priv->ctl))
		return -EBUSY;

	ret = pm_runtime_resume_and_get(priv->ipa->dev);
	if (ret < 0)
		return ret;
	rcu_assign_pointer(priv->ctl, ctl);
	ret = ipa_ctl_enable(priv);
	if (ret) {
		RCU_INIT_POINTER(priv->ctl, NULL);
		synchronize_net();
	}
	pm_runtime_put_autosuspend(priv->ipa->dev);

	return ret;
}
EXPORT_SYMBOL_GPL(ipa_rmnet_ctl_register);

void ipa_rmnet_ctl_unregister(struct net_device *dev, struct ipa_rmnet_ctl *ctl)
{
	struct ipa_priv *priv;

	ASSERT_RTNL();
	if (dev->netdev_ops != &ipa_modem_ops)
		return;
	priv = netdev_priv(dev);
	if (rtnl_dereference(priv->ctl) != ctl)
		return;

	ipa_ctl_disable(priv);
	RCU_INIT_POINTER(priv->ctl, NULL);
	synchronize_net();
}
EXPORT_SYMBOL_GPL(ipa_rmnet_ctl_unregister);

int ipa_rmnet_ctl_send(struct net_device *dev, struct ipa_rmnet_ctl *ctl, struct sk_buff *skb)
{
	struct ipa_priv *priv;

	if (dev->netdev_ops != &ipa_modem_ops)
		return -EOPNOTSUPP;
	priv = netdev_priv(dev);

	guard(spinlock_bh)(&priv->ctl_queue.lock);
	if (!priv->ctl_online || rcu_access_pointer(priv->ctl) != ctl)
		return -ENETDOWN;
	if (skb_queue_len(&priv->ctl_queue) >= IPA_CTL_QUEUE_LIMIT)
		return -ENOBUFS;

	__skb_queue_tail(&priv->ctl_queue, skb);
	mod_delayed_work(system_wq, &priv->ctl_work, 0);
	return 0;
}
EXPORT_SYMBOL_GPL(ipa_rmnet_ctl_send);

/** ipa_modem_netdev_setup() - netdev setup function for the modem */
static void ipa_modem_netdev_setup(struct net_device *netdev)
{
	netdev->netdev_ops = &ipa_modem_ops;

	netdev->header_ops = NULL;
	netdev->type = ARPHRD_RAWIP;
	netdev->hard_header_len = 0;
	netdev->min_header_len = ETH_HLEN;
	netdev->min_mtu = ETH_MIN_MTU;
	netdev->max_mtu = IPA_MTU;
	netdev->mtu = netdev->max_mtu;
	netdev->addr_len = 0;
	netdev->tx_queue_len = DEFAULT_TX_QUEUE_LEN;
	netdev->flags &= ~(IFF_BROADCAST | IFF_MULTICAST);
	netdev->priv_flags |= IFF_TX_SKB_SHARING;
	eth_broadcast_addr(netdev->broadcast);

	/* The endpoint is configured for QMAP */
	netdev->needed_headroom = sizeof(struct rmnet_map_header);
	netdev->needed_tailroom = IPA_NETDEV_TAILROOM;
	netdev->watchdog_timeo = IPA_NETDEV_TIMEOUT * HZ;
	netdev->hw_features = NETIF_F_SG;
}

/** ipa_modem_suspend() - suspend callback
 * @netdev:	Network device
 *
 * Suspend the modem's endpoints.
 */
void ipa_modem_suspend(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);

	if (priv->ctl_rx) {
		ipa_endpoint_suspend_one(priv->ctl_rx);
		ipa_endpoint_suspend_one(priv->ctl_tx);
	}
	if (netdev->flags & IFF_UP) {
		ipa_endpoint_suspend_one(priv->rx);
		ipa_endpoint_suspend_one(priv->tx);
	}
}

/**
 * ipa_modem_wake_queue_work() - enable modem netdev queue
 * @work:	Work structure
 *
 * Re-enable transmit on the modem network device.  This is called
 * in (power management) work queue context, scheduled when resuming
 * the modem.  We can't enable the queue directly in ipa_modem_resume()
 * because transmits restart the instant the queue is awakened; but the
 * device power state won't be ACTIVE until *after* ipa_modem_resume()
 * returns.  A transmit restarted before that would stop the queue
 * again and get -EINPROGRESS from pm_runtime_get(), and with this
 * work having already run, nothing would ever wake the queue again.
 * So wait for the resume to complete before waking the queue.
 */
static void ipa_modem_wake_queue_work(struct work_struct *work)
{
	struct ipa_priv *priv = container_of(work, struct ipa_priv, work);
	struct device *dev = priv->ipa->dev;
	int ret;

	ret = pm_runtime_get_sync(dev);

	/* Wake the queue even if the device could not be resumed, so
	 * that pending packets are dropped by the transmit path rather
	 * than stranded behind a stopped queue.
	 */
	netif_wake_queue(priv->tx->netdev);

	if (ret < 0)
		pm_runtime_put_noidle(dev);
	else
		(void)pm_runtime_put_autosuspend(dev);
}

/** ipa_modem_resume() - resume callback for runtime_pm
 * @dev: pointer to device
 *
 * Resume the modem's endpoints.
 */
void ipa_modem_resume(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);

	if (priv->ctl_rx) {
		ipa_endpoint_resume_one(priv->ctl_tx);
		ipa_endpoint_resume_one(priv->ctl_rx);
	}
	if (!(netdev->flags & IFF_UP))
		return;

	ipa_endpoint_resume_one(priv->tx);
	ipa_endpoint_resume_one(priv->rx);
	/* Arrange for the TX queue to be restarted */
	(void)queue_pm_work(&priv->work);
}

int ipa_modem_start(struct ipa *ipa)
{
	enum ipa_modem_state state;
	struct net_device *netdev;
	struct ipa_priv *priv;
	int ret;

	/* Only attempt to start the modem if it's stopped */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_STOPPED,
			       IPA_MODEM_STATE_STARTING);

	/* Silently ignore attempts when running, or when changing state */
	if (state != IPA_MODEM_STATE_STOPPED)
		return 0;

	netdev = alloc_netdev(sizeof(struct ipa_priv), IPA_NETDEV_NAME,
			      NET_NAME_UNKNOWN, ipa_modem_netdev_setup);
	if (!netdev) {
		ret = -ENOMEM;
		goto out_set_state;
	}

	SET_NETDEV_DEV(netdev, ipa->dev);
	priv = netdev_priv(netdev);
	priv->ipa = ipa;
	priv->tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	priv->rx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX];
	INIT_WORK(&priv->work, ipa_modem_wake_queue_work);
	priv->ctl_tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_CTL_TX];
	priv->ctl_rx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_CTL_RX];
	skb_queue_head_init(&priv->ctl_queue);
	INIT_DELAYED_WORK(&priv->ctl_work, ipa_ctl_xmit_work);
	if (priv->ctl_rx)
		priv->ctl_rx->netdev = netdev;

	priv->tx->netdev = netdev;
	priv->rx->netdev = netdev;

	ipa->modem_netdev = netdev;

	ret = register_netdev(netdev);
	if (ret) {
		ipa->modem_netdev = NULL;
		priv->rx->netdev = NULL;
		priv->tx->netdev = NULL;
		if (priv->ctl_rx)
			priv->ctl_rx->netdev = NULL;

		free_netdev(netdev);
	}

out_set_state:
	if (ret)
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	else
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_RUNNING);
	smp_mb__after_atomic();

	return ret;
}

int ipa_modem_stop(struct ipa *ipa)
{
	struct net_device *netdev = ipa->modem_netdev;
	enum ipa_modem_state state;

	/* Only attempt to stop the modem if it's running */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_RUNNING,
			       IPA_MODEM_STATE_STOPPING);

	/* Silently ignore attempts when already stopped */
	if (state == IPA_MODEM_STATE_STOPPED)
		return 0;

	/* If we're somewhere between stopped and starting, we're busy */
	if (state != IPA_MODEM_STATE_RUNNING)
		return -EBUSY;

	/* Clean up the netdev and endpoints if it was started */
	if (netdev) {
		struct ipa_priv *priv = netdev_priv(netdev);

		cancel_work_sync(&priv->work);
		unregister_netdev(netdev);
		ipa_wan_reset(ipa->wan);

		ipa->modem_netdev = NULL;
		priv->rx->netdev = NULL;
		priv->tx->netdev = NULL;
		if (priv->ctl_rx)
			priv->ctl_rx->netdev = NULL;

		free_netdev(netdev);
	}

	atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	smp_mb__after_atomic();

	return 0;
}

/* Treat a "clean" modem stop the same as a crash */
static void ipa_modem_crashed(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	int ret;

	/* Prevent the modem from triggering a call to ipa_setup() */
	ipa_smp2p_irq_disable_setup(ipa);

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		dev_err(dev, "error %d getting power to handle crash\n", ret);
		goto out_power_put;
	}

	ipa_endpoint_modem_pause_all(ipa, true);

	ipa_endpoint_modem_hol_block_clear_all(ipa);

	ipa_table_reset(ipa, true);

	ret = ipa_table_hash_flush(ipa);
	if (ret)
		dev_err(dev, "error %d flushing hash caches\n", ret);

	ret = ipa_endpoint_modem_exception_reset_all(ipa);
	if (ret)
		dev_err(dev, "error %d resetting exception endpoint\n", ret);

	ipa_endpoint_modem_pause_all(ipa, false);

	ret = ipa_modem_stop(ipa);
	if (ret)
		dev_err(dev, "error %d stopping modem\n", ret);

	/* Now prepare for the next modem boot */
	ret = ipa_mem_zero_modem(ipa);
	if (ret)
		dev_err(dev, "error %d zeroing modem memory regions\n", ret);

out_power_put:
	(void)pm_runtime_put_autosuspend(dev);
}

static int ipa_modem_notify(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	struct ipa *ipa = container_of(nb, struct ipa, nb);
	struct qcom_ssr_notify_data *notify_data = data;
	struct device *dev = ipa->dev;

	switch (action) {
	case QCOM_SSR_BEFORE_POWERUP:
		dev_info(dev, "received modem starting event\n");
		ipa_uc_power(ipa);
		ipa_smp2p_notify_reset(ipa);
		break;

	case QCOM_SSR_AFTER_POWERUP:
		dev_info(dev, "received modem running event\n");
		break;

	case QCOM_SSR_BEFORE_SHUTDOWN:
		dev_info(dev, "received modem %s event\n",
			 notify_data->crashed ? "crashed" : "stopping");
		if (ipa->setup_complete)
			ipa_modem_crashed(ipa);
		break;

	case QCOM_SSR_AFTER_SHUTDOWN:
		dev_info(dev, "received modem offline event\n");
		break;

	default:
		dev_err(dev, "received unrecognized event %lu\n", action);
		break;
	}

	return NOTIFY_OK;
}

int ipa_modem_config(struct ipa *ipa)
{
	void *notifier;

	if (ipa->version == IPA_VERSION_4_11 && ipa->name_map[IPA_ENDPOINT_AP_MODEM_CTL_RX]) {
		ipa->wan = ipa_wan_register(ipa->dev);
		if (IS_ERR(ipa->wan)) {
			dev_warn(ipa->dev, "could not register IPA WAN interface: %pe\n",
				 ipa->wan);
			ipa->wan = NULL;
		}
	}

	ipa->nb.notifier_call = ipa_modem_notify;

	notifier = qcom_register_ssr_notifier("mpss", &ipa->nb);
	if (IS_ERR(notifier)) {
		ipa_wan_unregister(ipa->wan);
		ipa->wan = NULL;
		return PTR_ERR(notifier);
	}

	ipa->notifier = notifier;

	return 0;
}

void ipa_modem_deconfig(struct ipa *ipa)
{
	struct device *dev = ipa->dev;
	int ret;

	ret = qcom_unregister_ssr_notifier(ipa->notifier, &ipa->nb);
	if (ret)
		dev_err(dev, "error %d unregistering notifier", ret);

	ipa_wan_unregister(ipa->wan);
	ipa->wan = NULL;
	ipa->notifier = NULL;
	memset(&ipa->nb, 0, sizeof(ipa->nb));
}
