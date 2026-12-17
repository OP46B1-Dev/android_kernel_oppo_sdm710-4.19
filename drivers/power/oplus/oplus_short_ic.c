// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 Guangdong OPLUS Mobile Comm Corp., Ltd.
 *
 * OPPO 18097 battery protection. Keep PM660 in charge of the power path.
 * The protection IC is monitored without reprogramming its OTP settings.
 */
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pmic-voter.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#include "oplus_vooc.h"

#define SHORT_IC_CHIP_ID	0x00
#define SHORT_IC_MODE		0x03
#define SHORT_IC_OTP		0x08
#define SHORT_IC_NORMAL		BIT(7)
#define SHORT_IC_FAULT		GENMASK(7, 4)
#define RENO_VOTER		"OPLUS_BATTERY"

/* con_volt_18097[] in the vendor thermistor calibration, in microvolts. */
#define USB_HOT_UV		608000
#define USB_COOL_UV		710000
#define USB_OPEN_UV		1779000

#define NORMAL_FV_UV		4387000
#define FFC_FV_UV		4500000

struct oplus_protection {
	struct i2c_client *client;
	struct power_supply *gauge;
	struct iio_channel *usb_temp;
	struct votable *fcc;
	struct votable *fv;
	struct votable *disable;
	struct delayed_work poll;
	struct mutex lock;
	bool ffc;
	bool usb_hot;
	bool stopped;
};

struct oplus_charge_limit {
	int upper_decic;
	int current_ua;
	int voltage_uv;
};

/*
 * Single-cell 3765 mAh profile. Use the lower of the two vendor currents
 * in each cold band and respect the 2 A limit on the PM660 input.
 */
static const struct oplus_charge_limit reno_limits[] = {
	{   0,  330000, 3980000 },
	{  50, 1073000, 4387000 },
	{ 120, 1788000, 4387000 },
	{ 450, 2000000, 4387000 },
	{ 530, 1016000, 4130000 },
};

static int oplus_check_protection(struct oplus_protection *chip)
{
	int ret, uv;

	ret = i2c_smbus_read_byte_data(chip->client, SHORT_IC_MODE);
	if (ret < 0)
		return ret;
	if (!(ret & SHORT_IC_NORMAL))
		return -EIO;

	ret = i2c_smbus_read_byte_data(chip->client, SHORT_IC_OTP);
	if (ret < 0)
		return ret;
	if (ret & SHORT_IC_FAULT)
		return -EIO;

	ret = iio_read_channel_processed(chip->usb_temp, &uv);
	if (ret < 0)
		return ret;
	if (uv > USB_OPEN_UV)
		return -ERANGE;
	if (uv <= USB_HOT_UV)
		chip->usb_hot = true;
	else if (uv >= USB_COOL_UV)
		chip->usb_hot = false;

	return chip->usb_hot ? -ERANGE : 0;
}

static int oplus_apply_limits(struct oplus_protection *chip)
{
	const struct oplus_charge_limit *limit;
	union power_supply_propval temp, voltage;
	int ret, i;

	if (!oplus_vooc_bus_get())
		return -EBUSY;
	ret = oplus_check_protection(chip);
	oplus_vooc_bus_put();
	if (ret)
		return ret;

	ret = power_supply_get_property(chip->gauge, POWER_SUPPLY_PROP_TEMP,
					&temp);
	if (ret)
		return ret;

	if (temp.intval < -20)
		return -ERANGE;
	for (i = 0; i < ARRAY_SIZE(reno_limits); i++)
		if (temp.intval < reno_limits[i].upper_decic)
			break;
	if (i == ARRAY_SIZE(reno_limits))
		return -ERANGE;
	limit = &reno_limits[i];

	ret = power_supply_get_property(chip->gauge,
					POWER_SUPPLY_PROP_VOLTAGE_NOW, &voltage);
	if (ret)
		return ret;
	if (voltage.intval <= 0 || voltage.intval >= 4500000)
		return -ERANGE;

	ret = vote(chip->fcc, RENO_VOTER, true, limit->current_ua);
	if (ret)
		return ret;
	if (chip->ffc && temp.intval >= 120 && temp.intval < 400)
		return vote(chip->fv, RENO_VOTER, true, FFC_FV_UV);
	return vote(chip->fv, RENO_VOTER, true, limit->voltage_uv);
}

/*
 * Only change the ordinary 18097 profile. Independent thermal and charger
 * votes remain active. Clamp the protection vote before restoring SMB2.
 */
