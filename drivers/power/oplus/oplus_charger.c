// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 Guangdong OPLUS Mobile Comm Corp., Ltd.
 *
 * OPPO 18097 single-cell charging policy. SMB2 owns the power path.
 */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pmic-voter.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>
#include <soc/oplus/system/boot_mode.h>

#include "oplus_vooc.h"

#define BATTERY_VOTER		"OPLUS_BATTERY"
#define FULL_VOTER		"OPLUS_FULL"
#define VOOC_VOTER		"OPLUS_VOOC"

/* con_volt_18097[] in the vendor thermistor calibration, in microvolts. */
#define USB_HOT_UV		608000
#define USB_COOL_UV		710000
#define USB_OPEN_UV		1779000

#define NORMAL_FV_UV		4387000
#define FFC_FV_UV		4500000
#define VBAT_HIGH_UV		4500000
#define VBUS_HIGH_UV		5800000
#define FV_STEP_UV		8000
#define ITERM_UA		200000
#define CHARGE_TIMEOUT_SEC	36000
#define POLL_SECONDS		5
#define POLL_INTERVAL		(POLL_SECONDS * HZ)

enum oplus_temp_zone {
	TBATT_UNSET,
	TBATT_LOW,
	TBATT_COLD,
	TBATT_LITTLE_COLD,
	TBATT_COOL,
	TBATT_LITTLE_COOL,
	TBATT_NORMAL,
	TBATT_WARM,
	TBATT_HIGH,
};

struct oplus_charge_limit {
	int upper_decic;
	int fcc_ua;
	int fv_uv;
	int full_uv;
	int over_uv;
	int recharge_uv;
};

enum oplus_screen_band {
	SCREEN_NORMAL,
	SCREEN_WARM,
	SCREEN_HIGH,
};

/* 18097 resets the two normal bands to a 4397 mV over-limit on plug-in. */
static const struct oplus_charge_limit limits[] = {
	[TBATT_LOW]	 = { -20 },
	[TBATT_COLD]	 = {   0,  330000, 3980000, 3930000, 3980000, 300000 },
	[TBATT_LITTLE_COLD] = { 50, 1788000, 4387000, 4350000, 4387000, 200000 },
	[TBATT_COOL]	 = { 120, 2100000, 4387000, 4350000, 4387000, 100000 },
	[TBATT_LITTLE_COOL] = {160, 2100000, 4387000, 4350000, 4397000, 100000 },
	[TBATT_NORMAL]	 = { 450, 2000000, 4387000, 4350000, 4397000, 100000 },
	[TBATT_WARM]	 = { 531, 1016000, 4130000, 4080000, 4130000, 100000 },
};

/* These counters belong to one charging session, including the VOOC handoff. */
struct oplus_charge_cycle {
	unsigned int elapsed;
	bool failed;
	bool full;
	bool high_cell;
	u8 cell_count;
	u8 over_count;
	u8 full_count;
	u8 hw_count;
	u8 recharge_count;
	u8 vbus_count;
	int fv_uv;
	enum oplus_screen_band screen_band;
	int screen_warm;
	int screen_high;
	u8 screen_count[3];
};

struct oplus_protection {
	struct i2c_client *client;
	struct power_supply *gauge, *usb, *batt;
	struct iio_channel *usb_temp;
	struct votable *fcc, *fv, *disable, *icl;
	struct delayed_work poll;
	struct notifier_block usb_nb;
	struct mutex lock; /* Serializes PMIC policy with MCU samples. */
	struct oplus_charge_cycle cycle;
	enum oplus_temp_zone zone;
	int zone_temp;
	int hysteresis;
	unsigned long next_hot_check;
	u8 hot_count;
	u8 emergency_count;
	struct oplus_short_ic short_ic;
	struct oplus_soc soc;
	struct oplus_vooc *vooc;
	struct mutex update_lock; /* Holds the VOOC link across one tick. */
	unsigned long suspend_time;
	bool limited;
	bool connected;
	bool ffc;
	bool screen_on;
	bool usb_hot;
	bool stopped;
	bool retry_fcc;
	bool retry_fv;
	bool retry_disable;
	bool retry_icl;
};

