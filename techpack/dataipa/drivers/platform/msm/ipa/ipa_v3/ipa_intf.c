// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2013-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022 Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * Android IPA WAN notifications from ipa_intf.c and rmnet_ipa.c.
 */

#include <linux/compat.h>
#include <linux/kfifo.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/pm_runtime.h>
#include <linux/poll.h>
#include <linux/rtnetlink.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/msm_ipa.h>
#include <uapi/linux/msm_rmnet.h>

#include "ipa_intf.h"

#define MAX_NUM_OF_MUX_CHANNEL	15
#define IPA_APP_VOTE_MAX	500

struct ipa_wan_notification {
	struct ipa_msg_meta meta;
	union {
		struct ipa_mtu_info mtu;
		struct ipa_coalesce_info coalesce;
	};
};

struct ipa_wan_mux {
	u8 id;
	char name[IFNAMSIZ];
	u16 mtu_v4;
	u16 mtu_v6;
};

struct ipa_wan {
	struct miscdevice misc;
	struct kref ref;
	wait_queue_head_t wait;
	spinlock_t lock;
	DECLARE_KFIFO(events, struct ipa_wan_notification, 128);
	bool dead;

	/* Serialized by RTNL until the modem netdev has been unregistered. */
	unsigned int votes;
	unsigned int count;
	struct ipa_wan_mux mux[MAX_NUM_OF_MUX_CHANNEL];
};

static void ipa_wan_free(struct kref *ref)
{
	kfree(container_of(ref, struct ipa_wan, ref));
}

static int ipa_wan_open(struct inode *inode, struct file *file)
{
	struct ipa_wan *wan = container_of(file->private_data, struct ipa_wan, misc);

	/* misc_open() and misc_deregister() are serialized by misc_mtx. */
	kref_get(&wan->ref);
	file->private_data = wan;
	return stream_open(inode, file);
}

static int ipa_wan_release(struct inode *inode, struct file *file)
{
	struct ipa_wan *wan = file->private_data;

	kref_put(&wan->ref, ipa_wan_free);
	return 0;
}

static __poll_t ipa_wan_ready(struct ipa_wan *wan)
{
	guard(spinlock)(&wan->lock);
	if (wan->dead)
		return EPOLLHUP;
	return kfifo_is_empty(&wan->events) ? 0 : EPOLLIN | EPOLLRDNORM;
}

static __poll_t ipa_wan_poll(struct file *file, poll_table *wait)
{
	struct ipa_wan *wan = file->private_data;

	poll_wait(file, &wan->wait, wait);
	return ipa_wan_ready(wan);
}