int oplus_set_ffc(struct i2c_client *client, struct power_supply *batt,
		  bool enable)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);
	union power_supply_propval fv, temp;
	int ret = 0;

	if (!chip)
		return -ENODEV;

	mutex_lock(&chip->lock);
	if (enable == chip->ffc)
		goto out;

	if (!enable) {
		chip->ffc = false;
		if (get_client_vote(chip->fv, RENO_VOTER) > NORMAL_FV_UV) {
			ret = vote(chip->fv, RENO_VOTER, true, NORMAL_FV_UV);
			if (ret)
				ret = rerun_election(chip->fv);
		}
		/* Leave an intervening lower profile in place. */
		if (power_supply_get_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX,
					      &fv) || fv.intval == FFC_FV_UV) {
			fv.intval = NORMAL_FV_UV;
			if (power_supply_set_property(batt,
					POWER_SUPPLY_PROP_VOLTAGE_MAX, &fv))
				ret = -EIO;
		}
		if (ret)
			vote(chip->disable, RENO_VOTER, true, 0);
		goto out;
	}

	if (chip->stopped || is_client_vote_enabled(chip->disable, RENO_VOTER) ||
	    power_supply_get_property(chip->gauge, POWER_SUPPLY_PROP_TEMP,
				      &temp) ||
	    temp.intval < 120 || temp.intval >= 400 ||
	    power_supply_get_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX, &fv) ||
	    fv.intval != NORMAL_FV_UV ||
	    get_client_vote(chip->fv, RENO_VOTER) != NORMAL_FV_UV ||
	    get_effective_result(chip->fv) != NORMAL_FV_UV) {
		ret = -ERANGE;
		goto out;
	}

	fv.intval = FFC_FV_UV;
	ret = power_supply_set_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX, &fv);
	if (ret)
		goto out;
	chip->ffc = true;
	ret = oplus_apply_limits(chip);
	if (ret || get_effective_result(chip->fv) != FFC_FV_UV) {
		ret = -EIO;
		/* The caller restores the profile before releasing CHG_DISABLE. */
		goto out;
	}
out:
	mutex_unlock(&chip->lock);
	return ret;
}

static void oplus_protection_poll(struct work_struct *work)
{
	struct oplus_protection *chip = container_of(to_delayed_work(work),
						    struct oplus_protection,
						    poll);
	struct device *dev = &chip->client->dev;
	int ret, rc;

	mutex_lock(&chip->lock);
	ret = oplus_apply_limits(chip);
	if (ret == -EBUSY)
		goto requeue;
	rc = vote(chip->disable, RENO_VOTER, ret != 0, 0);
	if (rc)
		dev_err_ratelimited(dev, "charge disable vote failed: %d\n", rc);
	if (ret && !chip->stopped)
		dev_warn(dev, "battery or connector protection tripped: %d\n",
			 ret);
	chip->stopped = ret != 0;
requeue:
	mutex_unlock(&chip->lock);
	queue_delayed_work(system_freezable_wq, &chip->poll, 5 * HZ);
}

static int oplus_protection_probe(struct i2c_client *client,
				  const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct oplus_protection *chip;
	int val;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;

	if (!oplus_vooc_bus_get())
		return -EPROBE_DEFER;
	val = i2c_smbus_read_byte_data(client, SHORT_IC_CHIP_ID);
	oplus_vooc_bus_put();
	if (val < 0)
		return val;
	if ((val & 0xf0) < 0xd0)
		return -ENODEV;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->usb_temp = devm_iio_channel_get(dev, "usb-temp");
	if (IS_ERR(chip->usb_temp))
		return PTR_ERR(chip->usb_temp);
	chip->gauge = devm_power_supply_get_by_phandle(dev, "fuel-gauge");
	if (IS_ERR(chip->gauge))
		return PTR_ERR(chip->gauge);
	if (!chip->gauge)
		return -EPROBE_DEFER;

	chip->fcc = find_votable("FCC");
	chip->fv = find_votable("FV");
	chip->disable = find_votable("CHG_DISABLE");
	if (!chip->fcc || !chip->fv || !chip->disable)
		return -EPROBE_DEFER;

	mutex_init(&chip->lock);
	i2c_set_clientdata(client, chip);
	INIT_DELAYED_WORK(&chip->poll, oplus_protection_poll);
	queue_delayed_work(system_freezable_wq, &chip->poll, 0);
	return 0;
}

static int oplus_protection_remove(struct i2c_client *client)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&chip->poll);
	vote(chip->disable, RENO_VOTER, true, 0);
	vote(chip->fv, RENO_VOTER, false, 0);
	vote(chip->fcc, RENO_VOTER, false, 0);
	return 0;
}

static const struct of_device_id oplus_protection_match[] = {
	{ .compatible = "oplus,oplus_short-ic" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_protection_match);

static struct i2c_driver oplus_protection_driver = {
	.driver = {
		.name = "oplus-short-ic",
		.of_match_table = oplus_protection_match,
	},
	.probe = oplus_protection_probe,
	.remove = oplus_protection_remove,
};
module_i2c_driver(oplus_protection_driver);

MODULE_DESCRIPTION("OPPO Reno battery and connector protection");
MODULE_LICENSE("GPL");