/* pmic-voter caches even a failed callback, including an unchanged retry. */
static int oplus_vote(struct votable *v, bool *retry, bool enable, int value)
{
	int ret = vote(v, BATTERY_VOTER, enable, value);

	if ((ret || *retry) && is_client_vote_enabled(v, BATTERY_VOTER) == enable)
		ret = rerun_election(v);
	*retry = ret != 0;
	return ret;
}

/* The regular SMB2 stop sequence is separate from MCU handover. */
static void oplus_ramp_down(struct oplus_protection *chip)
{
	if (get_effective_result(chip->disable) || !chip->connected)
		return;
	switch (chip->zone) {
	case TBATT_LITTLE_COOL:
	case TBATT_NORMAL:
		oplus_vote(chip->fcc, &chip->retry_fcc, true, 2100000);
		msleep(50);
		fallthrough;
	case TBATT_LITTLE_COLD:
	case TBATT_COOL:
	case TBATT_WARM:
		oplus_vote(chip->fcc, &chip->retry_fcc, true, 330000);
		msleep(50);
		break;
	default:
		break;
	}
}

static void oplus_disable_charging(struct oplus_protection *chip, bool disable)
{
	int ret;

	if (disable && !chip->stopped)
		oplus_ramp_down(chip);
	ret = oplus_vote(chip->disable, &chip->retry_disable, disable, 0);
	if (ret)
		dev_err_ratelimited(&chip->client->dev, "CHG_DISABLE=%d failed: %d\n",
				    disable, ret);
	else if (chip->stopped && !disable)
		dev_info(&chip->client->dev, "battery protection vote cleared\n");
	chip->stopped = disable || ret;
}

struct oplus_short_ic *oplus_short_get(struct i2c_client *client)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	return &chip->short_ic;
}

static int oplus_check_protection(struct oplus_protection *chip)
{
	struct device *dev = &chip->client->dev;
	int ret, uv;

	if (!chip->usb_temp)
		return 0;

	ret = iio_read_channel_processed(chip->usb_temp, &uv);
	if (ret < 0)
		return ret;
	if (uv <= USB_HOT_UV)
		chip->usb_hot = true;
	else if (uv >= USB_COOL_UV && uv <= USB_OPEN_UV)
		chip->usb_hot = false;

	if (uv > USB_OPEN_UV || chip->usb_hot) {
		if (!chip->stopped)
			dev_warn(dev, "USB thermistor out of range: %d uV\n", uv);
		return -ERANGE;
	}
	return 0;
}

/* Shift only the boundary crossed last. Normal uses the nominal limits. */
static enum oplus_temp_zone oplus_zone(struct oplus_protection *chip, int temp)
{
	enum oplus_temp_zone zone;
	int upper;

	for (zone = TBATT_LOW; zone < TBATT_HIGH; zone++) {
		upper = limits[zone].upper_decic;
		if (chip->zone == zone && chip->hysteresis > 0)
			upper += chip->hysteresis;
		if (chip->zone == zone + 1 && chip->hysteresis < 0)
			upper += chip->hysteresis;
		if (temp < upper)
			break;
	}

	if (chip->zone != zone) {
		chip->hysteresis = 0;
		if (chip->zone != TBATT_UNSET && zone != TBATT_NORMAL)
			chip->hysteresis = temp > chip->zone_temp ? -20 : 20;
		chip->zone_temp = temp;
	}
	return zone;
}

