// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2017-2019, The Linux Foundation. All rights reserved.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/cpu.h>
#include <linux/cpu_cooling.h>
#include <linux/cpufreq.h>
#include <linux/iopoll.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <linux/sched.h>

#include <asm/smp_plat.h>

#include <dt-bindings/clock/qcom,cpucc-sdm845.h>
#include <dt-bindings/regulator/qcom,rpmh-regulator-levels.h>

#define OSM_CORE_DCVS		0xbc
#define OSM_FREQ_LUT		0x110
#define OSM_VOLT_LUT		0x114
#define OSM_LUT_STRIDE		32
#define OSM_LUT_ROWS		40
#define OSM_PSTATE_STATUS	0x700
#define OSM_CURRENT_LVAL	GENMASK(23, 16)
#define OSM_DESIRED		0x920
#define OSM_CYCLE_COUNTER	0x9c0

enum osm_domain_id {
	OSM_L3, OSM_PWRCL, OSM_PERFCL, OSM_NUM_DOMAINS
};

struct osm_row {
	unsigned long hz;
	unsigned int uv;
	u8 cores;
	u8 lval;
};

struct osm_domain {
	void __iomem *base;
	struct osm_row lut[OSM_LUT_ROWS];
	struct cpufreq_frequency_table table[OSM_LUT_ROWS + 1];
	unsigned int nrows;
	unsigned int cores;
	unsigned int slots;
	struct regulator *mx;
	unsigned int turbo_hz;
	int mx_level;
	struct mutex lock;
	cpumask_t cpus;
	unsigned int l3_votes[5];
};

struct osm_clock {
	struct clk_init_data init;
	struct clk_hw hw;
	struct osm_domain *domain;
	int slot;
};

struct osm_cpu {
	struct osm_clock *clk;
	spinlock_t lock;
	u32 prev;
	u64 cycles;
	struct thermal_cooling_device *cooling;
};

struct osm {
	const char *xo_name;
	struct osm_domain domains[OSM_NUM_DOMAINS];
	struct osm_clock clocks[L3_GPU_VOTE_CLK + 1];
	struct osm_cpu cpus[NR_CPUS];
};

static const struct {
	const char *name;
	enum osm_domain_id domain;
	/* CPU slot (-1 for the whole cluster) or L3 voter index. */
	int slot;
} osm_clocks[] = {
	[L3_CLK]		= { "l3_clk", OSM_L3, 0 },
	[PWRCL_CLK]		= { "pwrcl_clk", OSM_PWRCL, -1 },
	[PERFCL_CLK]		= { "perfcl_clk", OSM_PERFCL, -1 },
	[L3_CLUSTER0_VOTE_CLK]	= { "l3_cluster0_vote_clk", OSM_L3, 1 },
	[L3_CLUSTER1_VOTE_CLK]	= { "l3_cluster1_vote_clk", OSM_L3, 2 },
	[L3_MISC_VOTE_CLK]	= { "l3_misc_vote_clk", OSM_L3, 3 },
	[L3_GPU_VOTE_CLK]	= { "l3_gpu_vote_clk", OSM_L3, 4 },
	[CPU0_PWRCL_CLK]	= { "cpu0_pwrcl_clk", OSM_PWRCL, 0 },
	[CPU1_PWRCL_CLK]	= { "cpu1_pwrcl_clk", OSM_PWRCL, 1 },
	[CPU2_PWRCL_CLK]	= { "cpu2_pwrcl_clk", OSM_PWRCL, 2 },
	[CPU3_PWRCL_CLK]	= { "cpu3_pwrcl_clk", OSM_PWRCL, 3 },
	[CPU4_PWRCL_CLK]	= { "cpu4_pwrcl_clk", OSM_PWRCL, 4 },
	[CPU5_PWRCL_CLK]	= { "cpu5_pwrcl_clk", OSM_PWRCL, 5 },
	[CPU6_PERFCL_CLK]	= { "cpu6_perfcl_clk", OSM_PERFCL, 0 },
	[CPU7_PERFCL_CLK]	= { "cpu7_perfcl_clk", OSM_PERFCL, 1 },
};

