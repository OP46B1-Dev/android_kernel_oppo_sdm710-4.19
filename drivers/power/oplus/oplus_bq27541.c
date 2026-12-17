// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2008-2012 OPLUS Mobile Comm Corp., Ltd.
 *
 * External single-cell gauge on OPPO Reno. The charger updates the raw
 * BMS snapshot in each AP read window.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/power_supply.h>

#include "oplus_vooc.h"

#define BQ_CONTROL			0x00
#define BQ_CONTROL_STATUS		0x0000
#define BQ_DEVICE_TYPE			0x0001
#define BQ_FW_VERSION			0x0002
#define BQ_SEAL				0x0020
#define BQ_ENABLE_IT			0x0021
#define BQ_RESET			0x0041
#define BQ27411_RESET			0x0042
#define BQ27411_SET_CFG			0x0013
#define BQ27411_EXIT_CFG		0x0043
#define BQ27411_FLAGS			0x06
#define BQ27411_CFGUPMODE		BIT(4)
#define BQ27411_CLASS			0x3e
#define BQ27411_CHECKSUM		0x60
#define BQ27411_BLOCK_CONTROL		0x61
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

enum oplus_gauge_index {
	GAUGE_NAME,
	GAUGE_STATUS,
	GAUGE_DESIGN,
	GAUGE_VOLTAGE,
	GAUGE_CURRENT,
	GAUGE_TEMP,
	GAUGE_SOC,
	GAUGE_FULL,
	GAUGE_REMAINING,
	GAUGE_CYCLES,
};

static enum power_supply_property oplus_gauge_props[] = {
	[GAUGE_NAME] = POWER_SUPPLY_PROP_MODEL_NAME,
	[GAUGE_STATUS] = POWER_SUPPLY_PROP_STATUS,
	[GAUGE_DESIGN] = POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	[GAUGE_VOLTAGE] = POWER_SUPPLY_PROP_VOLTAGE_NOW,
	[GAUGE_CURRENT] = POWER_SUPPLY_PROP_CURRENT_NOW,
	[GAUGE_TEMP] = POWER_SUPPLY_PROP_TEMP,
	[GAUGE_SOC] = POWER_SUPPLY_PROP_CAPACITY,
	[GAUGE_FULL] = POWER_SUPPLY_PROP_CHARGE_FULL,
	[GAUGE_REMAINING] = POWER_SUPPLY_PROP_CHARGE_COUNTER,
	[GAUGE_CYCLES] = POWER_SUPPLY_PROP_CYCLE_COUNT,
};

struct oplus_gauge {
	struct i2c_client *client;
	const struct oplus_gauge_regs *regs;
	struct power_supply *psy;
	struct power_supply_desc desc;
	int design_uah;
	bool modify_soc_smooth;
	bool temp_error;
	struct mutex lock; /* Protect the snapshot and direct charge state. */
	int snapshot[ARRAY_SIZE(oplus_gauge_props)];
	unsigned long sampled;
	bool valid;
	bool direct;
};

static int oplus_gauge_read_word(struct oplus_gauge *gauge, u8 reg)
{
	int ret, retries;

	/* Only the control command and ZY0602 need the vendor retry delay. */
	retries = reg == BQ_CONTROL || gauge->regs == &zy0602 ? 4 : 0;
	ret = i2c_smbus_read_word_data(gauge->client, reg);
	while (ret < 0 && retries--) {
		usleep_range(5000, 5100);
		ret = i2c_smbus_read_word_data(gauge->client, reg);
	}

	return ret;
}

static int oplus_gauge_control(struct oplus_gauge *gauge, u16 cmd)
{
	return i2c_smbus_write_word_data(gauge->client, BQ_CONTROL, cmd);
}

static int oplus_gauge_query(struct oplus_gauge *gauge, u16 cmd)
{
	int ret;

	ret = oplus_gauge_control(gauge, BQ_CONTROL_STATUS);
	if (ret)
		return ret;
	usleep_range(66, 100);
	ret = oplus_gauge_control(gauge, cmd);
	if (ret)
		return ret;
	usleep_range(66, 100);
	return oplus_gauge_read_word(gauge, BQ_CONTROL);
}

