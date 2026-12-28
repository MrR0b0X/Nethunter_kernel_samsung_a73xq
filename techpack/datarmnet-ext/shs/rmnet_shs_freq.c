/* Copyright (c) 2020 The Linux Foundation. All rights reserved.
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

#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/module.h>
#include <linux/pm_qos.h>
#include <linux/workqueue.h>

#include "rmnet_shs.h"
#include "rmnet_shs_freq.h"

struct rmnet_shs_freq_request {
	struct cpufreq_policy *policy;
	struct freq_qos_request request;
};

static DEFINE_PER_CPU(struct rmnet_shs_freq_request, shs_freq_requests);
static bool shs_freq_enabled = true;
static bool shs_freq_boosted;
static bool shs_freq_active;
module_param_named(freq_boost, shs_freq_enabled, bool, 0444);

static void rmnet_shs_set_frequency(struct work_struct *work)
{
	unsigned int cpu;
	bool boosted = READ_ONCE(shs_freq_boosted);

	for_each_possible_cpu(cpu) {
		struct rmnet_shs_freq_request *entry = &per_cpu(shs_freq_requests, cpu);
		int min_khz;

		if (!entry->policy)
			continue;
		min_khz = boosted ? entry->policy->cpuinfo.max_freq : FREQ_QOS_MIN_DEFAULT_VALUE;
		freq_qos_update_request(&entry->request, min_khz);
		if (boosted)
			trace_rmnet_freq_boost(cpu, min_khz);
		else
			trace_rmnet_freq_reset(cpu, min_khz);
	}
}
static DECLARE_WORK(shs_freq_work, rmnet_shs_set_frequency);

void DATARMNETfb7007f025(void)
{
	if (!READ_ONCE(shs_freq_active))
		return;

	WRITE_ONCE(shs_freq_boosted, true);
	queue_work(system_highpri_wq, &shs_freq_work);
}

void DATARMNET371703c28d(void)
{
	if (!READ_ONCE(shs_freq_active))
		return;

	WRITE_ONCE(shs_freq_boosted, false);
	queue_work(system_highpri_wq, &shs_freq_work);
}

int DATARMNETdf74db7e38(void)
{
	unsigned int cpu;

	WRITE_ONCE(shs_freq_active, false);
	cancel_work_sync(&shs_freq_work);
	for_each_possible_cpu(cpu) {
		struct rmnet_shs_freq_request *entry = &per_cpu(shs_freq_requests, cpu);

		if (!entry->policy)
			continue;
		freq_qos_remove_request(&entry->request);
		cpufreq_cpu_put(entry->policy);
		entry->policy = NULL;
	}
	return 0;
}

int DATARMNETe6e8431304(void)
{
	unsigned int cpu;
	int ret;

	if (!shs_freq_enabled)
		return 0;

	for_each_possible_cpu(cpu) {
		struct rmnet_shs_freq_request *entry = &per_cpu(shs_freq_requests, cpu);
		struct cpufreq_policy *policy;

		if (BIT(cpu) & DATARMNETbc3c416b77)
			continue;
		policy = cpufreq_cpu_get(cpu);
		if (!policy)
			continue;
		ret = freq_qos_add_request(&policy->constraints, &entry->request,
					   FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
		if (ret < 0) {
			cpufreq_cpu_put(policy);
			DATARMNETdf74db7e38();
			return ret;
		}
		entry->policy = policy;
	}

	WRITE_ONCE(shs_freq_boosted, false);
	WRITE_ONCE(shs_freq_active, true);
	return 0;
}