static unsigned int osm_desired(struct osm_domain *d, unsigned int slot)
{
	u32 index = readl_relaxed(d->base + OSM_DESIRED + 4 * slot);

	/* Firmware fills the unused tail of the LUT with its last row. */
	return min(index, d->nrows - 1);
}

static unsigned int osm_max_desired(struct osm_domain *d)
{
	unsigned int i, index = 0;

	for (i = 0; i < d->slots; i++)
		index = max(index, osm_desired(d, i));
	return index;
}

static int osm_vote_mx(struct osm_domain *d, int level)
{
	int ret;

	ret = regulator_set_voltage(d->mx, level, INT_MAX);
	if (!ret)
		d->mx_level = level;
	return ret;
}

static int osm_write_index(struct osm_domain *d, int slot, unsigned int index)
{
	unsigned int i, max_index;
	u32 status;
	int ret;

	if (d->slots == 1)
		slot = 0;

	if (d->mx && d->lut[index].hz >= d->turbo_hz &&
	    d->mx_level != RPMH_REGULATOR_LEVEL_TURBO) {
		ret = osm_vote_mx(d, RPMH_REGULATOR_LEVEL_TURBO);
		if (ret)
			return ret;
	}

	for (i = 0; i < d->slots; i++)
		if (slot < 0 || slot == i)
			writel_relaxed(index, d->base + OSM_DESIRED + 4 * i);
	readl_relaxed(d->base);

	if (!d->mx || d->mx_level == RPMH_REGULATOR_LEVEL_NOM)
		return 0;

	max_index = osm_max_desired(d);
	if (d->lut[max_index].hz >= d->turbo_hz)
		return 0;

	/* The desired register changes before the physical clock slows down. */
	ret = readl_poll_timeout(d->base + OSM_PSTATE_STATUS, status,
				 FIELD_GET(OSM_CURRENT_LVAL, status) <=
				 d->lut[max_index].lval, 50, 2000);
	if (ret)
		return ret;

	return osm_vote_mx(d, RPMH_REGULATOR_LEVEL_NOM);
}

static unsigned long osm_clk_recalc_rate(struct clk_hw *hw, unsigned long prate)
{
	struct osm_clock *c = container_of(hw, struct osm_clock, hw);
	struct osm_domain *d = c->domain;
	unsigned int index;

	if (!d->cores && c->slot > 0)
		index = READ_ONCE(d->l3_votes[c->slot]);
	else if (c->slot < 0)
		index = osm_max_desired(d);
	else
		index = osm_desired(d, d->slots == 1 ? 0 : c->slot);

	return d->lut[index].hz;
}

static unsigned int osm_index_for_rate(struct osm_domain *d, unsigned long hz)
{
	unsigned int i;

	for (i = 0; i < d->nrows - 1 && d->lut[i].hz < hz; i++)
		;
	return i;
}

static long osm_clk_round_rate(struct clk_hw *hw, unsigned long rate,
			       unsigned long *prate)
{
	struct osm_clock *c = container_of(hw, struct osm_clock, hw);

	return c->domain->lut[osm_index_for_rate(c->domain, rate)].hz;
}

static int osm_clk_set_rate(struct clk_hw *hw, unsigned long rate,
			    unsigned long prate)
{
	struct osm_clock *c = container_of(hw, struct osm_clock, hw);
	struct osm_domain *d = c->domain;
	unsigned int i, vote = osm_index_for_rate(d, rate), index = vote;
	int ret;

	mutex_lock(&d->lock);
	if (!d->cores) {
		for (i = 0; i < ARRAY_SIZE(d->l3_votes); i++)
			if (i != c->slot)
				index = max(index, d->l3_votes[i]);
	}
	ret = osm_write_index(d, c->slot, index);
	if (!ret && !d->cores)
		WRITE_ONCE(d->l3_votes[c->slot], vote);
	mutex_unlock(&d->lock);
	return ret;
}

static const struct clk_ops osm_clk_ops = {
	.round_rate = osm_clk_round_rate,
	.set_rate = osm_clk_set_rate,
	.recalc_rate = osm_clk_recalc_rate,
};