static int oplus_gauge_identify(struct oplus_gauge *gauge)
{
	struct i2c_client *client = gauge->client;
	int id, fw, ret;

	/* Prime Control() and sample status twice before reading the ID. */
	ret = oplus_gauge_control(gauge, BQ_CONTROL_STATUS);
	if (ret)
		return ret;
	usleep_range(66, 100);
	oplus_gauge_read_word(gauge, BQ_CONTROL);
	usleep_range(66, 100);
	ret = oplus_gauge_read_word(gauge, BQ_CONTROL);
	if (ret < 0)
		return ret;
	usleep_range(66, 100);
	id = oplus_gauge_query(gauge, BQ_DEVICE_TYPE);
	if (id < 0)
		return id;
	usleep_range(66, 100);
	fw = oplus_gauge_query(gauge, BQ_FW_VERSION);
	if (fw < 0)
		return fw;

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

	if (gauge->regs == &bq27541 || gauge->regs == &bq28z610) {
		ret = oplus_gauge_control(gauge, BQ_CONTROL_STATUS);
		if (ret)
			return ret;
		usleep_range(66, 100);
		ret = oplus_gauge_control(gauge, BQ_ENABLE_IT);
		if (ret)
			return ret;
	}

	dev_info(&client->dev, "%s gauge, ID %#x, FW %#x\n",
		 gauge->regs->name, id, fw);
	return 0;
}

/* The serial bus is held for the complete gauge maintenance operation. */
static int oplus_gauge_is_sealed(struct oplus_gauge *gauge)
{
	int ret;

	ret = oplus_gauge_control(gauge, BQ_CONTROL_STATUS);
	if (ret)
		return ret;
	usleep_range(10000, 10100);
	ret = oplus_gauge_read_word(gauge, BQ_CONTROL);
	if (ret < 0)
		return ret;
	return !!(ret & (gauge->regs == &bq27411 ? BIT(13) : BIT(14)));
}

static int oplus_gauge_set_sealed(struct oplus_gauge *gauge, bool seal)
{
	static const u16 bq27541_cmds[] = { 0x1115, 0x1986, 0xffff, 0xffff };
	static const u16 bq27411_cmds[] = { 0x8000, 0x8000, 0xffff, 0xffff };
	static const u16 seal_cmd = BQ_SEAL;
	const u16 *cmds;
	int i, ret, count;

	ret = oplus_gauge_is_sealed(gauge);
	if (ret < 0)
		return ret;
	if (ret == seal)
		return 0;

	if (seal) {
		cmds = &seal_cmd;
		count = 1;
	} else if (gauge->regs == &bq27411) {
		cmds = bq27411_cmds;
		count = ARRAY_SIZE(bq27411_cmds);
	} else {
		cmds = bq27541_cmds;
		count = ARRAY_SIZE(bq27541_cmds);
	}
	for (i = 0; i < count; i++) {
		ret = oplus_gauge_control(gauge, cmds[i]);
		if (ret)
			return ret;
		usleep_range(10000, 10100);
	}
	for (i = 0; i < 100; i++) {
		ret = oplus_gauge_is_sealed(gauge);
		if (ret < 0)
			return ret;
		if (ret == seal)
			return 0;
		usleep_range(10000, 10100);
	}
	return -ETIMEDOUT;
}

static int bq27411_config_mode(struct oplus_gauge *gauge, bool enable)
{
	int ret, i;

	usleep_range(1000, 1100);
	ret = oplus_gauge_control(gauge, enable ? BQ27411_SET_CFG :
						BQ27411_EXIT_CFG);
	if (ret)
		return ret;
	usleep_range(1000, 1100);
	for (i = 0; i < 100; i++) {
		ret = oplus_gauge_read_word(gauge, BQ27411_FLAGS);
		if (ret < 0)
			return ret;
		if (!!(ret & BQ27411_CFGUPMODE) == enable)
			return 0;
		msleep(50);
	}
	return -ETIMEDOUT;
}

static int bq27411_write_parameter(struct i2c_client *client, u8 class,
				   u8 addr, u8 value)
{
	int ret, old, csum;

	usleep_range(1000, 1100);
	ret = i2c_smbus_write_word_data(client, BQ27411_CLASS, class);
	if (ret)
		return ret;
	usleep_range(10000, 10100);
	old = i2c_smbus_read_byte_data(client, addr);
	if (old < 0)
		return old;
	if (old == value)
		return 0;

	usleep_range(1000, 1100);
	csum = i2c_smbus_read_byte_data(client, BQ27411_CHECKSUM);
	if (csum < 0)
		return csum;
	usleep_range(1000, 1100);
	ret = i2c_smbus_write_byte_data(client, addr, value);
	if (ret)
		return ret;
	usleep_range(2000, 2100);
	return i2c_smbus_write_byte_data(client, BQ27411_CHECKSUM,
					 (csum + old - value) & 0xff);
}

