// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2019, The Linux Foundation. All rights reserved. */

#include <linux/hashtable.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/pid.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <net/genetlink.h>

#include "rmnet_genl.h"

#define RMNET_CORE_PID_REPORT_MAX 32
#define RMNET_CORE_PID_TRACK_MAX 128

/* Values are part of the Qualcomm RMNET_CORE userspace ABI. */
enum {
	RMNET_CORE_CMD_PID_BPS = 1,
	RMNET_CORE_CMD_PID_BOOST,
};

enum {
	RMNET_CORE_ATTR_PID_BPS = 3,
	RMNET_CORE_ATTR_PID_BOOST,
};

struct rmnet_pid_report {
	struct {
		u64 tx_bps;
		u32 pid;
		u32 boost_remaining_ms;
	} list[RMNET_CORE_PID_REPORT_MAX];
	u64 timestamp;
	u16 list_len;
	u8 valid;
};

struct rmnet_pid_boost_request {
	struct {
		u32 boost_enabled;
		u32 boost_period;
		u32 pid;
	} list[RMNET_CORE_PID_REPORT_MAX];
	u64 timestamp;
	u16 list_len;
	u8 valid;
};

static_assert(sizeof(struct rmnet_pid_report) == 528);
static_assert(sizeof(struct rmnet_pid_boost_request) == 400);

struct rmnet_pid_state {
	struct hlist_node node;
	struct pid *pid;
	u64 last_sample_ns;
	u64 tx_bytes;
	u64 boost_until_ns;
	u32 pending_boost_ms;
};

static DEFINE_HASHTABLE(rmnet_pids, 7);
static DEFINE_SPINLOCK(rmnet_pids_lock);
static unsigned int rmnet_pid_count;
static bool rmnet_reporting;
static struct genl_family rmnet_core_family;

void rmnet_core_account_tx(unsigned int len)
{
	struct rmnet_pid_state *entry;
	struct pid *pid;

	if (!READ_ONCE(rmnet_reporting) || !in_task())
		return;

	pid = task_pid(current);
	spin_lock_bh(&rmnet_pids_lock);
	hash_for_each_possible(rmnet_pids, entry, node, pid_nr(pid)) {
		if (entry->pid != pid)
			continue;

		entry->tx_bytes += len;
		if (entry->pending_boost_ms) {
			entry->boost_until_ns = ktime_get_ns() +
				(u64)entry->pending_boost_ms * NSEC_PER_MSEC;
			entry->pending_boost_ms = 0;
		}
		goto unlock;
	}

	if (rmnet_pid_count < RMNET_CORE_PID_TRACK_MAX) {
		entry = kzalloc(sizeof(*entry), GFP_ATOMIC);
		if (entry) {
			entry->pid = get_pid(pid);
			entry->last_sample_ns = ktime_get_ns();
			entry->tx_bytes = len;
			hash_add(rmnet_pids, &entry->node, pid_nr(pid));
			rmnet_pid_count++;
		}
	}

unlock:
	spin_unlock_bh(&rmnet_pids_lock);
}

static void rmnet_remove_pid(struct rmnet_pid_state *entry)
{
	hash_del(&entry->node);
	put_pid(entry->pid);
	kfree(entry);
	rmnet_pid_count--;
}

static void rmnet_fill_pid_report(struct rmnet_pid_report *report)
{
	struct rmnet_pid_state *entry;
	struct hlist_node *tmp;
	unsigned int bucket;
	u64 now;

	spin_lock_bh(&rmnet_pids_lock);
	now = ktime_get_ns();
	hash_for_each_safe(rmnet_pids, bucket, tmp, entry, node) {
		unsigned int n = report->list_len;
		u64 elapsed = now - entry->last_sample_ns;

		if (!entry->tx_bytes && !entry->pending_boost_ms &&
		    entry->boost_until_ns <= now) {
			rmnet_remove_pid(entry);
			continue;
		}
		if (n == RMNET_CORE_PID_REPORT_MAX || !elapsed)
			continue;

		report->list[n].pid = pid_nr(entry->pid);
		report->list[n].tx_bps = mul_u64_u64_div_u64(entry->tx_bytes,
							   8ULL * NSEC_PER_SEC,
							   elapsed);
		if (entry->boost_until_ns > now)
			report->list[n].boost_remaining_ms =
				div_u64(entry->boost_until_ns - now, NSEC_PER_MSEC);
		report->list_len++;
		entry->last_sample_ns = now;
		entry->tx_bytes = 0;
	}
	spin_unlock_bh(&rmnet_pids_lock);
}