static void oplus_check_hot(struct oplus_protection *chip, int temp)
{
	if (IS_ENABLED(CONFIG_OPLUS_PROJECTINFO) && qpnp_is_power_off_charging())
		return;

	/* USB notifications can also wake the poller between periodic reads. */
	if (temp <= 850)
		chip->emergency_count = 0;
	if (temp <= 770)
		chip->hot_count = 0;
	if (chip->hot_count && time_before(jiffies, chip->next_hot_check))
		return;
	chip->next_hot_check = jiffies + POLL_INTERVAL;
	if (temp > 770)
		chip->hot_count++;
	if (temp > 850)
		chip->emergency_count++;
	if (chip->hot_count == 18 || chip->emergency_count == 6) {
		dev_crit(&chip->client->dev, "persistent battery overheat: %d deciC\n",
			 temp);
		orderly_poweroff(true);
	}
}

static int oplus_check_pack(struct oplus_protection *chip,
			    const struct oplus_pack *pack)
{
	struct oplus_charge_cycle *cycle = &chip->cycle;
	enum oplus_temp_zone zone;

	if (cycle->failed || pack->uv <= 0)
		return -ERANGE;

	zone = oplus_zone(chip, pack->temp);
	if (zone != chip->zone) {
		if ((chip->zone == TBATT_WARM || chip->zone == TBATT_COLD) &&
		    pack->soc != 100)
			cycle->full = false;
		chip->zone = zone;
		cycle->cell_count = 0;
		cycle->high_cell = false;
		cycle->over_count = 0;
		cycle->full_count = 0;
		cycle->hw_count = 0;
		cycle->recharge_count = 0;
		cycle->fv_uv = 0;
	}
	if (zone == TBATT_LOW || zone == TBATT_HIGH) {
		cycle->elapsed = 0;
		if (!chip->stopped)
			dev_warn(&chip->client->dev, "battery temperature out of range: %d deciC\n",
				 pack->temp);
		return -ERANGE;
	}
	return 0;
}

/* Read OTP once per policy tick. Only the MCU may open a 0x58 window. */
static int oplus_read_pack(struct oplus_protection *chip, struct oplus_pack *pack,
			   bool tick, bool *defer)
{
	int ret;

	if (!oplus_vooc_bus_get()) {
		*defer = true;
		return oplus_gauge_cached_pack(chip->gauge, pack);
	}
	ret = oplus_gauge_read_pack_locked(chip->gauge, pack, !tick);
	if (tick)
		oplus_short_read(chip->client, &chip->short_ic);
	oplus_vooc_bus_put();
	return ret;
}

static int oplus_protect_pack(struct oplus_protection *chip,
			      const struct oplus_pack *pack, int ret)
{
	struct oplus_short_ic *ic = &chip->short_ic;

	chip->limited = ic->sw_fault || READ_ONCE(ic->limit_chg) ||
			(READ_ONCE(ic->hw_enabled) && ic->fault);
	/* 18097 keeps VBAT protection active even at the FFC float target. */
	if (chip->connected && pack->uv >= VBAT_HIGH_UV) {
		if (!chip->cycle.failed)
			dev_err(&chip->client->dev, "VBAT high: %d uV\n", pack->uv);
		chip->cycle.failed = true;
	}
	if (!ret)
		ret = oplus_check_pack(chip, pack);
	return ret ?: oplus_check_protection(chip);
}