static int bq27411_write_smoothing(struct oplus_gauge *gauge, bool powerup)
{
	static const struct {
		u8 class;
		u8 addr;
		u8 boot;
		u8 shutdown;
	} params[] = {
		{ 0x6b, 0x42, 0x11, 0x71 }, /* CC dead band */
		{ 0x40, 0x42, 0x07, 0x0f }, /* OpConfigB */
		{ 0x24, 0x48, 0x32, 0x32 }, /* DOD at end of charge */
	};
	int ret, rc;
	unsigned int i;

	ret = bq27411_config_mode(gauge, true);
	if (ret)
		goto exit;
	ret = i2c_smbus_write_byte_data(gauge->client, BQ27411_BLOCK_CONTROL, 0);
	if (ret)
		goto exit;

	usleep_range(5000, 5100);
	for (i = 0; i < ARRAY_SIZE(params); i++) {
		u8 value = powerup ? params[i].boot : params[i].shutdown;

		ret = bq27411_write_parameter(gauge->client, params[i].class,
					      params[i].addr, value);
		if (ret)
			break;
	}
exit:
	rc = bq27411_config_mode(gauge, false);
	return ret ?: rc;
}

static int oplus_gauge_smoothing(struct oplus_gauge *gauge, bool powerup)
{
	int ret, rc;

	if (!gauge->modify_soc_smooth)
		return 0;

	ret = oplus_gauge_set_sealed(gauge, false);
	if (ret)
		return ret;
	msleep(50);
	ret = bq27411_write_smoothing(gauge, powerup);
	if (ret)
		ret = bq27411_write_smoothing(gauge, powerup);

	usleep_range(1000, 1100);
	rc = oplus_gauge_set_sealed(gauge, true);
	return ret ?: rc;
}

/* Caller owns the AP read window and holds the shared bus lock. */
static int oplus_gauge_read(struct oplus_gauge *gauge,
			    enum power_supply_property prop, int *value)
{
	const struct oplus_gauge_regs *regs = gauge->regs;
	int raw;
	u8 reg;

	switch (prop) {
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

	raw = oplus_gauge_read_word(gauge, reg);
	if (raw < 0)
		return raw;

	switch (prop) {
	case POWER_SUPPLY_PROP_CAPACITY:
		if (raw > 100)
			return -ENODATA;
		*value = raw;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		*value = raw;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (raw == 0xffff)
			return -ENODATA;
		/* Gauge units are tenths of a kelvin. */
		*value = raw - 2731;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* SMB2 expects discharge-positive current from its BMS. */
		*value = -(s16)raw * 1000;
		break;
	default:
		*value = raw * 1000;
		break;
	}

	return 0;
}

static void oplus_gauge_unpack(const struct oplus_gauge *gauge,
			       struct oplus_pack *pack)
{
	pack->uv = gauge->snapshot[GAUGE_VOLTAGE];
	pack->ua = gauge->snapshot[GAUGE_CURRENT];
	pack->temp = gauge->snapshot[GAUGE_TEMP];
	pack->soc = gauge->snapshot[GAUGE_SOC];
}

/* Publish the complete sample from one AP read window. */
int oplus_gauge_read_pack_locked(struct power_supply *psy, struct oplus_pack *pack,
				 bool vooc)
{
	/* The 0x58 window starts with SOC. The periodic poll starts with VBAT. */
	static const u8 vooc_order[] = {
		GAUGE_SOC, GAUGE_VOLTAGE, GAUGE_TEMP, GAUGE_CURRENT,
		GAUGE_REMAINING, GAUGE_FULL, GAUGE_CYCLES,
	};
	struct oplus_gauge *gauge = power_supply_get_drvdata(psy);
	int values[ARRAY_SIZE(oplus_gauge_props)] = {};
	int i, index, ret = 0;

	for (index = GAUGE_VOLTAGE; index < gauge->desc.num_properties; index++) {
		i = vooc ? vooc_order[index - GAUGE_VOLTAGE] : index;
		ret = oplus_gauge_read(gauge, oplus_gauge_props[i], &values[i]);
		if (i == GAUGE_TEMP) {
			/* First I/O error reuses the last temperature. */
			if (ret && ret != -ENODATA && gauge->valid) {
				values[i] = gauge->temp_error ? -400 :
					    gauge->snapshot[i];
				gauge->temp_error = !gauge->temp_error;
				ret = 0;
			} else {
				gauge->temp_error = false;
			}
		}
		if (ret) {
			if (i <= GAUGE_SOC)
				break;
			/* FCC, remaining capacity and cycles are telemetry. */
			values[i] = ret;
			ret = 0;
		}
	}

	mutex_lock(&gauge->lock);
	gauge->valid = !ret;
	if (ret) {
		/* Keep live VBAT for protection after a later read fails. */
		pack->uv = values[GAUGE_VOLTAGE];
	} else {
		memcpy(gauge->snapshot, values, sizeof(values));
		oplus_gauge_unpack(gauge, pack);
		gauge->sampled = jiffies;
		if (pack->ua >= 0)
			gauge->direct = false;
	}
	mutex_unlock(&gauge->lock);
	return ret;
}

static bool oplus_gauge_fresh(const struct oplus_gauge *gauge)
{
	return gauge->valid && time_before(jiffies, gauge->sampled + VOOC_WATCHDOG);
}

int oplus_gauge_cached_pack(struct power_supply *psy, struct oplus_pack *pack)
{
	struct oplus_gauge *gauge = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&gauge->lock);
	if (oplus_gauge_fresh(gauge))
		oplus_gauge_unpack(gauge, pack);
	else
		ret = -ENODATA;
	mutex_unlock(&gauge->lock);
	return ret;
}