static int rmnet_report_pid_bps(struct sk_buff *skb, struct genl_info *info)
{
	struct rmnet_pid_report report = {
		.timestamp = ktime_get_real_ns(),
		.valid = 1,
	};
	struct sk_buff *reply;
	void *hdr;

	if (!info->attrs[RMNET_CORE_ATTR_PID_BPS])
		return -EINVAL;
	WRITE_ONCE(rmnet_reporting, true);

	reply = genlmsg_new(nla_total_size(sizeof(report)), GFP_KERNEL);
	if (!reply)
		return -ENOMEM;

	hdr = genlmsg_put(reply, 0, info->snd_seq + 1, &rmnet_core_family,
			  0, RMNET_CORE_CMD_PID_BPS);
	if (!hdr)
		goto free_reply;

	rmnet_fill_pid_report(&report);
	if (nla_put(reply, RMNET_CORE_ATTR_PID_BPS, sizeof(report), &report))
		goto free_reply;

	genlmsg_end(reply, hdr);
	return genlmsg_reply(reply, info);

free_reply:
	nlmsg_free(reply);
	return -EMSGSIZE;
}

static int rmnet_request_pid_boost(struct sk_buff *skb, struct genl_info *info)
{
	struct rmnet_pid_boost_request request;
	struct rmnet_pid_state *entry;
	unsigned int i, count;

	if (!info->attrs[RMNET_CORE_ATTR_PID_BOOST])
		return -EINVAL;
	nla_memcpy(&request, info->attrs[RMNET_CORE_ATTR_PID_BOOST], sizeof(request));
	if (!request.valid)
		return 0;

	count = min_t(unsigned int, request.list_len, RMNET_CORE_PID_REPORT_MAX);
	spin_lock_bh(&rmnet_pids_lock);
	for (i = 0; i < count; i++) {
		u32 pid = request.list[i].pid;

		if (!request.list[i].boost_enabled)
			continue;
		hash_for_each_possible(rmnet_pids, entry, node, pid) {
			if (pid_nr(entry->pid) == pid)
				entry->pending_boost_ms = request.list[i].boost_period;
		}
	}
	spin_unlock_bh(&rmnet_pids_lock);
	return 0;
}

static const struct nla_policy rmnet_core_policy[RMNET_CORE_ATTR_PID_BOOST + 1] = {
	[RMNET_CORE_ATTR_PID_BPS] = NLA_POLICY_EXACT_LEN(sizeof(struct rmnet_pid_report)),
	[RMNET_CORE_ATTR_PID_BOOST] = NLA_POLICY_EXACT_LEN(sizeof(struct rmnet_pid_boost_request)),
};

static const struct genl_ops rmnet_core_ops[] = {
	{
		.cmd = RMNET_CORE_CMD_PID_BPS,
		.flags = GENL_ADMIN_PERM,
		.doit = rmnet_report_pid_bps,
	},
	{
		.cmd = RMNET_CORE_CMD_PID_BOOST,
		.flags = GENL_ADMIN_PERM,
		.doit = rmnet_request_pid_boost,
	},
};

static struct genl_family rmnet_core_family = {
	.name = "RMNET_CORE",
	.version = 1,
	.maxattr = RMNET_CORE_ATTR_PID_BOOST,
	.policy = rmnet_core_policy,
	.module = THIS_MODULE,
	.ops = rmnet_core_ops,
	.n_ops = ARRAY_SIZE(rmnet_core_ops),
};

int rmnet_core_genl_init(void)
{
	return genl_register_family(&rmnet_core_family);
}

void rmnet_core_genl_exit(void)
{
	struct rmnet_pid_state *entry;
	struct hlist_node *tmp;
	unsigned int bucket;

	WRITE_ONCE(rmnet_reporting, false);
	genl_unregister_family(&rmnet_core_family);
	spin_lock_bh(&rmnet_pids_lock);
	hash_for_each_safe(rmnet_pids, bucket, tmp, entry, node)
		rmnet_remove_pid(entry);
	spin_unlock_bh(&rmnet_pids_lock);
}
