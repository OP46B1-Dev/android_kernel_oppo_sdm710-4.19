// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <soc/oplus/system/boot_mode.h>

static int ftm_mode __ro_after_init = MSM_BOOT_MODE__NORMAL;
static bool power_off_charging __ro_after_init;
static bool charger_reboot __ro_after_init;

struct ftm_mode_entry {
	const char *name;
	int mode;
};

static int __init ftm_mode_setup(char *str)
{
	static const struct ftm_mode_entry modes[] __initconst = {
		{ "factory2", MSM_BOOT_MODE__FACTORY },
		{ "ftmwifi", MSM_BOOT_MODE__WLAN },
		{ "ftmmos", MSM_BOOT_MODE__MOS },
		{ "ftmrf", MSM_BOOT_MODE__RF },
		{ "ftmrecovery", MSM_BOOT_MODE__RECOVERY },
		{ "ftmsilence", MSM_BOOT_MODE__SILENCE },
		{ "ftmsau", MSM_BOOT_MODE__SAU },
		{ "ftmaging", MSM_BOOT_MODE__AGING },
		{ "ftmsafe", MSM_BOOT_MODE__SAFE },
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		if (!strcmp(str, modes[i].name)) {
			ftm_mode = modes[i].mode;
			break;
		}
	}

	return 1;
}
__setup("oplus_ftm_mode=", ftm_mode_setup);
__setup_param("oppo_ftm_mode=", oppo_ftm_mode, ftm_mode_setup, 0);

static int __init charger_mode_setup(char *str)
{
	power_off_charging = !strcmp(str, "charger");
	return 1;
}
__setup("androidboot.mode=", charger_mode_setup);

static int __init charger_reboot_setup(char *str)
{
	charger_reboot = !strcmp(str, "1");
	return 1;
}
__setup("oplus_charger_present=", charger_reboot_setup);
__setup_param("oppo_charger_present=", oppo_charger, charger_reboot_setup, 0);

int get_boot_mode(void)
{
	return ftm_mode;
}
EXPORT_SYMBOL(get_boot_mode);

bool qpnp_is_power_off_charging(void)
{
	return power_off_charging;
}
EXPORT_SYMBOL(qpnp_is_power_off_charging);

bool qpnp_is_charger_reboot(void)
{
	return charger_reboot;
}
EXPORT_SYMBOL(qpnp_is_charger_reboot);

static ssize_t ftmmode_show(struct kobject *kobj, struct kobj_attribute *attr,
			    char *buf)
{
	return sprintf(buf, "%d\n", ftm_mode);
}
static struct kobj_attribute ftmmode_attr = __ATTR_RO(ftmmode);

static int __init boot_mode_init(void)
{
	struct kobject *kobj;
	int ret;

	kobj = kobject_create_and_add("systeminfo", NULL);
	if (!kobj)
		return -ENOMEM;

	ret = sysfs_create_file(kobj, &ftmmode_attr.attr);
	if (ret)
		kobject_put(kobj);

	return ret;
}
arch_initcall(boot_mode_init);

MODULE_LICENSE("GPL");