static int osm_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	struct osm_cpu *cpu = policy->driver_data;
	struct osm_clock *c = cpu->clk;
	int ret;

	mutex_lock(&c->domain->lock);
	ret = osm_write_index(c->domain, c->slot,
			      policy->freq_table[index].driver_data);
	mutex_unlock(&c->domain->lock);
	if (!ret)
		arch_set_freq_scale(policy->related_cpus,
				    policy->freq_table[index].frequency,
				    policy->cpuinfo.max_freq);
	return ret;
}

static unsigned int osm_cpufreq_get(unsigned int cpu)
{
	struct osm *osm = cpufreq_get_driver_data();
	struct osm_clock *c = osm->cpus[cpu].clk;

	return c->domain->lut[osm_desired(c->domain, c->slot)].hz / 1000;
}

static int osm_policy_init(struct cpufreq_policy *policy)
{
	struct osm *osm = cpufreq_get_driver_data();
	struct osm_cpu *cpu = &osm->cpus[policy->cpu];
	struct osm_domain *d = cpu->clk->domain;

	policy->driver_data = cpu;
	policy->freq_table = d->table;
	policy->dvfs_possible_from_any_cpu = true;
	if (d->slots == 1)
		cpumask_copy(policy->cpus, &d->cpus);
	dev_pm_opp_of_register_em(policy->cpus);
	return 0;
}

static void osm_policy_ready(struct cpufreq_policy *policy)
{
	struct osm_cpu *cpu = policy->driver_data;

	cpu->cooling = of_cpufreq_cooling_register(policy);
}

static int osm_policy_exit(struct cpufreq_policy *policy)
{
	struct osm_cpu *cpu = policy->driver_data;

	if (!IS_ERR_OR_NULL(cpu->cooling))
		cpufreq_cooling_unregister(cpu->cooling);
	cpu->cooling = NULL;
	return 0;
}

static struct freq_attr *osm_attrs[] = {
	&cpufreq_freq_attr_scaling_available_freqs,
	&cpufreq_freq_attr_scaling_boost_freqs,
	NULL,
};

static struct cpufreq_driver osm_cpufreq = {
	.flags = CPUFREQ_STICKY | CPUFREQ_NEED_INITIAL_FREQ_CHECK |
		 CPUFREQ_HAVE_GOVERNOR_PER_POLICY,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = osm_target_index,
	.get = osm_cpufreq_get,
	.init = osm_policy_init,
	.ready = osm_policy_ready,
	.exit = osm_policy_exit,
	.name = "osm-cpufreq",
	.attr = osm_attrs,
	.boost_enabled = true,
};

static u64 osm_cycle_counter(int n)
{
	struct osm *osm = osm_cpufreq.driver_data;
	struct osm_cpu *cpu = &osm->cpus[n];
	struct osm_clock *c = cpu->clk;
	unsigned long flags;
	u64 total;
	u32 val;

	spin_lock_irqsave(&cpu->lock, flags);
	val = readl_relaxed_no_log(c->domain->base + OSM_CYCLE_COUNTER +
				   4 * c->slot);
	cpu->cycles += (u32)(val - cpu->prev);
	cpu->prev = val;
	total = cpu->cycles;
	spin_unlock_irqrestore(&cpu->lock, flags);
	return total;
}

static void osm_read_lut(struct osm_domain *d, unsigned long xo)
{
	unsigned int i, count = 0;
	struct osm_row *r;

	for (i = 0; i < OSM_LUT_ROWS; i++) {
		u32 val = readl_relaxed(d->base + OSM_FREQ_LUT +
					i * OSM_LUT_STRIDE);

		r = &d->lut[i];
		r->lval = FIELD_GET(GENMASK(7, 0), val);
		r->hz = (val & GENMASK(31, 30)) ? xo * r->lval : 300000000;
		r->cores = FIELD_GET(GENMASK(18, 16), val);
		if (i && r->hz == r[-1].hz && r->cores == r[-1].cores)
			break;
		val = readl_relaxed(d->base + OSM_VOLT_LUT +
				    i * OSM_LUT_STRIDE);
		r->uv = (val & GENMASK(11, 0)) * 1000;
	}
	d->nrows = i;
	if (!d->cores)
		return;

	/* Cooling states index a dense table. Preserve the hardware row separately. */
	for (i = 0; i < d->nrows; i++) {
		r = &d->lut[i];
		if (r->cores != d->cores && i != d->nrows - 1)
			continue;
		if (count && d->table[count - 1].frequency == r->hz / 1000)
			continue;
		d->table[count].frequency = r->hz / 1000;
		d->table[count].driver_data = i;
		if (r->cores != d->cores)
			d->table[count].flags = CPUFREQ_BOOST_FREQ;
		count++;
	}
	d->table[count].frequency = CPUFREQ_TABLE_END;
}