static ssize_t ipa_wan_read(struct file *file, char __user *buf, size_t count,
			    loff_t *pos)
{
	struct ipa_wan *wan = file->private_data;
	struct ipa_wan_notification event;
	size_t len;
	int ret;

	if (!count)
		return 0;

	for (;;) {
		spin_lock(&wan->lock);
		if (wan->dead) {
			spin_unlock(&wan->lock);
			return -ENODEV;
		}
		if (kfifo_peek(&wan->events, &event))
			break;
		spin_unlock(&wan->lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(wan->wait, ipa_wan_ready(wan));
		if (ret)
			return ret;
	}

	/* A short read must not discard the pending notification. */
	len = sizeof(event.meta) + event.meta.msg_len;
	if (count >= len)
		kfifo_skip(&wan->events);
	spin_unlock(&wan->lock);

	if (count < len)
		return -EMSGSIZE;
	return copy_to_user(buf, &event, len) ? -EFAULT : (ssize_t)len;
}

static long ipa_wan_query(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ipa_wan *wan = file->private_data;

	if (READ_ONCE(wan->dead))
		return -ENODEV;
	if (cmd != IPA_IOC_GET_HW_VERSION)
		return -ENOTTY;

	/* This interface is registered only for IPA v4.11. */
	return put_user(IPA_HW_v4_11, (enum ipa_hw_type __user *)arg);
}

#ifdef CONFIG_COMPAT
static long ipa_wan_compat_query(struct file *file, unsigned int cmd, unsigned long arg)
{
	if (cmd != _IOWR(IPA_IOC_MAGIC, IPA_IOCTL_GET_HW_VERSION, compat_uptr_t))
		return -ENOTTY;
	return ipa_wan_query(file, IPA_IOC_GET_HW_VERSION, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations ipa_wan_fops = {
	.owner = THIS_MODULE,
	.open = ipa_wan_open,
	.release = ipa_wan_release,
	.read = ipa_wan_read,
	.poll = ipa_wan_poll,
	.unlocked_ioctl = ipa_wan_query,
#ifdef CONFIG_COMPAT
	.compat_ioctl = ipa_wan_compat_query,
#endif
};

static int ipa_wan_notify(struct ipa_wan *wan, const struct ipa_wan_notification *event)
{
	scoped_guard(spinlock, &wan->lock) {
		if (!kfifo_put(&wan->events, *event))
			return -ENOSPC;
	}
	wake_up_interruptible(&wan->wait);
	return 0;
}

static int ipa_wan_add_mux(struct ipa_wan *wan, u32 id, const char *name)
{
	struct ipa_wan_mux *mux;
	unsigned int i;

	if (id >= U8_MAX || strnlen(name, IFNAMSIZ) == IFNAMSIZ || !dev_valid_name(name))
		return -EINVAL;

	for (i = 0; i < wan->count; i++) {
		mux = &wan->mux[i];
		if (mux->id == id)
			return strcmp(mux->name, name) ? -EEXIST : 0;
		if (!strcmp(mux->name, name))
			return -EEXIST;
	}
	if (wan->count == ARRAY_SIZE(wan->mux))
		return -ENOSPC;

	/* RMNET creates the data link over rtnetlink. Netmgr reports its
	 * mux mapping here so IPACM can track each address family's MTU.
	 */
	mux = &wan->mux[wan->count++];
	mux->id = id;
	strscpy(mux->name, name);
	return 0;
}

static int ipa_wan_mtu(struct ipa_wan *wan, struct rmnet_ioctl_extended_s *req,
		       void __user *data)
{
	struct ipa_wan_notification event = {};
	struct ipa_mtu_info *mtu = &event.mtu;
	const char *name = req->u.mtu_params.if_name;
	u16 v4 = req->u.mtu_params.mtu_v4;
	u16 v6 = req->u.mtu_params.mtu_v6;
	struct ipa_wan_mux *mux;
	unsigned int i;
	int ret;

	for (i = 0; i < wan->count; i++)
		if (!strncmp(wan->mux[i].name, name, IFNAMSIZ))
			break;
	if (i == wan->count)
		return -ENODEV;
	mux = &wan->mux[i];

	if (req->extended_ioctl == RMNET_IOCTL_GET_MTU) {
		req->u.mtu_params.mtu_v4 = mux->mtu_v4;
		req->u.mtu_params.mtu_v6 = mux->mtu_v6;
		return copy_to_user(data, req, sizeof(*req)) ? -EFAULT : 0;
	}
	if (!v4 && !v6)
		return 0;

	event.meta.msg_type = IPA_SET_MTU;
	event.meta.msg_len = sizeof(*mtu);
	strscpy(mtu->if_name, mux->name);
	mtu->ip_type = v4 && v6 ? IPA_IP_MAX : v4 ? IPA_IP_v4 : IPA_IP_v6;
	mtu->mtu_v4 = v4 ?: mux->mtu_v4;
	mtu->mtu_v6 = v6 ?: mux->mtu_v6;
	ret = ipa_wan_notify(wan, &event);
	if (!ret) {
		mux->mtu_v4 = mtu->mtu_v4;
		mux->mtu_v6 = mtu->mtu_v6;
	}
	return ret;
}

static int ipa_wan_coalesce(struct ipa_wan *wan, u8 id, u32 flags)
{
	struct ipa_wan_notification event = {};

	if (id == U8_MAX || flags & ~(RMNET_IOCTL_COALESCING_FORMAT_TCP |
				      RMNET_IOCTL_COALESCING_FORMAT_UDP))
		return -EINVAL;

	event.meta.msg_type = flags ? IPA_COALESCE_ENABLE : IPA_COALESCE_DISABLE;
	event.meta.msg_len = sizeof(event.coalesce);
	event.coalesce.qmap_id = id;
	event.coalesce.tcp_enable = !!(flags & RMNET_IOCTL_COALESCING_FORMAT_TCP);
	event.coalesce.udp_enable = !!(flags & RMNET_IOCTL_COALESCING_FORMAT_UDP);
	return ipa_wan_notify(wan, &event);
}

/* Hold a single runtime PM reference while any NETMGR vote is outstanding. */
static int ipa_wan_sleep(struct ipa_wan *wan, bool allow)
{
	int ret;

	if (allow) {
		if (wan->votes && !--wan->votes)
			pm_runtime_put_autosuspend(wan->misc.parent);
		return 0;
	}
	if (wan->votes == IPA_APP_VOTE_MAX)
		return -EOVERFLOW;
	if (!wan->votes) {
		ret = pm_runtime_resume_and_get(wan->misc.parent);
		if (ret < 0)
			return ret;
	}
	wan->votes++;
	return 0;
}

int ipa_wan_ioctl(struct ipa_wan *wan, struct rmnet_ioctl_extended_s *req,
		  void __user *data)
{
	struct rmnet_ioctl_extended_s __user *user = data;

	ASSERT_RTNL();
	if (!wan)
		return -EOPNOTSUPP;
	if (copy_from_user(&req->u, &user->u, sizeof(req->u)))
		return -EFAULT;

	switch (req->extended_ioctl) {
	case RMNET_IOCTL_ADD_MUX_CHANNEL:
		return ipa_wan_add_mux(wan, req->u.rmnet_mux_val.mux_id,
				       req->u.rmnet_mux_val.vchannel_name);
	case RMNET_IOCTL_SET_MTU:
	case RMNET_IOCTL_GET_MTU:
		return ipa_wan_mtu(wan, req, data);
	case RMNET_IOCTL_SET_OFFLOAD:
		return ipa_wan_coalesce(wan, req->u.offload_params.mux_id,
					req->u.offload_params.flags);
	case RMNET_IOCTL_SET_SLEEP_STATE:
		return ipa_wan_sleep(wan, req->u.data);
	default:
		return -EOPNOTSUPP;
	}
}

struct ipa_wan *ipa_wan_register(struct device *dev)
{
	struct ipa_wan *wan;
	int ret;

	wan = kzalloc_obj(*wan);
	if (!wan)
		return ERR_PTR(-ENOMEM);

	kref_init(&wan->ref);
	init_waitqueue_head(&wan->wait);
	spin_lock_init(&wan->lock);
	INIT_KFIFO(wan->events);
	wan->misc.minor = MISC_DYNAMIC_MINOR;
	wan->misc.name = "ipa";
	wan->misc.fops = &ipa_wan_fops;
	wan->misc.parent = dev;
	wan->misc.mode = 0600;
	ret = misc_register(&wan->misc);
	if (ret) {
		kfree(wan);
		return ERR_PTR(ret);
	}
	return wan;
}

/* No ioctls can reach the netdev once unregister_netdev() returns. */
void ipa_wan_reset(struct ipa_wan *wan)
{
	if (!wan)
		return;
	if (wan->votes)
		pm_runtime_put_autosuspend(wan->misc.parent);
	wan->votes = 0;
	wan->count = 0;
	memset(wan->mux, 0, sizeof(wan->mux));
	guard(spinlock)(&wan->lock);
	kfifo_reset(&wan->events);
}

void ipa_wan_unregister(struct ipa_wan *wan)
{
	if (!wan)
		return;

	misc_deregister(&wan->misc);
	scoped_guard(spinlock, &wan->lock)
		WRITE_ONCE(wan->dead, true);
	wake_up_interruptible(&wan->wait);
	kref_put(&wan->ref, ipa_wan_free);
}