/* Count only five-second samples; a frame or a synchronous recheck is not a tick. */
static void oplus_charge_tick(struct oplus_protection *chip,
			      const struct oplus_pack *pack)
{
	struct oplus_charge_cycle *c = &chip->cycle;
	const struct oplus_charge_limit *limit = &limits[chip->zone];
	int fv_uv = chip->limited ? 3800000 : limit->fv_uv;
	int full_uv = chip->limited ? 3750000 : limit->full_uv;
	int delta;

	if (c->full) {
		c->elapsed = 0;
		if (pack->uv > fv_uv - limit->recharge_uv) {
			c->recharge_count = 0;
		} else if (++c->recharge_count >= 6) {
			if (READ_ONCE(chip->short_ic.limit_rechg)) {
				c->recharge_count = 5;
				return;
			}
			c->full = false;
			c->recharge_count = 0;
			c->fv_uv = 0;
		}
		return;
	}

	/* The vendor cell-voltage counters accumulate across the dead band. */
	if ((chip->zone == TBATT_LITTLE_COLD || chip->zone == TBATT_COOL) &&
	    (c->high_cell ? pack->uv < 4000000 : pack->uv > 4180000) &&
	    ++c->cell_count >= 3) {
		c->high_cell = !c->high_cell;
		c->cell_count = 0;
	}

	if (pack->uv < limit->over_uv) {
		c->over_count = 0;
	} else if (++c->over_count >= 3) {
		c->over_count = 0;
		c->fv_uv = (c->fv_uv ?: limit->fv_uv) - FV_STEP_UV;
		dev_info(&chip->client->dev, "VBAT %d uV, lowering FV to %d uV\n",
			 pack->uv, c->fv_uv);
	}

	/* BMS current is negative into the cell. */
	c->full_count = pack->uv > full_uv && pack->ua >= -ITERM_UA ?
			c->full_count + 1 : 0;
	delta = !chip->limited && chip->zone == TBATT_NORMAL ? 150000 : 18000;
	c->hw_count = pack->uv >= fv_uv + delta ? c->hw_count + 1 : 0;
	if (c->full_count >= (pack->ua < 0 ? 6 : 11) || c->hw_count >= 4 ||
	    (!is_client_vote_enabled(chip->disable, FULL_VOTER) &&
	     oplus_smb2_batt_status(chip->batt) == POWER_SUPPLY_STATUS_FULL)) {
		c->full = true;
		c->full_count = 0;
		c->hw_count = 0;
		c->over_count = 0;
		c->elapsed = 0;
	}
}

/* Seed the screen limit at plug-in. Later changes need four samples. */
static void oplus_screen_tick(struct oplus_charge_cycle *c, int temp)
{
	enum oplus_screen_band band;

	if (!c->screen_warm) {
		c->screen_warm = 350;
		c->screen_high = 370;
		c->screen_band = temp > 370 ? SCREEN_HIGH :
				 temp > 350 ? SCREEN_WARM : SCREEN_NORMAL;
		return;
	}
	band = temp > c->screen_high ? SCREEN_HIGH :
	       temp > c->screen_warm ? SCREEN_WARM : SCREEN_NORMAL;
	if (++c->screen_count[band] < 4)
		return;
	memset(c->screen_count, 0, sizeof(c->screen_count));
	if (band == c->screen_band)
		return;

	/* Shift only the boundary just crossed by one degree. */
	c->screen_warm = 350;
	c->screen_high = 370;
	if (band == SCREEN_HIGH)
		c->screen_high -= 10;
	else if (band == SCREEN_NORMAL)
		c->screen_warm += 10;
	else if (c->screen_band == SCREEN_NORMAL)
		c->screen_warm -= 10;
	else
		c->screen_high += 10;
	c->screen_band = band;
}

static int oplus_screen_limit(struct oplus_protection *chip)
{
	if (!READ_ONCE(chip->screen_on) || chip->ffc ||
	    chip->cycle.screen_band == SCREEN_NORMAL)
		return 0;
	return chip->cycle.screen_band == SCREEN_HIGH ? 1200000 : 1500000;
}

static int oplus_input_limit(struct oplus_protection *chip)
{
	return oplus_vote(chip->icl, &chip->retry_icl,
			  chip->cycle.vbus_count == 2, 0);
}

void oplus_set_screen_on(struct i2c_client *client, bool on)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	WRITE_ONCE(chip->screen_on, on);
}

/* FFC overrides the float voltage in just these two 18097 bands. */
static bool oplus_ffc_zone(enum oplus_temp_zone zone)
{
	return zone == TBATT_NORMAL || zone == TBATT_LITTLE_COOL;
}

