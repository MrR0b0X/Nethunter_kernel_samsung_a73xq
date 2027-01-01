// SPDX-License-Identifier: GPL-2.0-only
/* Qualcomm SM7325 input votes using CPUFreq and the RPMh interconnect. */
#include <linux/cpufreq.h>
#include <linux/input/input_booster.h>
#include <linux/interconnect.h>
#include <linux/slab.h>

struct ib_cluster {
	struct freq_qos_request request;
	u32 max_khz;
};

struct ib_qos {
	struct icc_path *path;
	struct notifier_block notifier;
	struct mutex lock;
	u32 floor;
	bool stopping;
	struct ib_cluster clusters[];
};

/*
 * Samsung's virtual frequency table puts the Silver cluster at half
 * its hardware rate. Higher entries target Gold and Prime, with Silver
 * held at 1152 MHz. Kodiak's first policy covers CPUs 0 through 3.
 */
static u32 ib_cluster_floor(struct ib_qos *qos, unsigned int cpu)
{
	u32 silver_max = qos->clusters[0].max_khz;
	u32 limit = qos->clusters[cpu].max_khz;
	u32 floor = qos->floor;

	if (!silver_max || !floor)
		return FREQ_QOS_MIN_DEFAULT_VALUE;

	if (floor <= silver_max / 2)
		return cpu ? FREQ_QOS_MIN_DEFAULT_VALUE : floor * 2;

	return min(cpu ? floor : 1152000U, limit);
}

static void ib_update_clusters(struct ib_qos *qos)
{
	unsigned int cpu;

	for_each_possible_cpu(cpu) {
		struct freq_qos_request *req = &qos->clusters[cpu].request;

		if (freq_qos_request_active(req))
			freq_qos_update_request(req, ib_cluster_floor(qos, cpu));
	}
}

static int ib_policy(struct notifier_block *nb, unsigned long event, void *data)
{
	struct ib_qos *qos = container_of(nb, struct ib_qos, notifier);
	struct cpufreq_policy *policy = data;
	unsigned int cpu = cpumask_first(policy->related_cpus);
	struct freq_qos_request *req;
	int ret;

	if (cpu >= nr_cpu_ids)
		return NOTIFY_DONE;
	req = &qos->clusters[cpu].request;
	guard(mutex)(&qos->lock);
	if (qos->stopping)
		return NOTIFY_DONE;

	if (event == CPUFREQ_CREATE_POLICY && !freq_qos_request_active(req)) {
		qos->clusters[cpu].max_khz = policy->cpuinfo.max_freq;
		ret = freq_qos_add_request(&policy->constraints, req,
					   FREQ_QOS_MIN, ib_cluster_floor(qos, cpu));
		if (ret < 0) {
			qos->clusters[cpu].max_khz = 0;
			pr_warn_ratelimited("input_booster: CPU%u vote failed: %d\n",
					    cpu, ret);
		}
	} else if (event == CPUFREQ_REMOVE_POLICY && freq_qos_request_active(req)) {
		freq_qos_remove_request(req);
		qos->clusters[cpu].max_khz = 0;
	} else {
		return NOTIFY_DONE;
	}

	/* Gold or Prime may have appeared before Silver. */
	if (!cpu && qos->floor)
		ib_update_clusters(qos);
	return NOTIFY_OK;
}

static void ib_release_qos(void *data)
{
	struct ib_qos *qos = data;
	int cpu;

	/* Keep the removal notifier live until every request is detached. */
	scoped_guard(mutex, &qos->lock) {
		qos->stopping = true;
		for_each_possible_cpu(cpu) {
			struct freq_qos_request *req = &qos->clusters[cpu].request;

			if (freq_qos_request_active(req))
				freq_qos_remove_request(req);
		}
	}
	cpufreq_unregister_notifier(&qos->notifier, CPUFREQ_POLICY_NOTIFIER);
}

int ib_init_qos(struct device *dev, struct input_booster *ib)
{
	struct ib_qos *qos;
	int cpu, ret;

	qos = devm_kzalloc(dev, struct_size(qos, clusters, nr_cpu_ids), GFP_KERNEL);
	if (!qos)
		return -ENOMEM;
	ib->qos = qos;
	mutex_init(&qos->lock);
	qos->path = devm_of_icc_get(dev, NULL);
	if (IS_ERR(qos->path))
		return dev_err_probe(dev, PTR_ERR(qos->path), "DDR interconnect\n");

	qos->notifier.notifier_call = ib_policy;
	ret = cpufreq_register_notifier(&qos->notifier, CPUFREQ_POLICY_NOTIFIER);
	if (ret)
		return ret;

	cpus_read_lock();
	for_each_online_cpu(cpu) {
		struct cpufreq_policy *policy __free(put_cpufreq_policy) =
			cpufreq_cpu_get(cpu);

		if (policy)
			ib_policy(&qos->notifier, CPUFREQ_CREATE_POLICY, policy);
	}
	cpus_read_unlock();
	return devm_add_action_or_reset(dev, ib_release_qos, qos);
}

void ib_set_qos(struct input_booster *ib, u32 cpu_khz, u32 ddr_mhz)
{
	struct ib_qos *qos = ib->qos;
	int ret;

	scoped_guard(mutex, &qos->lock) {
		qos->floor = cpu_khz;
		ib_update_clusters(qos);
	}

	/* Samsung's Qualcomm bus table expresses the 4-byte vote in MHz. */
	ret = icc_set_bw(qos->path, 0, ddr_mhz * 4000);
	if (ret)
		pr_warn_ratelimited("input_booster: DDR vote failed: %d\n", ret);
}
