// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <soc/oplus/system/oplus_project.h>

#include <soc/oplus/device_info.h>

static struct proc_dir_entry *devinfo_root;

static int __init devinfo_init(void)
{
	devinfo_root = proc_mkdir("devinfo", NULL);
	return devinfo_root ? 0 : -ENOMEM;
}
subsys_initcall(devinfo_init);

static int devinfo_read_func(struct seq_file *s, void *unused)
{
	const struct manufacture_info *info = s->private;

	if (info->version)
		seq_printf(s, "Device version:\t\t%s\n", info->version);
	if (info->manufacture)
		seq_printf(s, "Device manufacture:\t\t%s\n", info->manufacture);
	if (info->fw_path)
		seq_printf(s, "Device fw_path:\t\t%s\n", info->fw_path);
	return 0;
}

/* Entries outlive the vendor probe buffers, so retain a private copy. */
int register_devinfo(char *name, struct manufacture_info *info)
{
	struct manufacture_info *entry;
	int ret = -ENOMEM;

	if (!name || !*name || !info)
		return -EINVAL;
	if (!devinfo_root)
		return -EPROBE_DEFER;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry)
		return -ENOMEM;

	entry->version = kstrdup(info->version, GFP_KERNEL);
	entry->manufacture = kstrdup(info->manufacture, GFP_KERNEL);
	entry->fw_path = kstrdup(info->fw_path, GFP_KERNEL);
	if ((info->version && !entry->version) ||
	    (info->manufacture && !entry->manufacture) ||
	    (info->fw_path && !entry->fw_path))
		goto free_entry;

	if (proc_create_single_data(name, 0444, devinfo_root,
				    devinfo_read_func, entry))
		return 0;
	ret = -EEXIST;
free_entry:
	kfree(entry->version);
	kfree(entry->manufacture);
	kfree(entry->fw_path);
	kfree(entry);
	return ret;
}
EXPORT_SYMBOL(register_devinfo);

int register_device_proc(char *name, char *version, char *manufacture)
{
	struct manufacture_info info = {
		.version = version,
		.manufacture = manufacture,
	};

	return register_devinfo(name, &info);
}
EXPORT_SYMBOL(register_device_proc);

static int devinfo_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	const char *model, *vendor;
	struct proc_dir_entry *audio;
	struct iio_channel *channel;
	int ret, voltage;
	static struct manufacture_info sub_board = {
		.version = "Qcom",
		.manufacture = "rf-match",
	};

	if (!get_project())
		return -EPROBE_DEFER;
	if (!is_project(18097))
		return -ENODEV;

	channel = devm_iio_channel_get(dev, "sub_adc_gpio3");
	if (IS_ERR(channel))
		return PTR_ERR(channel);

	ret = iio_read_channel_processed(channel, &voltage);
	if (ret < 0)
		return ret;

	/* Project 18097 reports the voltage but has no RF bin thresholds. */
	dev_info(dev, "sub-board ID voltage %d uV\n", voltage);

	ret = of_property_read_string(dev->of_node, "oplus,panel-model", &model);
	if (ret)
		return ret;
	ret = of_property_read_string(dev->of_node, "oplus,panel-vendor",
				      &vendor);
	if (ret)
		return ret;

	if (!devinfo_root)
		return -ENOMEM;
	audio = proc_create_single_data("audio_mainboard", 0444, devinfo_root,
					devinfo_read_func, &sub_board);
	if (!audio)
		return -ENOMEM;
	ret = register_device_proc("lcd", (char *)model, (char *)vendor);
	if (ret)
		proc_remove(audio);
	return ret;
}

static const struct of_device_id devinfo_id[] = {
	{ .compatible = "oplus-devinfo" },
	{ }
};

static struct platform_driver devinfo_platform_driver = {
	.probe = devinfo_probe,
	.driver = {
		.name = "oplus-devinfo",
		.suppress_bind_attrs = true,
		.of_match_table = devinfo_id,
	},
};
builtin_platform_driver(devinfo_platform_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPLUS device information");