static int oplus_set_limits(struct oplus_protection *chip)
{
	const struct oplus_charge_limit *limit = &limits[chip->zone];
	int fv_uv = chip->cycle.fv_uv ?: limit->fv_uv;
	int fcc_ua = limit->fcc_ua;
	int ret;

	if (chip->cycle.high_cell)
		fcc_ua = chip->zone == TBATT_LITTLE_COLD ? 1073000 : 1788000;
	if (chip->ffc && oplus_ffc_zone(chip->zone))
		fv_uv = FFC_FV_UV;
	if (chip->limited) {
		fcc_ua = min(fcc_ua, 512000);
		fv_uv = min(fv_uv, 3800000);
	}

	ret = oplus_vote(chip->fcc, &chip->retry_fcc, true, fcc_ua);
	if (ret)
		return ret;
	return oplus_vote(chip->fv, &chip->retry_fv, true, fv_uv);
}

/* An MCU read window may be the only time an excursion can be observed. */
int oplus_protection_sample(struct i2c_client *client, struct oplus_pack *pack)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);
	bool defer = false;
	int ret;

	mutex_lock(&chip->lock);
	if (chip->stopped || chip->cycle.full || chip->cycle.failed) {
		ret = -EPERM;
		goto out;
	}
	ret = oplus_read_pack(chip, pack, false, &defer);
	if (!defer) {
		ret = oplus_protect_pack(chip, pack, ret);
		if (ret)
			oplus_disable_charging(chip, true);
		else if (chip->limited)
			ret = -EPERM;
	}
out:
	mutex_unlock(&chip->lock);
	return ret;
}

/* Only change the 18097 profile. Clamp FV before the VOOC current vote goes. */
int oplus_set_ffc(struct i2c_client *client, struct power_supply *batt,
		  bool enable)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);
	union power_supply_propval fv;
	int rc, ret = 0;

	mutex_lock(&chip->lock);
	if (enable == chip->ffc)
		goto out;
	if (enable) {
		/*
		 * During the handover the PMIC is disabled. The vendor checks
		 * the charging state here and defers read_full() until later.
		 */
		if (chip->stopped || chip->cycle.failed || chip->cycle.full ||
		    chip->limited || !oplus_ffc_zone(chip->zone) ||
		    power_supply_get_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX,
					      &fv) ||
		    fv.intval != NORMAL_FV_UV) {
			ret = -ERANGE;
			goto out;
		}
		fv.intval = FFC_FV_UV;
		ret = power_supply_set_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX,
						&fv);
		if (!ret)
			ret = oplus_vote(chip->fv, &chip->retry_fv, true,
					 FFC_FV_UV);
		if (!ret && get_effective_result(chip->fv) == FFC_FV_UV) {
			chip->ffc = true;
			chip->cycle.full_count = 0;
			chip->cycle.hw_count = 0;
			chip->cycle.over_count = 0;
			goto out;
		}
		/* Restore the profile if another FV voter capped the request. */
	}

	chip->ffc = false;
	if (chip->zone > TBATT_LOW && chip->zone < TBATT_HIGH) {
		rc = oplus_set_limits(chip);
		if (rc)
			ret = rc;
	} else {
		ret = oplus_vote(chip->fv, &chip->retry_fv, true, NORMAL_FV_UV);
	}
	/* Leave an intervening lower profile in place. */
	rc = power_supply_get_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX, &fv);
	if (!rc && fv.intval == FFC_FV_UV) {
		fv.intval = NORMAL_FV_UV;
		rc = power_supply_set_property(batt, POWER_SUPPLY_PROP_VOLTAGE_MAX,
					       &fv);
	}
	if (!ret)
		ret = rc;
	if (ret)
		oplus_disable_charging(chip, true);
	else if (enable)
		ret = -EAGAIN;
out:
	mutex_unlock(&chip->lock);
	return ret;
}

