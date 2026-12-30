/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_IPA_RMNET_H
#define _LINUX_IPA_RMNET_H

#include <linux/errno.h>
#include <linux/kconfig.h>
#include <linux/types.h>

struct net_device;
struct sk_buff;

/* Dedicated IPA/QMAP control channel associated with an IPA data netdev. */
struct ipa_rmnet_ctl {
	void (*receive)(struct ipa_rmnet_ctl *ctl, struct sk_buff *skb);
	void (*state)(struct ipa_rmnet_ctl *ctl, bool online);
};

#if IS_REACHABLE(CONFIG_QCOM_IPA)
int ipa_rmnet_ctl_register(struct net_device *dev, struct ipa_rmnet_ctl *ctl);
void ipa_rmnet_ctl_unregister(struct net_device *dev, struct ipa_rmnet_ctl *ctl);
/* On success the driver owns the skb. */
int ipa_rmnet_ctl_send(struct net_device *dev, struct ipa_rmnet_ctl *ctl, struct sk_buff *skb);
#else
static inline int ipa_rmnet_ctl_register(struct net_device *dev, struct ipa_rmnet_ctl *ctl)
{
	return -EOPNOTSUPP;
}

static inline void ipa_rmnet_ctl_unregister(struct net_device *dev, struct ipa_rmnet_ctl *ctl)
{
}

static inline int ipa_rmnet_ctl_send(struct net_device *dev, struct ipa_rmnet_ctl *ctl,
				    struct sk_buff *skb)
{
	return -EOPNOTSUPP;
}
#endif

#endif
