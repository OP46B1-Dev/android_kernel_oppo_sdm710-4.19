// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2008-2012 OPLUS Mobile Comm Corp., Ltd.
 *
 * External single-cell gauge on OPPO Reno. The boot firmware configures
 * the battery profile. Only send the read-only DEVICE_TYPE subcommand.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/workqueue.h>

#include "oplus_vooc.h"

#define BQ_CONTROL			0x00
#define BQ_DEVICE_TYPE			0x0001
#define DEVICE_TYPE_BQ27541		0x0541
#define DEVICE_TYPE_BQ27411		0x0421
#define DEVICE_TYPE_BQ28Z610		0xffa5
#define DEVICE_TYPE_ZY0602		0x0602

struct oplus_gauge_regs {
	const char *name;
	u8 temp;
	u8 volt;
	u8 remaining;
	u8 full;
	u8 average_current;
	u8 soc;
	u8 cycles;
};

/* Register addresses follow the 18097 gauge command table. */
static const struct oplus_gauge_regs bq27541 = {
	"BQ27541", 0x06, 0x08, 0x10, 0x12, 0x14, 0x2c, 0x2a
};

static const struct oplus_gauge_regs zy0602 = {
	"ZY0602", 0x06, 0x08, 0x10, 0x12, 0x14, 0x2c, 0x2a
};

static const struct oplus_gauge_regs bq28z610 = {
	"BQ28Z610", 0x06, 0x08, 0x10, 0x12, 0x0c, 0x2c, 0x2a
};

static const struct oplus_gauge_regs bq27411 = {
	"BQ27411", 0x02, 0x04, 0x0c, 0x2c, 0x10, 0x1c, 0
};

struct oplus_gauge {
	struct i2c_client *client;
	const struct oplus_gauge_regs *regs;
	struct power_supply *psy;
	struct power_supply_desc desc;
	struct delayed_work poll;
	int design_uah;
	int last_soc;
	int last_temp;
};

static int oplus_gauge_identify(struct oplus_gauge *gauge)
{
	struct i2c_client *client = gauge->client;
	int id, ret;

	ret = i2c_smbus_write_word_data(client, BQ_CONTROL, BQ_DEVICE_TYPE);
	if (ret < 0)
		return ret;

	usleep_range(1000, 2000);
	id = i2c_smbus_read_word_data(client, BQ_CONTROL);
	if (id < 0)
		return id;

	switch (id) {
	case DEVICE_TYPE_BQ27541:
		gauge->regs = &bq27541;
		break;
	case DEVICE_TYPE_BQ27411:
		gauge->regs = &bq27411;
		break;
	case DEVICE_TYPE_ZY0602:
		gauge->regs = &zy0602;
		break;
	case DEVICE_TYPE_BQ28Z610:
		gauge->regs = &bq28z610;
		break;
	default:
		dev_err(&client->dev, "unknown gauge ID %#x\n", id);
		return -ENODEV;
	}

	dev_info(&client->dev, "%s gauge, ID %#x\n", gauge->regs->name, id);
	return 0;
}

static enum power_supply_property oplus_gauge_props[] = {
	POWER_SUPPLY_PROP_MODEL_NAME,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
};

static int oplus_gauge_get_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    union power_supply_propval *val)
{
	struct oplus_gauge *gauge = power_supply_get_drvdata(psy);
	const struct oplus_gauge_regs *regs = gauge->regs;
	int raw;
	u8 reg;

	switch (prop) {
	case POWER_SUPPLY_PROP_MODEL_NAME:
		val->strval = regs->name;
		return 0;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = gauge->design_uah;
		return 0;
	case POWER_SUPPLY_PROP_CAPACITY:
		reg = regs->soc;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		reg = regs->temp;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		reg = regs->volt;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		reg = regs->average_current;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		reg = regs->remaining;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		reg = regs->full;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		reg = regs->cycles;
		if (!reg)
			return -ENODATA;
		break;
	default:
		return -EINVAL;
	}

	if (!oplus_vooc_bus_get())
		return -EBUSY;
	raw = i2c_smbus_read_word_data(gauge->client, reg);
	oplus_vooc_bus_put();
	if (raw < 0)
		return raw;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		if (raw > 100)
			return -ENODATA;
		val->intval = raw;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = raw;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		/* Gauge units are tenths of a kelvin. */
		val->intval = raw - 2731;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* SMB2 expects discharge-positive current from its BMS. */
		val->intval = -(s16)raw * 1000;
		break;
	default:
		val->intval = raw * 1000;
		break;
	}

	return 0;
}