/* Both the 18097 DCP path and its PD sink use 5 V. */
static int oplus_check_vbus(struct oplus_protection *chip)
{
	union power_supply_propval val;
	struct oplus_charge_cycle *c = &chip->cycle;
	int ret;

	ret = power_supply_get_property(chip->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW,
					&val);
	if (ret)
		return ret;
	if (val.intval <= VBUS_HIGH_UV)
		c->vbus_count = 0;
	else if (c->vbus_count < 2 && ++c->vbus_count == 2)
		dev_warn(&chip->client->dev, "high VBUS: %d uV\n", val.intval);
	return 0;
}

static int oplus_update_port(struct oplus_protection *chip, bool vooc)
{
	union power_supply_propval present, mode, uv;
	struct device *dev = &chip->client->dev;
	struct oplus_charge_cycle *c = &chip->cycle;
	int ret;

	ret = power_supply_get_property(chip->usb, POWER_SUPPLY_PROP_PRESENT,
					&present);
	if (ret)
		return ret;
	if (present.intval) {
		if (!chip->connected) {
			pm_stay_awake(dev);
			WRITE_ONCE(chip->connected, true);
			c->elapsed = 0;
			chip->zone = TBATT_UNSET;
			chip->hysteresis = 0;
		}
		if (!c->full && !c->failed && c->elapsed >= CHARGE_TIMEOUT_SEC) {
			dev_err(dev, "charge timeout, stopped until unplug\n");
			c->failed = true;
		}
	} else if (!vooc && (chip->connected || c->failed)) {
		/* A VOOC adapter can briefly drop VBUS at NORMAL_FULL. */
		if (power_supply_get_property(chip->usb,
					      POWER_SUPPLY_PROP_TYPEC_MODE, &mode) ||
		    mode.intval != POWER_SUPPLY_TYPEC_NONE ||
		    power_supply_get_property(chip->usb,
					      POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) ||
		    uv.intval < 0 || uv.intval >= 2000000)
			return 0;
		memset(c, 0, sizeof(*c));
		chip->zone = TBATT_UNSET;
		chip->hysteresis = 0;
		WRITE_ONCE(chip->connected, false);
		pm_relax(dev);
	}
	return 0;
}

/* The VOOC consumer is device-linked to the charge controller. */
void oplus_charger_link(struct i2c_client *client, struct oplus_vooc *vooc)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	mutex_lock(&chip->update_lock);
	chip->vooc = vooc;
	mutex_unlock(&chip->update_lock);
}

static int oplus_check_charge(struct oplus_protection *chip,
			      struct oplus_pack *pack, bool *valid)
{
	struct oplus_charge_cycle *c = &chip->cycle;
	bool vooc = is_client_vote_enabled(chip->disable, VOOC_VOTER);
	bool defer = false;
	int ret, rc;

	rc = oplus_update_port(chip, vooc);
	ret = oplus_read_pack(chip, pack, true, &defer);
	*valid = !ret;
	if (!ret)
		oplus_check_hot(chip, pack->temp);
	if (defer)
		return rc ?: (c->failed ? -ERANGE : ret);

	if (!ret && !rc && chip->connected && !vooc) {
		if (!chip->ffc)
			oplus_screen_tick(c, pack->temp);
		oplus_smb2_aicl(chip->batt, pack->uv, oplus_screen_limit(chip));
	}
	ret = oplus_protect_pack(chip, pack, ret);
	if (rc)
		return rc;
	if (chip->connected) {
		rc = oplus_check_vbus(chip);
		if (rc)
			return rc;
	}
	rc = oplus_input_limit(chip);
	if (rc || ret)
		return rc ?: ret;
	if (c->vbus_count == 2) {
		c->elapsed = 0;
		return -ERANGE;
	}
	if (chip->connected && !vooc && !chip->ffc)
		oplus_charge_tick(chip, pack);
	return oplus_set_limits(chip);
}

static void oplus_protection_update(struct oplus_protection *chip,
				    struct oplus_pack *pack, bool *valid)
{
	int ret;