static void osm_disable_mx(void *data)
{
	regulator_disable(data);
}

static int osm_init_domain(struct platform_device *pdev, struct osm_domain *d,
			   enum osm_domain_id id, unsigned long xo, u32 turbo_hz)
{
	static const char * const names[] = {
		"osm_l3_base", "osm_pwrcl_base", "osm_perfcl_base",
	};
	static const unsigned int cores[] = { 0, 6, 2 };
	struct resource *res;
	int ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, names[id]);
	if (!res)
		return -EINVAL;
	/* LMH also maps the CPU domain registers. */
	d->base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!d->base)
		return -ENOMEM;
	if (!(readl_relaxed(d->base) & BIT(0)))
		return -ENODEV;
	d->cores = cores[id];
	d->slots = d->cores && (readl_relaxed(d->base + OSM_CORE_DCVS) & BIT(0))
		   ? d->cores : 1;
	mutex_init(&d->lock);
	osm_read_lut(d, xo);

	if (!turbo_hz || id == OSM_PERFCL)
		return 0;

	d->turbo_hz = turbo_hz;
	d->mx = devm_regulator_get(&pdev->dev, id == OSM_L3 ?
				   "vdd_l3_mx_ao" : "vdd_pwrcl_mx_ao");
	if (IS_ERR(d->mx))
		return PTR_ERR(d->mx);

	/* Cover the firmware's in-flight requests before publishing the domain. */
	ret = osm_vote_mx(d, RPMH_REGULATOR_LEVEL_TURBO);
	if (ret)
		return ret;
	ret = regulator_enable(d->mx);
	if (ret)
		return ret;
	return devm_add_action_or_reset(&pdev->dev, osm_disable_mx, d->mx);
}

static int osm_register_clocks(struct device *dev, struct osm *osm,
			       struct clk *xo)
{
	struct clk_hw_onecell_data *data;
	unsigned int i;
	int ret;

	osm->xo_name = __clk_get_name(xo);
	data = devm_kzalloc(dev, struct_size(data, hws, ARRAY_SIZE(osm_clocks)),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->num = ARRAY_SIZE(osm_clocks);
	for (i = 0; i < data->num; i++) {
		struct osm_clock *c = &osm->clocks[i];

		if (!osm_clocks[i].name) {
			data->hws[i] = ERR_PTR(-ENOENT);
			continue;
		}
		c->init.name = osm_clocks[i].name;
		c->init.parent_names = &osm->xo_name;
		c->init.num_parents = 1;
		c->init.flags = CLK_GET_RATE_NOCACHE;
		c->init.ops = &osm_clk_ops;
		c->hw.init = &c->init;
		c->domain = &osm->domains[osm_clocks[i].domain];
		c->slot = osm_clocks[i].slot;
		ret = devm_clk_hw_register(dev, &c->hw);
		if (ret)
			return ret;
		data->hws[i] = &c->hw;
	}
	return devm_of_clk_add_hw_provider(dev, of_clk_hw_onecell_get, data);
}

static void osm_remove_opps(void *data)
{
	struct device *dev = data;

	dev_pm_opp_remove_all_dynamic(dev);
	put_device(dev);
}

static int osm_add_opps(struct device *dev, struct device *target,
			struct osm_domain *d)
{
	struct cpufreq_frequency_table *entry;
	unsigned int i;
	int ret;

	get_device(target);
	ret = devm_add_action_or_reset(dev, osm_remove_opps, target);
	if (ret)
		return ret;

	/* CPU cooling and the Energy Model index the same states as CPUFreq. */
	if (d->cores) {
		cpufreq_for_each_valid_entry(entry, d->table) {
			struct osm_row *row = &d->lut[entry->driver_data];

			ret = dev_pm_opp_add(target, row->hz, row->uv);
			if (ret)
				return ret;
		}
		return 0;
	}