static void oplus_gauge_poll(struct work_struct *work)
{
	struct oplus_gauge *gauge = container_of(to_delayed_work(work),
						struct oplus_gauge, poll);
	union power_supply_propval soc, temp;

	if (!power_supply_get_property(gauge->psy, POWER_SUPPLY_PROP_CAPACITY,
				       &soc) &&
	    !power_supply_get_property(gauge->psy, POWER_SUPPLY_PROP_TEMP,
				       &temp) &&
	    (soc.intval != gauge->last_soc ||
	     abs(temp.intval - gauge->last_temp) >= 10)) {
		gauge->last_soc = soc.intval;
		gauge->last_temp = temp.intval;
		power_supply_changed(gauge->psy);
	}

	queue_delayed_work(system_freezable_wq, &gauge->poll, 10 * HZ);
}

static int oplus_gauge_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct power_supply_config cfg = { .of_node = dev->of_node };
	struct oplus_gauge *gauge;
	struct device_node *battery;
	u32 design;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_WORD_DATA))
		return -EOPNOTSUPP;

	battery = of_parse_phandle(dev->of_node, "monitored-battery", 0);
	if (!battery)
		return -EINVAL;
	ret = of_property_read_u32(battery, "charge-full-design-microamp-hours",
				   &design);
	of_node_put(battery);
	if (ret || !design || design > INT_MAX)
		return -EINVAL;

	gauge = devm_kzalloc(dev, sizeof(*gauge), GFP_KERNEL);
	if (!gauge)
		return -ENOMEM;

	gauge->client = client;
	gauge->design_uah = design;
	if (!oplus_vooc_bus_get())
		return -EPROBE_DEFER;
	ret = oplus_gauge_identify(gauge);
	oplus_vooc_bus_put();
	if (ret)
		return ret;

	gauge->desc.name = "bms";
	gauge->desc.type = POWER_SUPPLY_TYPE_BMS;
	gauge->desc.properties = oplus_gauge_props;
	gauge->desc.num_properties = ARRAY_SIZE(oplus_gauge_props);
	if (!gauge->regs->cycles)
		gauge->desc.num_properties--;
	gauge->desc.get_property = oplus_gauge_get_property;
	cfg.drv_data = gauge;
	gauge->psy = devm_power_supply_register(dev, &gauge->desc, &cfg);
	if (IS_ERR(gauge->psy))
		return PTR_ERR(gauge->psy);

	i2c_set_clientdata(client, gauge);
	INIT_DELAYED_WORK(&gauge->poll, oplus_gauge_poll);
	queue_delayed_work(system_freezable_wq, &gauge->poll, 10 * HZ);
	return 0;
}

static int oplus_gauge_remove(struct i2c_client *client)
{
	struct oplus_gauge *gauge = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&gauge->poll);
	return 0;
}

static const struct of_device_id oplus_gauge_match[] = {
	{ .compatible = "oplus,bq27541-battery" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_gauge_match);

static struct i2c_driver oplus_gauge_driver = {
	.driver = {
		.name = "oplus-bq27541",
		.of_match_table = oplus_gauge_match,
	},
	.probe = oplus_gauge_probe,
	.remove = oplus_gauge_remove,
};
module_i2c_driver(oplus_gauge_driver);

MODULE_DESCRIPTION("OPPO Reno external fuel gauge");
MODULE_LICENSE("GPL");