void oplus_gauge_set_direct(struct power_supply *psy, bool direct)
{
	struct oplus_gauge *gauge = power_supply_get_drvdata(psy);

	mutex_lock(&gauge->lock);
	gauge->direct = direct;
	mutex_unlock(&gauge->lock);
}

static int oplus_gauge_get_property(struct power_supply *psy,
				    enum power_supply_property prop,
				    union power_supply_propval *val)
{
	struct oplus_gauge *gauge = power_supply_get_drvdata(psy);
	bool fresh;
	int i, ret = -EBUSY;

	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		val->strval = gauge->regs->name;
		return 0;
	}
	if (prop == POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN) {
		val->intval = gauge->design_uah;
		return 0;
	}

	mutex_lock(&gauge->lock);
	fresh = oplus_gauge_fresh(gauge);
	if (prop == POWER_SUPPLY_PROP_STATUS) {
		val->intval = fresh && gauge->direct ?
			POWER_SUPPLY_STATUS_CHARGING : POWER_SUPPLY_STATUS_UNKNOWN;
		ret = 0;
	} else if (fresh) {
		ret = -ENODATA;
		for (i = GAUGE_VOLTAGE; i < gauge->desc.num_properties; i++) {
			if (oplus_gauge_props[i] != prop)
				continue;
			val->intval = gauge->snapshot[i];
			ret = i > GAUGE_SOC && val->intval < 0 ? val->intval : 0;
			break;
		}
	}
	mutex_unlock(&gauge->lock);

	/* Before the first charger update, fall back to a direct AP read. */
	if (!fresh && prop != POWER_SUPPLY_PROP_STATUS && oplus_vooc_bus_get()) {
		ret = oplus_gauge_read(gauge, prop, &val->intval);
		oplus_vooc_bus_put();
	}
	return ret;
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

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_WORD_DATA |
				     I2C_FUNC_SMBUS_BYTE_DATA))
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

	mutex_init(&gauge->lock);
	gauge->client = client;
	gauge->design_uah = design;
	if (!oplus_vooc_bus_get())
		return -EPROBE_DEFER;
	ret = oplus_gauge_identify(gauge);
	if (!ret && gauge->regs == &bq27411 &&
	    of_property_read_bool(dev->of_node, "oplus,modify-soc-smooth")) {
		gauge->modify_soc_smooth = true;
		if (oplus_gauge_smoothing(gauge, true))
			dev_warn(dev, "unable to set gauge smoothing parameters\n");
	}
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
	return 0;
}

static int oplus_gauge_reset(struct oplus_gauge *gauge)
{
	bool bq27411_reset = gauge->regs == &bq27411;
	int ret, rc;

	ret = oplus_gauge_set_sealed(gauge, false);
	if (ret)
		return ret;
	ret = oplus_gauge_control(gauge, bq27411_reset ? BQ27411_RESET : BQ_RESET);
	msleep(50);
	if (bq27411_reset) {
		rc = oplus_gauge_set_sealed(gauge, true);
		if (rc)
			return rc;
	}
	msleep(150);
	return ret;
}

static void oplus_gauge_shutdown(struct i2c_client *client)
{
	struct oplus_gauge *gauge = i2c_get_clientdata(client);
	struct power_supply *batt;
	union power_supply_propval soc;
	int uv, temp, ret;
	bool empty = false;

	batt = power_supply_get_by_name("battery");
	if (batt) {
		ret = power_supply_get_property(batt, POWER_SUPPLY_PROP_CAPACITY,
						&soc);
		empty = !ret && !soc.intval;
		power_supply_put(batt);
	}

	if (!oplus_vooc_bus_get())
		return;
	if (empty && gauge->regs != &bq28z610 &&
	    !oplus_gauge_read(gauge, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) &&
	    uv > 2500000 && uv <= 3300000 &&
	    !oplus_gauge_read(gauge, POWER_SUPPLY_PROP_TEMP, &temp) && temp > 150)
		ret = oplus_gauge_reset(gauge);
	else
		ret = oplus_gauge_smoothing(gauge, false);
	oplus_vooc_bus_put();

	if (ret)
		dev_err(&client->dev, "gauge shutdown failed: %d\n", ret);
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
	.shutdown = oplus_gauge_shutdown,
};
module_i2c_driver(oplus_gauge_driver);

MODULE_DESCRIPTION("OPPO Reno external fuel gauge");
MODULE_LICENSE("GPL");
