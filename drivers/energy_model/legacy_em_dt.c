// SPDX-License-Identifier: GPL-2.0
/*
 * Legacy Energy Model loading driver
 *
 * Copyright (C) 2018, ARM Ltd.
 * Written by: Quentin Perret, ARM Ltd.
 */

#define pr_fmt(fmt) "legacy-dt-em: " fmt

#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cpuset.h>
#include <linux/energy_model.h>
#include <linux/gfp.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/sort.h>

static cpumask_var_t cpus_to_visit;

struct em_state {
	unsigned long frequency;
	unsigned long power;
};

/* The EM core calls get_power() synchronously under em_loading_mutex. */
static struct em_state *states;
static int nr_states;

static void finish_em_loading_workfn(struct work_struct *work);
static DECLARE_WORK(finish_em_loading_work, finish_em_loading_workfn);

static DEFINE_MUTEX(em_loading_mutex);

static int get_power(unsigned long *mW, unsigned long *KHz, int cpu)
{
	int i;

	for (i = 0; i < nr_states - 1; i++) {
		if (states[i].frequency >= *KHz)
			break;
	}

	*KHz = states[i].frequency;
	*mW = states[i].power;

	return 0;
}

static int cmp_state_freq(const void *a, const void *b)
{
	const struct em_state *left = a, *right = b;

	return (left->frequency > right->frequency) -
	       (left->frequency < right->frequency);
}

static struct em_state *read_costs(struct device_node *np,
				   struct cpufreq_policy *policy, int *nstates)
{
	struct cpufreq_frequency_table *pos;
	const __be32 *cost;
	struct em_state *em;
	unsigned long scale;
	int len, rows, i, j;
	bool frequencies_in_khz;

	cost = of_get_property(np, "busy-cost-data", &len);
	if (!cost || !len || len % (2 * sizeof(*cost)))
		return ERR_PTR(-EINVAL);
	rows = len / (2 * sizeof(*cost));

	/* Qualcomm's first column is kHz across all speed bins. */
	frequencies_in_khz = of_device_is_compatible(np->parent, "sched-energy");
	*nstates = frequencies_in_khz ? cpufreq_table_count_valid_entries(policy) : rows;
	if (!*nstates)
		return ERR_PTR(-EINVAL);
	em = kcalloc(*nstates, sizeof(*em), GFP_KERNEL);
	if (!em)
		return ERR_PTR(-ENOMEM);

	if (frequencies_in_khz) {
		i = 0;
		cpufreq_for_each_valid_entry(pos, policy->freq_table) {
			em[i].frequency = pos->frequency;
			for (j = 0; j < rows - 1; j++)
				if (be32_to_cpu(cost[2 * j]) >= pos->frequency)
					break;
			em[i++].power = be32_to_cpu(cost[2 * j + 1]);
		}
		sort(em, *nstates, sizeof(*em), cmp_state_freq, NULL);
	} else {
		/* The ARM binding expresses capacities relative to the maximum. */
		scale = be32_to_cpu(cost[(rows - 1) * 2]);
		if (!scale) {
			kfree(em);
			return ERR_PTR(-EINVAL);
		}
		for (i = 0; i < rows; i++) {
			em[i].frequency = (unsigned long)be32_to_cpu(cost[2 * i]) *
				policy->cpuinfo.max_freq / scale;
			em[i].power = be32_to_cpu(cost[2 * i + 1]);
		}
	}
	return em;
}

static int init_em_dt_callback(struct notifier_block *nb, unsigned long val,
			       void *data)
{
	struct em_data_callback em_cb = EM_DATA_CB(get_power);
	struct cpufreq_policy *policy = data;
	struct device_node *cn, *cp;
	struct em_state *em;
	int cpu, nstates, ret = 0;

	if (val != CPUFREQ_NOTIFY)
		return NOTIFY_DONE;

	mutex_lock(&em_loading_mutex);
	cpu = cpumask_first(policy->related_cpus);
	if (em_cpu_get(cpu))
		goto registered;

	cn = of_get_cpu_node(cpu, NULL);
	cp = of_parse_phandle(cn, "sched-energy-costs", 0);
	of_node_put(cn);
	if (!cp)
		goto unlock;

	em = read_costs(cp, policy, &nstates);
	of_node_put(cp);
	if (IS_ERR(em)) {
		ret = PTR_ERR(em);
		goto unlock;
	}

	nr_states = nstates;
	states = em;
	ret = em_register_perf_domain(policy->related_cpus, nstates, &em_cb);
	states = NULL;
	kfree(em);
	if (ret)
		goto unlock;

registered:
	cpumask_andnot(cpus_to_visit, cpus_to_visit, policy->related_cpus);
	if (cpumask_empty(cpus_to_visit))
		schedule_work(&finish_em_loading_work);
unlock:
	mutex_unlock(&em_loading_mutex);
	if (ret)
		pr_err("CPU%d energy model registration failed: %d\n", cpu, ret);
	return NOTIFY_DONE;
}

static struct notifier_block init_em_dt_notifier = {
	.notifier_call = init_em_dt_callback,
};

static void finish_em_loading_workfn(struct work_struct *work)
{
	cpufreq_unregister_notifier(&init_em_dt_notifier,
				    CPUFREQ_POLICY_NOTIFIER);
	free_cpumask_var(cpus_to_visit);

	/* Let the scheduler know the Energy Model is ready. */
	rebuild_sched_domains();
}

static int __init register_cpufreq_notifier(void)
{
	int ret;

	if (!alloc_cpumask_var(&cpus_to_visit, GFP_KERNEL))
		return -ENOMEM;

	cpumask_copy(cpus_to_visit, cpu_possible_mask);

	ret = cpufreq_register_notifier(&init_em_dt_notifier,
					CPUFREQ_POLICY_NOTIFIER);

	if (ret)
		free_cpumask_var(cpus_to_visit);

	return ret;
}
core_initcall(register_cpufreq_notifier);
