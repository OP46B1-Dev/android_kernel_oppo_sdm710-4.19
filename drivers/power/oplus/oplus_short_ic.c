// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 Guangdong OPLUS Mobile Comm Corp., Ltd.
 *
 * OPPO 18097 battery short-circuit protection IC.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/module.h>

#include "oplus_vooc.h"

#define SHORT_IC_CHIP_ID	0x00
#define SHORT_IC_THRESHOLD	0x02
#define SHORT_IC_MODE		0x03
#define SHORT_IC_OTP		0x08
#define SHORT_IC_NORMAL		BIT(7)
#define SHORT_IC_FAULT		GENMASK(7, 4)
#define SHORT_IC_DROP_18097	0x44

/* Use the 18097 voltage-drop threshold and normal work mode. OTP is read-only. */
static int oplus_short_init(struct i2c_client *client)
{
	int i, ret;

	for (i = 0; i < 6; i++) {
		ret = i2c_smbus_read_byte_data(client, SHORT_IC_CHIP_ID);
		if (ret >= 0)
			break;
		usleep_range(5000, 5100);
	}
	if (ret < 0)
		return ret;
	if ((ret & 0xf0) < 0xd0)
		return -ENODEV;

	ret = i2c_smbus_read_byte_data(client, SHORT_IC_THRESHOLD);
	if (ret < 0)
		return ret;
	if (ret != SHORT_IC_DROP_18097) {
		ret = i2c_smbus_write_byte_data(client, SHORT_IC_THRESHOLD,
						SHORT_IC_DROP_18097);
		if (ret < 0)
			return ret;
		for (i = 0; i < 3; i++) {
			usleep_range(5000, 5100);
			ret = i2c_smbus_read_byte_data(client, SHORT_IC_THRESHOLD);
			if (ret == SHORT_IC_DROP_18097)
				break;
		}
		if (ret != SHORT_IC_DROP_18097)
			return -EIO;
	}

	ret = i2c_smbus_read_byte_data(client, SHORT_IC_MODE);
	if (ret < 0)
		return ret;
	for (i = 0; !(ret & SHORT_IC_NORMAL) && i < 5; i++) {
		/* Vendor work-mode unlock and select sequence. */
		if (i2c_smbus_write_byte_data(client, 0x05, 0x00) ||
		    i2c_smbus_write_byte_data(client, 0x06, 0xa5) ||
		    i2c_smbus_write_byte_data(client, 0x05, 0x80))
			return -EIO;
		usleep_range(5000, 5100);
		ret = i2c_smbus_read_byte_data(client, SHORT_IC_MODE);
		if (ret < 0)
			return ret;
	}
	return ret & SHORT_IC_NORMAL ? 0 : -EIO;
}

/* The OTP read error and status nibble share the vendor error counter. */
void oplus_short_read(struct i2c_client *client, struct oplus_short_ic *ic)
{
	int ret;

	if (!ic->ready) {
		ret = oplus_short_init(client);
		if (ret) {
			dev_err_ratelimited(&client->dev, "short IC setup failed: %d\n",
					    ret);
			ic->fault = true;
			return;
		}
		ic->ready = true;
	}

	ret = i2c_smbus_read_byte_data(client, SHORT_IC_OTP);
	if (ret >= 0 && !(ret & SHORT_IC_FAULT)) {
		ic->errors = 0;
		ic->fault = false;
		return;
	}

	if (ic->errors < 3) {
		ic->errors++;
		if (ret >= 0 || ic->errors < 3)
			return;
	}
	if (!ic->fault)
		dev_warn(&client->dev, "short IC OTP error: %d\n", ret);
	ic->fault = true;
}

static ssize_t short_c_otp_status_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));

	return scnprintf(buf, PAGE_SIZE, "%d\n", !READ_ONCE(ic->fault));
}
static DEVICE_ATTR_RO(short_c_otp_status);

static ssize_t short_c_hw_feature_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(ic->hw_enabled));
}

static ssize_t short_c_hw_feature_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	WRITE_ONCE(ic->hw_enabled, enable);
	return count;
}
static DEVICE_ATTR_RW(short_c_hw_feature);

static ssize_t short_c_batt_limit_chg_show(struct device *dev,
					   struct device_attribute *attr, char *buf)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(ic->limit_chg));
}

static ssize_t short_c_batt_limit_chg_store(struct device *dev,
					    struct device_attribute *attr,
					    const char *buf, size_t count)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	WRITE_ONCE(ic->limit_chg, enable);
	return count;
}
static DEVICE_ATTR_RW(short_c_batt_limit_chg);

static ssize_t short_c_batt_limit_rechg_show(struct device *dev,
					     struct device_attribute *attr, char *buf)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(ic->limit_rechg));
}

static ssize_t short_c_batt_limit_rechg_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t count)
{
	struct oplus_short_ic *ic = oplus_short_get(to_i2c_client(dev));
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;
	WRITE_ONCE(ic->limit_rechg, enable);
	return count;
}
static DEVICE_ATTR_RW(short_c_batt_limit_rechg);

static struct attribute *oplus_short_attrs[] = {
	&dev_attr_short_c_otp_status.attr,
	&dev_attr_short_c_hw_feature.attr,
	&dev_attr_short_c_batt_limit_chg.attr,
	&dev_attr_short_c_batt_limit_rechg.attr,
	NULL,
};
ATTRIBUTE_GROUPS(oplus_short);

static bool short_hw_enabled;
static bool short_sw_enabled = true;
static bool short_switch;
static u8 short_error;

static int __init oplus_short_status_setup(char *value)
{
	u8 code;

	if (kstrtou8(value, 10, &code) || code > 5)
		return 0;
	short_error = code;
	return 1;
}
__setup("short_c_battery_status=", oplus_short_status_setup);

static int __init oplus_short_switch_setup(char *value)
{
	return !kstrtobool(value, &short_switch);
}
__setup("short_c_switch_status=", oplus_short_switch_setup);

static int __init oplus_short_sw_setup(char *value)
{
	return !kstrtobool(value, &short_sw_enabled);
}
__setup("short_c_feature_sw_status=", oplus_short_sw_setup);

static int __init oplus_short_hw_setup(char *value)
{
	return !kstrtobool(value, &short_hw_enabled);
}
__setup("short_c_feature_hw_status=", oplus_short_hw_setup);

int oplus_short_register(struct i2c_client *client)
{
	struct oplus_short_ic *ic = oplus_short_get(client);

	ic->hw_enabled = short_hw_enabled;
	ic->sw_fault = short_sw_enabled && short_switch && short_error;
	return devm_device_add_groups(&client->dev, oplus_short_groups);
}