	ret = oplus_check_charge(chip, pack, valid);
	if (ret && !chip->stopped)
		dev_warn(&chip->client->dev, "battery protection: %d\n", ret);
	if (ret)
		oplus_disable_charging(chip, true);
	if (chip->cycle.full != is_client_vote_enabled(chip->disable, FULL_VOTER)) {
		if (chip->cycle.full)
			oplus_ramp_down(chip);
		if (vote(chip->disable, FULL_VOTER, chip->cycle.full, 0)) {
			chip->retry_disable = true;
			oplus_disable_charging(chip, true);
			return;
		}
	}
	if (!ret)
		oplus_disable_charging(chip, false);
}

/* One policy tick supplies every consumer, including the FFC counters. */
static void oplus_charge_work(struct work_struct *work)
{
	struct oplus_protection *chip = container_of(to_delayed_work(work),
						    struct oplus_protection,
						    poll);
	struct oplus_pack pack = {};
	bool valid, allowed;
	int status, ui;

	mutex_lock(&chip->update_lock);
	mutex_lock(&chip->lock);
	oplus_protection_update(chip, &pack, &valid);
	if (chip->connected && !chip->cycle.failed)
		chip->cycle.elapsed += POLL_SECONDS;
	allowed = valid && !chip->stopped && !chip->cycle.full && !chip->limited;
	ui = chip->soc.status ? chip->soc.ui : pack.soc;
	mutex_unlock(&chip->lock);

	/* Protocol work takes the VOOC lock before the protection lock. */
	if (chip->vooc)
		oplus_vooc_tick(chip->vooc, &pack, ui, chip->connected, allowed);

	if (valid) {
		mutex_lock(&chip->lock);
		if (!chip->connected || chip->stopped)
			status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		else if (chip->cycle.full)
			status = POWER_SUPPLY_STATUS_FULL;
		else
			status = POWER_SUPPLY_STATUS_CHARGING;
		oplus_soc_update(&chip->soc, &pack, status, chip->connected,
				 !chip->limited && chip->zone >= TBATT_LITTLE_COLD &&
				 chip->zone <= TBATT_NORMAL);
		if (chip->limited && chip->cycle.full)
			chip->soc.status = POWER_SUPPLY_STATUS_NOT_CHARGING;
		oplus_smb2_set_ui(chip->batt, chip->soc.ui, chip->soc.status);
		mutex_unlock(&chip->lock);
		power_supply_changed(chip->batt);
	}
	mutex_unlock(&chip->update_lock);
	queue_delayed_work(system_freezable_wq, &chip->poll,
			   round_jiffies_relative(POLL_INTERVAL));
}

static int oplus_usb_changed(struct notifier_block *nb, unsigned long event,
			     void *data)
{
	struct oplus_protection *chip = container_of(nb, struct oplus_protection,
						    usb_nb);
	union power_supply_propval present;

	/* A recurring USB notification is not another charge cycle. */
	if (event == PSY_EVENT_PROP_CHANGED && data == chip->usb &&
	    !power_supply_get_property(chip->usb, POWER_SUPPLY_PROP_PRESENT,
				       &present) &&
	    !!present.intval != READ_ONCE(chip->connected) &&
	    (present.intval || !is_client_vote_enabled(chip->disable, VOOC_VOTER)))
		mod_delayed_work(system_freezable_wq, &chip->poll, 0);
	return NOTIFY_OK;
}

static void oplus_put_supply(void *data)
{
	power_supply_put(data);
}