	for (i = 0; i < d->nrows; i++) {
		if (i && d->lut[i].hz == d->lut[i - 1].hz)
			continue;
		ret = dev_pm_opp_add(target, d->lut[i].hz, d->lut[i].uv);
		if (ret)
			return ret;
	}
	return 0;
}

static int osm_init_consumers(struct device *dev, struct osm *osm)
{
	static const u8 clk_ids[] = {
		CPU0_PWRCL_CLK, CPU1_PWRCL_CLK, CPU2_PWRCL_CLK, CPU3_PWRCL_CLK,
		CPU4_PWRCL_CLK, CPU5_PWRCL_CLK, CPU6_PERFCL_CLK, CPU7_PERFCL_CLK,
	};
	struct device_node *np;
	struct platform_device *pdev;
	struct device *cpu_dev;
	struct osm_cpu *cpu;
	int i, ret;

	for_each_possible_cpu(i) {
		u64 hwid;

		cpu_dev = get_cpu_device(i);
		if (!cpu_dev)
			return -EPROBE_DEFER;
		hwid = cpu_logical_map(i) >> 8;
		if (hwid >= ARRAY_SIZE(clk_ids))
			return -EINVAL;
		cpu = &osm->cpus[i];
		cpu->clk = &osm->clocks[clk_ids[hwid]];
		if (cpu->clk->domain->slots == 1)
			cpu->clk = &osm->clocks[clk_ids[hwid < 6 ? 0 : 6]];
		spin_lock_init(&cpu->lock);
		cpumask_set_cpu(i, &cpu->clk->domain->cpus);
		ret = osm_add_opps(dev, cpu_dev, cpu->clk->domain);
		if (ret)
			return ret;
	}

	for (i = 0; (np = of_parse_phandle(dev->of_node, "l3-devs", i)); i++) {
		if (!of_device_is_available(np)) {
			of_node_put(np);
			continue;
		}
		pdev = of_find_device_by_node(np);
		of_node_put(np);
		if (!pdev)
			return -EPROBE_DEFER;
		ret = osm_add_opps(dev, &pdev->dev, &osm->domains[OSM_L3]);
		put_device(&pdev->dev);
		if (ret)
			return ret;
	}
	return 0;
}

static int osm_probe(struct platform_device *pdev)
{
	struct cpu_cycle_counter_cb cb = { .get_cpu_cycle_counter = osm_cycle_counter };
	struct device *dev = &pdev->dev;
	u32 turbo_hz[OSM_NUM_DOMAINS] = {};
	struct osm *osm;
	struct clk *xo;
	unsigned long rate;
	int i, ret;

	osm = devm_kzalloc(dev, sizeof(*osm), GFP_KERNEL);
	if (!osm)
		return -ENOMEM;

	xo = devm_clk_get(dev, "xo_ao");
	if (IS_ERR(xo))
		return PTR_ERR(xo);
	rate = clk_get_rate(xo);
	if (!rate)
		return -EINVAL;
	if (of_find_property(dev->of_node, "qcom,mx-turbo-freq", NULL)) {
		ret = of_property_read_u32_array(dev->of_node, "qcom,mx-turbo-freq",
						 turbo_hz, ARRAY_SIZE(turbo_hz));
		if (ret)
			return ret;
	}
	for (i = 0; i < OSM_NUM_DOMAINS; i++) {
		ret = osm_init_domain(pdev, &osm->domains[i], i, rate, turbo_hz[i]);
		if (ret)
			return ret;
	}

	ret = osm_register_clocks(dev, osm, xo);
	if (ret)
		return ret;
	ret = osm_init_consumers(dev, osm);
	if (ret)
		return ret;
	ret = devm_of_platform_populate(dev);
	if (ret)
		return ret;

	osm_cpufreq.driver_data = osm;
	ret = cpufreq_register_driver(&osm_cpufreq);
	if (ret)
		return ret;
	register_cpu_cycle_counter_cb(&cb);
	return 0;
}

static const struct of_device_id osm_match[] = {
	{ .compatible = "qcom,clk-cpu-osm-sdm670" },
	{}
};

static struct platform_driver osm_driver = {
	.probe = osm_probe,
	.driver = {
		.name = "clk-cpu-osm-sdm670",
		.of_match_table = osm_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(osm_driver);
