// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/soc/qcom/smem.h>
#include <soc/oplus/system/oplus_project.h>
#include <soc/oplus/system/oplus_project_data_ocdt.h>

#define SMEM_PROJECT	135

/* One immutable bootloader record per machine. */
static struct oplus_project_info project_info;
static bool project_ready;
static bool cdt_integrity __ro_after_init;

static int __init cdt_setup(char *str)
{
	cdt_integrity = !strcmp(str, "1");
	return 1;
}
__setup("cdt_integrity=", cdt_setup);

unsigned int get_project(void)
{
	/* Pair with publication of the complete SMEM snapshot in probe. */
	if (!smp_load_acquire(&project_ready))
		return 0;

	return le32_to_cpu(project_info.project);
}
EXPORT_SYMBOL(get_project);

unsigned int is_project(int project)
{
	return project > 0 && get_project() == project;
}
EXPORT_SYMBOL(is_project);

unsigned int get_cdt_version(void)
{
	return get_project() ? le32_to_cpu(project_info.version) : 0;
}

unsigned int is_new_cdt(void)
{
	return get_cdt_version() == OCDT_VERSION_1_0;
}

unsigned int get_PCB_Version(void)
{
	return get_project() ? le32_to_cpu(project_info.pcb) : 0;
}
EXPORT_SYMBOL(get_PCB_Version);

unsigned int get_Oppo_Boot_Mode(void)
{
	return get_project() ? le32_to_cpu(project_info.boot_mode) : 0;
}
EXPORT_SYMBOL(get_Oppo_Boot_Mode);

int get_Modem_Version(void)
{
	if (!get_project())
		return -EPROBE_DEFER;

	return le32_to_cpu(project_info.rf);
}
EXPORT_SYMBOL(get_Modem_Version);

int get_Operator_Version(void)
{
	if (!get_project())
		return -EPROBE_DEFER;

	return is_new_cdt() ? -EINVAL : project_info.operator;
}
EXPORT_SYMBOL(get_Operator_Version);

unsigned int get_dtsiNo(void)
{
	return is_new_cdt() ? le32_to_cpu(project_info.dtsi) : 0;
}
EXPORT_SYMBOL(get_dtsiNo);

unsigned int get_audio(void)
{
	return is_new_cdt() ? le32_to_cpu(project_info.audio) : 0;
}
EXPORT_SYMBOL(get_audio);

unsigned int get_eng_version(void)
{
	return get_project() ? le32_to_cpu(project_info.eng_version) : 0;
}
EXPORT_SYMBOL(get_eng_version);

bool is_confidential(void)
{
	return !get_project() || le32_to_cpu(project_info.confidential);
}
EXPORT_SYMBOL(is_confidential);

u32 get_oppo_feature(unsigned int index)
{
	if (!is_new_cdt() || !index || index > FEATURE_COUNT)
		return 0;

	return le32_to_cpu(project_info.feature[index - 1]);
}
EXPORT_SYMBOL(get_oppo_feature);

static int fuse_show(struct seq_file *s, void *unused)
{
	const struct resource *res = s->private;
	void __iomem *base;

	/* The display and GPU also map the raw QFPROM aperture. */
	base = ioremap(res->start, sizeof(u32));
	if (!base)
		return -ENOMEM;

	seq_printf(s, "%u", readl(base));
	iounmap(base);
	return 0;
}

static int project_value_show(struct seq_file *s, void *unused)
{
	const u32 *value = s->private;

	seq_printf(s, "%u", *value);
	return 0;
}

static int feature_show(struct seq_file *s, void *unused)
{
	unsigned int i;

	for (i = 0; i < FEATURE_COUNT; i++)
		seq_printf(s, "%s%u", i ? "," : "",
			   le32_to_cpu(project_info.feature[i]));
	seq_putc(s, '\n');
	return 0;
}

static int ocp_show(struct seq_file *s, void *unused)
{
	const u8 *ocp = project_info.pmic_ocp;

	seq_printf(s, "ocp: %u 0x%x %u 0x%x %c %c", ocp[0], ocp[1],
		   ocp[2], ocp[3], ocp[4], ocp[5]);
	return 0;
}

struct project_entry {
	const char *name;
	u32 value;
};

static int create_version_files(struct proc_dir_entry *dir,
				struct project_entry *entries, size_t count,
				struct platform_device *pdev)
{
	struct resource *secure, *stage;
	unsigned int i;