static int oplus_protection_probe(struct i2c_client *client,
				  const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct oplus_protection *chip;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_BYTE_DATA))
		return -EOPNOTSUPP;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;
	chip->client = client;
	chip->stopped = true;
	chip->screen_on = true;
	if (of_find_property(dev->of_node, "io-channels", NULL)) {
		chip->usb_temp = devm_iio_channel_get(dev, "usb-temp");
		if (IS_ERR(chip->usb_temp))
			return PTR_ERR(chip->usb_temp);
	}
	chip->gauge = devm_power_supply_get_by_phandle(dev, "fuel-gauge");
	if (IS_ERR(chip->gauge))
		return PTR_ERR(chip->gauge);
	if (!chip->gauge)
		return -EPROBE_DEFER;

	chip->usb = power_supply_get_by_name("usb");
	if (!chip->usb)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, oplus_put_supply, chip->usb);
	if (ret)
		return ret;
	chip->batt = power_supply_get_by_name("battery");
	if (!chip->batt)
		return -EPROBE_DEFER;
	ret = devm_add_action_or_reset(dev, oplus_put_supply, chip->batt);
	if (ret)
		return ret;

	chip->fcc = find_votable("FCC");
	chip->fv = find_votable("FV");
	chip->disable = find_votable("CHG_DISABLE");
	chip->icl = find_votable("USB_ICL");
	if (!chip->fcc || !chip->fv || !chip->disable || !chip->icl)
		return -EPROBE_DEFER;

	mutex_init(&chip->lock);
	mutex_init(&chip->update_lock);
	INIT_DELAYED_WORK(&chip->poll, oplus_charge_work);
	i2c_set_clientdata(client, chip);
	ret = oplus_short_register(client);
	if (ret)
		return ret;
	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;
	chip->usb_nb.notifier_call = oplus_usb_changed;
	ret = power_supply_reg_notifier(&chip->usb_nb);
	if (ret) {
		device_init_wakeup(dev, false);
		return ret;
	}
	queue_delayed_work(system_freezable_wq, &chip->poll,
			   round_jiffies_relative(msecs_to_jiffies(500)));
	return 0;
}

static void oplus_charger_shutdown(struct i2c_client *client)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	power_supply_unreg_notifier(&chip->usb_nb);
	cancel_delayed_work_sync(&chip->poll);
}

static int oplus_protection_remove(struct i2c_client *client)
{
	struct oplus_protection *chip = i2c_get_clientdata(client);

	oplus_charger_shutdown(client);
	oplus_smb2_set_ui(chip->batt, -1, POWER_SUPPLY_STATUS_UNKNOWN);
	oplus_disable_charging(chip, true);
	vote(chip->disable, FULL_VOTER, false, 0);
	vote(chip->fv, BATTERY_VOTER, false, 0);
	vote(chip->fcc, BATTERY_VOTER, false, 0);
	vote(chip->icl, BATTERY_VOTER, false, 0);
	device_init_wakeup(&client->dev, false);
	return 0;
}

static int __maybe_unused oplus_charger_suspend(struct device *dev)
{
	struct oplus_protection *chip = dev_get_drvdata(dev);

	chip->suspend_time = ktime_get_boottime_seconds();
	return 0;
}

static int __maybe_unused oplus_charger_resume(struct device *dev)
{
	struct oplus_protection *chip = dev_get_drvdata(dev);

	chip->soc.sleep = ktime_get_boottime_seconds() - chip->suspend_time;
	mod_delayed_work(system_freezable_wq, &chip->poll, 0);
	return 0;
}

static SIMPLE_DEV_PM_OPS(oplus_charger_pm, oplus_charger_suspend,
			 oplus_charger_resume);

static const struct of_device_id oplus_protection_match[] = {
	{ .compatible = "oplus,oplus_short-ic" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_protection_match);

static struct i2c_driver oplus_protection_driver = {
	.driver = {
		.name = "oplus-short-ic",
		.of_match_table = oplus_protection_match,
		.pm = &oplus_charger_pm,
	},
	.probe = oplus_protection_probe,
	.remove = oplus_protection_remove,
	.shutdown = oplus_charger_shutdown,
};
module_i2c_driver(oplus_protection_driver);

MODULE_DESCRIPTION("OPPO Reno battery and connector protection");
MODULE_LICENSE("GPL");
