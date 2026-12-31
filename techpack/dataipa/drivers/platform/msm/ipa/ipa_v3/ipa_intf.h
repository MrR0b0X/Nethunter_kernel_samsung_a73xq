/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _IPA_INTF_H_
#define _IPA_INTF_H_

#include <linux/types.h>

struct device;
struct ipa_wan;
struct rmnet_ioctl_extended_s;

struct ipa_wan *ipa_wan_register(struct device *dev);
void ipa_wan_unregister(struct ipa_wan *wan);
void ipa_wan_reset(struct ipa_wan *wan);
int ipa_wan_ioctl(struct ipa_wan *wan, struct rmnet_ioctl_extended_s *request,
		  void __user *data);

#endif