	secure = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					      "secure-boot");
	stage = platform_get_resource_byname(pdev, IORESOURCE_MEM,
					     "anti-rollback");
	if (!secure || !stage || resource_size(secure) != sizeof(u32) ||
	    resource_size(stage) != sizeof(u32))
		return -EINVAL;

	for (i = 0; i < count; i++) {
		if (!entries[i].name)
			continue;
		if (!proc_create_single_data(entries[i].name, 0444, dir,
					     project_value_show,
					     &entries[i].value))
			return -ENOMEM;
	}

	if (!proc_create_single_data("secureType", 0444, dir, fuse_show,
				     secure) ||
	    !proc_create_single_data("secureStage", 0444, dir, fuse_show,
				     stage) ||
	    !proc_create_single("feature", 0444, dir, feature_show) ||
	    !proc_create_single("ocp", 0444, dir, ocp_show))
		return -ENOMEM;

	return 0;
}

struct project_dirs {
	struct proc_dir_entry *oplus;
	struct proc_dir_entry *oppo;
};

static int create_version_dirs(struct platform_device *pdev)
{
	struct project_entry values[] = {
		{ "prjName", get_project() },
		{ "pcbVersion", get_PCB_Version() },
		{ "oplusBootmode", get_Oppo_Boot_Mode() },
		{ is_new_cdt() ? "RFType" : "modemType", get_Modem_Version() },
		{ is_new_cdt() ? NULL : "operatorName", project_info.operator },
		{ "engVersion", get_eng_version() },
		{ "isConfidential", is_confidential() },
		{ "cdt", cdt_integrity },
	};
	struct project_dirs *dirs;
	struct project_entry *entries;
	int ret;

	dirs = devm_kzalloc(&pdev->dev, sizeof(*dirs), GFP_KERNEL);
	if (!dirs)
		return -ENOMEM;

	entries = devm_kmemdup(&pdev->dev, values, sizeof(values), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;

	dirs->oplus = proc_mkdir("oplusVersion", NULL);
	if (!dirs->oplus)
		return -ENOMEM;

	dirs->oppo = proc_mkdir("oppoVersion", NULL);
	if (!dirs->oppo) {
		proc_remove(dirs->oplus);
		return -ENOMEM;
	}

	ret = create_version_files(dirs->oplus, entries, ARRAY_SIZE(values), pdev);
	if (!ret)
		ret = create_version_files(dirs->oppo, entries, ARRAY_SIZE(values), pdev);
	if (ret) {
		proc_remove(dirs->oppo);
		proc_remove(dirs->oplus);
		return ret;
	}

	platform_set_drvdata(pdev, dirs);
	return 0;
}

static int oplus_project_probe(struct platform_device *pdev)
{
	const struct oplus_project_info *info;
	struct device *dev = &pdev->dev;
	size_t size;
	int ret;

	BUILD_BUG_ON(sizeof(*info) != 100);
	info = qcom_smem_get(QCOM_SMEM_HOST_ANY, SMEM_PROJECT, &size);
	if (IS_ERR(info))
		return PTR_ERR(info);
	if (size < sizeof(*info) || !info->project) {
		dev_err(dev, "invalid project record (%zu bytes)\n", size);
		return -EINVAL;
	}

	if (project_ready)
		return -EBUSY;
	memcpy(&project_info, info, sizeof(project_info));
	/* Publish the immutable fields before get_project() reports ready. */
	smp_store_release(&project_ready, true);

	ret = create_version_dirs(pdev);
	if (ret)
		smp_store_release(&project_ready, false);
	return ret;
}

static int oplus_project_remove(struct platform_device *pdev)
{
	struct project_dirs *dirs = platform_get_drvdata(pdev);

	proc_remove(dirs->oppo);
	proc_remove(dirs->oplus);
	smp_store_release(&project_ready, false);
	return 0;
}

static const struct of_device_id oplus_project_match[] = {
	{ .compatible = "oplus,sdm710-project" },
	{ }
};

static struct platform_driver oplus_project_driver = {
	.probe = oplus_project_probe,
	.remove = oplus_project_remove,
	.driver = {
		.name = "oplus-project",
		.of_match_table = oplus_project_match,
		.suppress_bind_attrs = true,
	},
};

static int __init oplus_project_init(void)
{
	return platform_driver_register(&oplus_project_driver);
}
subsys_initcall(oplus_project_init);

MODULE_DESCRIPTION("OPLUS Qualcomm project information");
MODULE_LICENSE("GPL");
