// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 Guangdong OPLUS Mobile Comm Corp., Ltd.
 *
 * OPPO Reno single-cell VOOC. The MCU uses a seven-bit GPIO request and
 * a three-bit AP response. Its firmware owns the gauge between requests.
 */
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/extcon.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pmic-voter.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "oplus_vooc.h"
#include "vooc_ic/oplus_vooc_fw.h"

#define VOOC_VOTER		"OPLUS_VOOC"
#define VOOC_PRESENT		0x52
#define VOOC_LOW_TEMP_FULL	0x53
#define VOOC_ABSENT		0x54
#define VOOC_FW_VERSION		0x56
#define VOOC_READ_GAUGE		0x58
#define VOOC_BAD_CONNECTION	0x59
#define VOOC_NORMAL_FULL	0x5a
#define VOOC_TEMP_OVER		0x5c
#define VOOC_BTB_OVER		0x5d
#define VOOC_ADAPTER_MODEL	0x5e

/* Two response bits plus the gauge ID bit on both 18097 MCUs. */
#define VOOC_NORMAL		2
#define VOOC_LIMIT_2A		1
#define VOOC_ACK		2
#define VOOC_STOP		3
#define VOOC_WATCHDOG		(25 * HZ)
#define VOOC_POLL		(5 * HZ)
#define FFC_DELAY		(4 * VOOC_POLL)
#define FFC_THRESHOLD_UV	4430000

enum vooc_state {
	VOOC_IDLE,
	VOOC_HANDSHAKE,
	VOOC_ACTIVE,
	VOOC_TAPER_WAIT,
	VOOC_TAPER_FIRST,
	VOOC_TAPER_SECOND,
};

enum vooc_payload {
	VOOC_COMMAND,
	VOOC_VERSION,
	VOOC_ADAPTER_VERSION,
	VOOC_MODEL,
};

enum vooc_cooling {
	VOOC_COOL_NONE,
	VOOC_COOL_LIMIT,
	VOOC_COOL_STOP,
};

struct oplus_vooc {
	struct vooc_mcu mcu;
	struct device *dev;
	struct gpio_desc *mux, *select, *reset, *clock, *data;
	struct iio_channel *charger_id, *usb_temp;
	struct extcon_dev *pd, *pmic, *eud;
	struct power_supply *usb, *batt, *gauge;
	struct i2c_client *short_ic;
	struct votable *role, *icl, *disable, *fcc, *fv;
	struct notifier_block psy_nb;
	struct thermal_cooling_device *cooling;
	unsigned long cooling_state;
	bool ffc_enabled;
	bool warm;
	struct delayed_work monitor;
	struct work_struct frame;
	struct mutex lock; /* Serialize IRQ work, role changes and shutdown. */
	enum vooc_state state;
	enum vooc_payload payload;
	unsigned long deadline;
	unsigned long next_sample;
	int irq;
	bool irq_armed;
	bool attempted;
	bool sink_vote;
	bool charging;
	bool shutdown;
	unsigned long session_end;
	u8 gauge_bit;
	u8 voltage_count;
	u8 current_count;
};

/* There is one shared gauge bus on this board. */
static DEFINE_MUTEX(vooc_bus_lock);
static bool mcu_owns_bus;
static struct task_struct *window_owner;

bool oplus_vooc_bus_get(void)
{
	mutex_lock(&vooc_bus_lock);
	if (mcu_owns_bus && window_owner != current) {
		mutex_unlock(&vooc_bus_lock);
		return false;
	}
	return true;
}

void oplus_vooc_bus_put(void)
{
	mutex_unlock(&vooc_bus_lock);
}

static void vooc_bus_set(bool owned, bool reading)
{
	mutex_lock(&vooc_bus_lock);
	mcu_owns_bus = owned;
	window_owner = reading ? current : NULL;
	mutex_unlock(&vooc_bus_lock);
}

static int vooc_read(struct power_supply *psy, enum power_supply_property prop)
{
	union power_supply_propval val;
	int ret;

	ret = power_supply_get_property(psy, prop, &val);
	return ret ? ret : val.intval;
}

/*
 * The original single-cell protocol has no setting below 2 A. SMB2's
 * normal-path FCC ceiling is not an adapter current request. Only thermal
 * mitigation or an explicit cooling request selects the reduced reply.
 */
static int vooc_current_reply(struct oplus_vooc *v)
{
	int level = vooc_read(v->batt, POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT);

	if (level < 0 || v->cooling_state == VOOC_COOL_STOP ||
	    get_effective_result(v->fcc) < 2000000 ||
	    get_effective_result(v->icl) < 1200000 ||
	    is_client_vote_enabled(v->disable, "THERMAL_DAEMON_VOTER") ||
	    is_client_vote_enabled(v->disable, "OPLUS_BATTERY"))
		return VOOC_STOP;
	if (v->cooling_state == VOOC_COOL_LIMIT || level ||
	    is_client_vote_enabled(v->fcc, "THERMAL_DAEMON_VOTER"))
		return VOOC_LIMIT_2A;

	return VOOC_NORMAL;
}

/* Only accept models that the 4.9 single-cell policy maps to VOOC. */
static bool vooc_adapter_supported(u8 id)
{
	switch (id) {
	case 0x00:
	case 0x11 ... 0x14:
	case 0x19:
	case 0x21:
	case 0x29:
	case 0x31 ... 0x36:
	case 0x41 ... 0x46:
	case 0x49 ... 0x4e:
	case 0x61 ... 0x66:
	case 0x69 ... 0x6e:
		return true;
	default:
		return false;
	}
}

static bool vooc_port_ready(struct oplus_vooc *v)
{
	int mode, uv;

	/* VOOC disables the parallel PMIC path itself while charging. */
	if (v->cooling_state == VOOC_COOL_STOP ||
	    is_client_vote_enabled(v->disable, "THERMAL_DAEMON_VOTER") ||
	    is_client_vote_enabled(v->disable, "OPLUS_BATTERY") ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT) != 1 ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_REAL_TYPE) !=
						POWER_SUPPLY_TYPE_USB_DCP ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_PD_ACTIVE) ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_PR_SWAP) ||
	    vooc_read(v->batt, POWER_SUPPLY_PROP_INPUT_SUSPEND) ||
	    extcon_get_state(v->pd, EXTCON_USB) ||
	    extcon_get_state(v->pd, EXTCON_USB_HOST) ||
	    extcon_get_state(v->pmic, EXTCON_USB) ||
	    extcon_get_state(v->pmic, EXTCON_USB_HOST) ||
	    extcon_get_state(v->eud, EXTCON_USB))
		return false;

	mode = vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_MODE);
	if (mode != POWER_SUPPLY_TYPEC_SOURCE_DEFAULT &&
	    mode != POWER_SUPPLY_TYPEC_SOURCE_MEDIUM &&
	    mode != POWER_SUPPLY_TYPEC_SOURCE_HIGH)
		return false;

	uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);
	if (uv < 3400000 || uv > 5800000)
		return false;

	if (iio_read_channel_processed(v->usb_temp, &uv) < 0 ||
	    uv <= 608000 || uv > 1779000)
		return false;

	return !v->sink_vote ||
		vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_POWER_ROLE) ==
						POWER_SUPPLY_TYPEC_PR_SINK;
}

static bool vooc_pack_ready(struct oplus_vooc *v, bool taper)
{
	int mode, fault, soc, temp, uv;

	if (vooc_read(v->batt, POWER_SUPPLY_PROP_PRESENT) != 1 ||
	    vooc_read(v->batt, POWER_SUPPLY_PROP_HEALTH) !=
						POWER_SUPPLY_HEALTH_GOOD ||
	    !is_client_vote_enabled(v->fcc, "OPLUS_BATTERY") ||
	    !is_client_vote_enabled(v->fv, "OPLUS_BATTERY") ||
	    is_client_vote_enabled(v->disable, "OPLUS_BATTERY"))
		return false;

	if (!oplus_vooc_bus_get())
		return false;
	mode = i2c_smbus_read_byte_data(v->short_ic, 0x03);
	fault = i2c_smbus_read_byte_data(v->short_ic, 0x08);
	oplus_vooc_bus_put();
	if (mode < 0 || !(mode & BIT(7)) || fault < 0 || (fault & 0xf0))
		return false;

	soc = vooc_read(v->gauge, POWER_SUPPLY_PROP_CAPACITY);
	temp = vooc_read(v->gauge, POWER_SUPPLY_PROP_TEMP);
	uv = vooc_read(v->gauge, POWER_SUPPLY_PROP_VOLTAGE_NOW);
	return soc >= 1 && soc <= (taper ? 100 : 85) &&
		temp >= 120 && temp < (taper ? 400 : 430) &&
		uv > 3300000 && uv < 4500000;
}

/*
 * SMB2's role-switch inhibitor forces UFP and blocks role swaps. Its
 * callback also runs after detach, when the USB setter rejects writes.
 * Only take ownership from DRP and always check the hardware readback.
 */
static int vooc_set_sink(struct oplus_vooc *v, bool enable)
{
	int ret, expected;

	if (enable) {
		ret = vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_POWER_ROLE);
		if (ret != POWER_SUPPLY_TYPEC_PR_DUAL ||
		    get_effective_result(v->role))
			return -EBUSY;
	}

	v->sink_vote = true;
	ret = vote(v->role, VOOC_VOTER, enable, 0);
	if (ret)
		return ret;

	expected = get_effective_result(v->role) ? POWER_SUPPLY_TYPEC_PR_SINK :
						  POWER_SUPPLY_TYPEC_PR_DUAL;
	if ((enable && expected != POWER_SUPPLY_TYPEC_PR_SINK) ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_POWER_ROLE) != expected)
		return -EIO;

	v->sink_vote = enable;
	return 0;
}

static irqreturn_t vooc_irq(int irq, void *data)
{
	struct oplus_vooc *v = data;

	schedule_work(&v->frame);
	return IRQ_HANDLED;
}

static int vooc_arm(struct oplus_vooc *v)
{
	int ret;

	ret = request_irq(v->irq, vooc_irq, IRQF_TRIGGER_RISING,
			  dev_name(v->dev), v);
	if (!ret)
		v->irq_armed = true;
	return ret;
}

static void vooc_disarm(struct oplus_vooc *v)
{
	if (v->irq_armed) {
		free_irq(v->irq, v);
		v->irq_armed = false;
	}
}

/* GPIO123 must be released from IRQ use before driving the reply. */
static void vooc_clock(struct oplus_vooc *v)
{
	gpiod_set_value_cansleep(v->clock, 0);
	usleep_range(1000, 1100);
	gpiod_set_value_cansleep(v->clock, 1);
	usleep_range(19000, 19100);
}

static int vooc_receive(struct oplus_vooc *v)
{
	int data = 0, bit, i;

	for (i = 0; i < 7; i++) {
		vooc_clock(v);
		bit = gpiod_get_value_cansleep(v->data);
		if (bit < 0)
			return bit;
		data = (data << 1) | bit;
		if (i == 2 && v->payload == VOOC_COMMAND && data != 5)
			return -EPROTO;
	}
	return data;
}

static int vooc_reply(struct oplus_vooc *v, int reply)
{
	int frame = (reply << 1) | v->gauge_bit;
	int ret, i;

	usleep_range(2000, 2100);
	ret = gpiod_direction_output(v->data, 0);
	if (ret)
		return ret;
	for (i = 2; i >= 0; i--) {
		gpiod_set_value_cansleep(v->data, !!(frame & BIT(i)));
		vooc_clock(v);
	}
	ret = gpiod_direction_input(v->data);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(v->clock, 0);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(v->clock, 1);
	usleep_range(25000, 25100);
	return 0;
}

static void vooc_release_vote(struct oplus_vooc *v, struct votable *votable)
{
	if (vote(votable, VOOC_VOTER, false, 0) && rerun_election(votable))
		dev_err(v->dev, "failed to restore charger vote\n");
}

static void vooc_release_path(struct oplus_vooc *v)
{
	int ret;

	vooc_disarm(v);
	gpiod_set_value_cansleep(v->select, 0);
	gpiod_set_value_cansleep(v->mux, 0);
	gpiod_set_value_cansleep(v->reset, 0);
	gpiod_set_value_cansleep(v->clock, 1);
	gpiod_direction_input(v->data);
	vooc_bus_set(false, false);
	if (v->sink_vote) {
		ret = vooc_set_sink(v, false);
		if (ret) {
			rerun_election(v->role);
			ret = vooc_set_sink(v, false);
			if (ret)
				dev_err_ratelimited(v->dev, "role restore: %d\n",
						    ret);
		}
	}
	vooc_release_vote(v, v->icl);
}

static void vooc_stop(struct oplus_vooc *v)
{
	vooc_release_path(v);
	if (v->state >= VOOC_TAPER_WAIT &&
	    oplus_set_ffc(v->short_ic, v->batt, false))
		dev_err(v->dev, "failed to restore battery profile\n");
	vooc_release_vote(v, v->fcc);
	vooc_release_vote(v, v->disable);
	v->state = VOOC_IDLE;
	v->charging = false;
	v->payload = VOOC_COMMAND;
	pm_relax(v->dev);
}

static int vooc_start(struct oplus_vooc *v)
{
	int ret, uv;

	if (v->mcu.update_failed)
		return -EIO;

	if (!vooc_port_ready(v) || !vooc_pack_ready(v, false) ||
	    get_effective_result(v->disable) ||
	    get_effective_result(v->icl) < 1200000 ||
	    get_effective_result(v->fcc) < 2000000)
		return -EAGAIN;

	v->attempted = true;
	v->session_end = jiffies + 36000 * HZ;
	pm_stay_awake(v->dev);
	ret = vooc_set_sink(v, true);
	if (ret)
		return ret;
	if (!vooc_port_ready(v))
		return -ENODEV;

	gpiod_set_value_cansleep(v->select, 1);
	usleep_range(20000, 22000);
	ret = iio_read_channel_processed(v->charger_id, &uv);
	if (ret < 0)
		return ret;
	/* 18097 charger-ID window from oplus_debug_info.c. */
	if (uv < 650000 || uv > 1250000 || !vooc_port_ready(v))
		return -ENODEV;

	ret = vooc_arm(v);
	if (ret)
		return ret;
	v->state = VOOC_HANDSHAKE;
	v->deadline = jiffies + VOOC_WATCHDOG;
	gpiod_set_value_cansleep(v->mux, 1);
	gpiod_set_value_cansleep(v->clock, 1);
	gpiod_set_value_cansleep(v->reset, 0);
	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(v->reset, 1);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(v->reset, 0);
	usleep_range(5000, 5100);
	return 0;
}

static int vooc_command(struct oplus_vooc *v, int cmd)
{
	enum vooc_payload payload = v->payload;
	int reply;

	v->payload = VOOC_COMMAND;
	switch (payload) {
	case VOOC_VERSION:
		v->payload = VOOC_ADAPTER_VERSION;
		return 1; /* Retain the installed firmware. */
	case VOOC_ADAPTER_VERSION:
		return 1;
	case VOOC_MODEL:
		return vooc_adapter_supported(cmd) ? VOOC_ACK : VOOC_STOP;
	default:
		break;
	}

	if (cmd == VOOC_PRESENT && v->state == VOOC_HANDSHAKE) {
		if (!vooc_pack_ready(v, false) || get_effective_result(v->disable) ||
		    vote(v->icl, VOOC_VOTER, true, 1200000))
			return VOOC_STOP;
		vooc_bus_set(true, false);
		v->state = VOOC_ACTIVE;
		v->deadline = jiffies + VOOC_WATCHDOG;
		return VOOC_ACK;
	}
	if (v->state != VOOC_ACTIVE)
		return VOOC_STOP;
	switch (cmd) {
	case VOOC_READ_GAUGE:
		vooc_bus_set(true, true);
		reply = vooc_pack_ready(v, false) ?
			vooc_current_reply(v) : VOOC_STOP;
		vooc_bus_set(true, false);
		if (reply == VOOC_STOP ||
		    vote(v->disable, VOOC_VOTER, true, 0))
			return VOOC_STOP;
		v->charging = true;
		v->deadline = jiffies + VOOC_WATCHDOG;
		return reply;
	case VOOC_ADAPTER_MODEL:
		v->payload = VOOC_MODEL;
		return VOOC_ACK;
	case VOOC_FW_VERSION:
		v->payload = VOOC_VERSION;
		return VOOC_ACK;
	case VOOC_NORMAL_FULL:
		if (!v->charging || !v->ffc_enabled)
			return VOOC_STOP;
		v->state = VOOC_TAPER_WAIT;
		v->next_sample = jiffies + FFC_DELAY;
		return VOOC_ACK;
	case VOOC_LOW_TEMP_FULL:
	case VOOC_ABSENT:
	case VOOC_BAD_CONNECTION:
	case VOOC_TEMP_OVER:
	case VOOC_BTB_OVER:
	default:
		return VOOC_STOP;
	}
}

static void vooc_frame_work(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(work, struct oplus_vooc, frame);
	int cmd, reply;

	mutex_lock(&v->lock);
	if (v->shutdown || !v->irq_armed)
		goto out;
	usleep_range(2000, 2100);
	if (gpiod_get_value_cansleep(v->data) != 1)
		goto out;

	vooc_disarm(v);
	cmd = vooc_receive(v);
	if (cmd < 0 || time_after_eq(jiffies, v->deadline) ||
	    !vooc_port_ready(v))
		goto stop;
	reply = vooc_command(v, cmd);
	if (vooc_reply(v, reply) || reply == VOOC_STOP)
		goto stop;
	if (v->state == VOOC_TAPER_WAIT) {
		vooc_release_path(v);
		if (v->sink_vote)
			goto stop;
	} else if (vooc_arm(v)) {
		goto stop;
	}
	goto out;
stop:
	vooc_stop(v);
out:
	mutex_unlock(&v->lock);
}

/*
 * FFC follows a normal-temperature completion, never a protocol error.
 * Change FV only while the normal PMIC path is held off at entry.
 */
static int vooc_ffc_poll(struct oplus_vooc *v)
{
	union power_supply_propval ua;
	bool warm;
	int uv, temp, target, exit_ua;

	if (!vooc_pack_ready(v, true) || v->cooling_state ||
	    vooc_read(v->batt, POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT) ||
	    is_client_vote_enabled(v->fcc, "THERMAL_DAEMON_VOTER"))
		return -ERANGE;
	if (time_before(jiffies, v->next_sample))
		return 0;
	v->next_sample = jiffies + VOOC_POLL;
	temp = vooc_read(v->gauge, POWER_SUPPLY_PROP_TEMP);
	if (temp < 120 || temp >= 400)
		return -ERANGE;
	warm = temp >= 350;
	if (v->state == VOOC_TAPER_WAIT) {
		if (vote(v->fcc, VOOC_VOTER, true, 1000000) ||
		    oplus_set_ffc(v->short_ic, v->batt, true))
			return -EIO;
		v->state = VOOC_TAPER_FIRST;
		v->voltage_count = 0;
		v->current_count = 0;
	} else {
		if (warm != v->warm)
			v->current_count = 0;
		uv = vooc_read(v->gauge, POWER_SUPPLY_PROP_VOLTAGE_NOW);
		if (get_effective_result(v->fv) != 4500000 ||
		    uv <= 0 || uv >= 4500000 ||
		    power_supply_get_property(v->gauge,
					      POWER_SUPPLY_PROP_CURRENT_NOW,
					      &ua))
			return -EIO;
		/* The BMS reports current into the battery as negative. */
		if (v->state == VOOC_TAPER_FIRST)
			exit_ua = warm ? 650000 : 600000;
		else
			exit_ua = warm ? 750000 : 650000;
		v->current_count = ua.intval > -exit_ua ?
					v->current_count + 1 : 0;
		if (v->current_count >= 2)
			return -ENODATA;
		v->voltage_count = uv >= FFC_THRESHOLD_UV ?
					v->voltage_count + 1 : 0;
		if (v->voltage_count >= 4) {
			if (v->state == VOOC_TAPER_SECOND)
				return -ENODATA;
			v->state = VOOC_TAPER_SECOND;
			v->voltage_count = 0;
			v->current_count = 0;
		}
	}

	v->warm = warm;
	target = v->state == VOOC_TAPER_FIRST ? 1000000 :
						 (warm ? 850000 : 750000);
	if (vote(v->fcc, VOOC_VOTER, true, target))
		return -EIO;
	return vote(v->disable, VOOC_VOTER, false, 0);
}

static void vooc_monitor(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(to_delayed_work(work),
					   struct oplus_vooc, monitor);
	unsigned long delay = VOOC_POLL;

	mutex_lock(&v->lock);
	if (v->shutdown)
		goto out;
	if (v->state == VOOC_IDLE) {
		if (v->sink_vote) {
			vooc_release_path(v);
		} else if (!vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT)) {
			v->attempted = false;
		} else if (!v->attempted) {
			if (vooc_start(v) && v->attempted)
				vooc_stop(v);
		}
	} else if (!vooc_port_ready(v) ||
		   time_after_eq(jiffies, v->session_end)) {
		vooc_stop(v);
		if (!vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT))
			v->attempted = false;
	} else if (v->state >= VOOC_TAPER_WAIT) {
		if (vooc_ffc_poll(v))
			vooc_stop(v);
	} else if (vooc_current_reply(v) == VOOC_STOP ||
		   time_after_eq(jiffies, v->deadline)) {
		vooc_stop(v);
	}

	if (v->state == VOOC_ACTIVE || v->state == VOOC_HANDSHAKE)
		delay = min(delay, v->deadline - jiffies);
	if (v->state != VOOC_IDLE || v->sink_vote ||
	    (!v->attempted && vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT) == 1))
		queue_delayed_work(system_wq, &v->monitor, delay);
out:
	mutex_unlock(&v->lock);
}

static int vooc_cooling_max(struct thermal_cooling_device *cdev,
			    unsigned long *state)
{
	*state = VOOC_COOL_STOP;
	return 0;
}

static int vooc_cooling_get(struct thermal_cooling_device *cdev,
			    unsigned long *state)
{
	struct oplus_vooc *v = cdev->devdata;

	*state = READ_ONCE(v->cooling_state);
	return 0;
}

static int vooc_cooling_set(struct thermal_cooling_device *cdev,
			    unsigned long state)
{
	struct oplus_vooc *v = cdev->devdata;

	if (state > VOOC_COOL_STOP)
		return -EINVAL;
	mutex_lock(&v->lock);
	if (!v->shutdown && state != v->cooling_state) {
		WRITE_ONCE(v->cooling_state, state);
		if (state == VOOC_COOL_STOP || (state && v->state >= VOOC_TAPER_WAIT))
			vooc_stop(v);
		mod_delayed_work(system_wq, &v->monitor, 0);
	}
	mutex_unlock(&v->lock);
	return 0;
}

static const struct thermal_cooling_device_ops vooc_cooling_ops = {
	.get_max_state = vooc_cooling_max,
	.get_cur_state = vooc_cooling_get,
	.set_cur_state = vooc_cooling_set,
};

static int vooc_notifier(struct notifier_block *nb, unsigned long event,
			 void *data)
{
	struct oplus_vooc *v = container_of(nb, struct oplus_vooc, psy_nb);

	if (event != PSY_EVENT_PROP_CHANGED || READ_ONCE(v->shutdown))
		return NOTIFY_DONE;
	if (data == v->usb || data == v->batt || data == v->gauge)
		mod_delayed_work(system_wq, &v->monitor, 0);
	return NOTIFY_OK;
}

static void vooc_put_psy(void *arg)
{
	power_supply_put(arg);
}

static struct power_supply *vooc_get_psy(struct device *dev, const char *name)
{
	struct power_supply *psy = power_supply_get_by_name(name);
	int ret;

	if (!psy)
		return ERR_PTR(-EPROBE_DEFER);
	ret = devm_add_action_or_reset(dev, vooc_put_psy, psy);
	if (ret)
		return ERR_PTR(ret);
	return psy;
}

static int vooc_get_supplies(struct oplus_vooc *v)
{
	struct device *dev = v->dev;
	struct device_node *np;
	union power_supply_propval model;
	int ret;

	v->usb = vooc_get_psy(dev, "usb");
	if (IS_ERR(v->usb))
		return PTR_ERR(v->usb);
	v->batt = vooc_get_psy(dev, "battery");
	if (IS_ERR(v->batt))
		return PTR_ERR(v->batt);
	v->gauge = devm_power_supply_get_by_phandle(dev, "fuel-gauge");
	if (IS_ERR(v->gauge))
		return PTR_ERR(v->gauge);
	if (!v->gauge)
		return -EPROBE_DEFER;
	ret = power_supply_get_property(v->gauge, POWER_SUPPLY_PROP_MODEL_NAME,
					&model);
	if (ret)
		return ret;
	if (!strcmp(model.strval, "BQ27411"))
		v->gauge_bit = 1;
	else if (strcmp(model.strval, "BQ27541") &&
		 strcmp(model.strval, "ZY0602"))
		return -ENODEV;

	if (!device_link_add(dev, v->usb->dev.parent,
			     DL_FLAG_AUTOREMOVE_CONSUMER) ||
	    !device_link_add(dev, v->gauge->dev.parent,
			     DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EPROBE_DEFER;

	np = of_parse_phandle(dev->of_node, "battery-protection", 0);
	if (!np)
		return -EINVAL;
	v->short_ic = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!v->short_ic)
		return -EPROBE_DEFER;
	if (!i2c_get_clientdata(v->short_ic)) {
		put_device(&v->short_ic->dev);
		return -EPROBE_DEFER;
	}
	if (!device_link_add(dev, &v->short_ic->dev,
			     DL_FLAG_AUTOREMOVE_CONSUMER))
		ret = -EPROBE_DEFER;
	put_device(&v->short_ic->dev);
	if (ret)
		return ret;

	v->role = find_votable("DISABLE_POWER_ROLE_SWITCH");
	v->icl = find_votable("USB_ICL");
	v->disable = find_votable("CHG_DISABLE");
	v->fcc = find_votable("FCC");
	v->fv = find_votable("FV");
	if (!v->role || !v->icl || !v->disable || !v->fcc || !v->fv)
		return -EPROBE_DEFER;
	return 0;
}

/* The switch is in normal mode with GPIO123 released and no VOOC IRQ. */
static void vooc_mcu_reset(struct oplus_vooc *v)
{
	gpiod_set_value_cansleep(v->reset, 0);
	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(v->reset, 1);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(v->reset, 0);
	usleep_range(5000, 5100);
}

static int vooc_mcu_service(struct oplus_vooc *v, bool update)
{
	int ret = -EBUSY;

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;

	mutex_lock(&v->lock);
	if (v->shutdown || v->state != VOOC_IDLE || v->irq_armed ||
	    v->sink_vote || vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT) ||
	    extcon_get_state(v->pmic, EXTCON_USB_HOST) ||
	    extcon_get_state(v->pd, EXTCON_USB_HOST))
		goto unlock;

	if (update && (!vooc_pack_ready(v, true) ||
		       vooc_read(v->gauge, POWER_SUPPLY_PROP_CAPACITY) < 50)) {
		ret = -ERANGE;
		goto unlock;
	}

	pm_stay_awake(v->dev);
	ret = vote(v->disable, "VOOC_MCU", true, 0);
	if (ret)
		goto release;

	vooc_bus_set(true, false);
	gpiod_set_value_cansleep(v->clock, 0);
	usleep_range(10000, 11000);
	vooc_mcu_reset(v);
	msleep(2500);
	gpiod_set_value_cansleep(v->clock, 1);
	ret = vooc_mcu_check(&v->mcu);
	if (!ret && update && v->mcu.status != VOOC_FW_MATCH) {
		/* A cable may have appeared during bootloader entry or read. */
		if (vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT))
			ret = -EBUSY;
		else
			ret = vooc_mcu_update(&v->mcu);
	}

	usleep_range(5000, 5100);
	vooc_mcu_reset(v);
	vooc_bus_set(false, false);
release:
	if (vote(v->disable, "VOOC_MCU", false, 0))
		rerun_election(v->disable);
	pm_relax(v->dev);
unlock:
	mutex_unlock(&v->lock);
	return ret;
}

static ssize_t mcu_type_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct oplus_vooc *v = dev_get_drvdata(dev);

	return scnprintf(buf, PAGE_SIZE, "%s\n", v->mcu.profile->name);
}
static DEVICE_ATTR_RO(mcu_type);

static ssize_t mcu_fw_version_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct oplus_vooc *v = dev_get_drvdata(dev);
	int version;

	mutex_lock(&v->lock);
	version = v->mcu.version;
	mutex_unlock(&v->lock);

	if (version < 0)
		return version;
	return scnprintf(buf, PAGE_SIZE, "0x%02x\n", version);
}
static DEVICE_ATTR_RO(mcu_fw_version);

static ssize_t mcu_fw_check_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	static const char * const names[] = {
		[VOOC_FW_UNCHECKED] = "unchecked",
		[VOOC_FW_MATCH] = "match",
		[VOOC_FW_MISMATCH] = "mismatch",
		[VOOC_FW_ERROR] = "error",
	};
	struct oplus_vooc *v = dev_get_drvdata(dev);
	enum vooc_fw_status status;

	mutex_lock(&v->lock);
	status = v->mcu.status;
	mutex_unlock(&v->lock);
	return scnprintf(buf, PAGE_SIZE, "%s\n", names[status]);
}

static ssize_t mcu_fw_check_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	int ret;

	if (!sysfs_streq(buf, "1"))
		return -EINVAL;

	ret = vooc_mcu_service(dev_get_drvdata(dev), false);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(mcu_fw_check);

static ssize_t mcu_fw_update_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct oplus_vooc *v = dev_get_drvdata(dev);
	int ret;

	if (!sysfs_streq(buf, v->mcu.profile->name))
		return -EINVAL;

	ret = vooc_mcu_service(v, true);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(mcu_fw_update);

static struct attribute *vooc_mcu_attrs[] = {
	&dev_attr_mcu_type.attr,
	&dev_attr_mcu_fw_version.attr,
	&dev_attr_mcu_fw_check.attr,
	&dev_attr_mcu_fw_update.attr,
	NULL,
};

static const struct attribute_group vooc_mcu_group = {
	.attrs = vooc_mcu_attrs,
};

static int oplus_vooc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct oplus_vooc *v;
	struct gpio_desc *id;
	int strap, ret;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	v->dev = dev;
	v->ffc_enabled = of_property_read_bool(dev->of_node, "oplus,ffc");
	v->mux = devm_gpiod_get(dev, "switch", GPIOD_OUT_LOW);
	if (IS_ERR(v->mux))
		return PTR_ERR(v->mux);
	v->select = devm_gpiod_get(dev, "charger-id", GPIOD_OUT_LOW);
	if (IS_ERR(v->select))
		return PTR_ERR(v->select);
	id = devm_gpiod_get(dev, "mcu-id", GPIOD_IN);
	if (IS_ERR(id))
		return PTR_ERR(id);
	usleep_range(10000, 11000);
	strap = gpiod_get_value_cansleep(id);
	if (strap < 0)
		return strap;

	v->charger_id = devm_iio_channel_get(dev, "charger-id");
	if (IS_ERR(v->charger_id))
		return PTR_ERR(v->charger_id);
	v->usb_temp = devm_iio_channel_get(dev, "usb-temp");
	if (IS_ERR(v->usb_temp))
		return PTR_ERR(v->usb_temp);
	v->pd = extcon_get_edev_by_phandle(dev, 0);
	if (IS_ERR(v->pd))
		return PTR_ERR(v->pd);
	v->pmic = extcon_get_edev_by_phandle(dev, 1);
	if (IS_ERR(v->pmic))
		return PTR_ERR(v->pmic);
	v->eud = extcon_get_edev_by_phandle(dev, 2);
	if (IS_ERR(v->eud))
		return PTR_ERR(v->eud);
	ret = vooc_get_supplies(v);
	if (ret)
		return ret;

	v->data = devm_gpiod_get(dev, "data", GPIOD_IN);
	if (IS_ERR(v->data))
		return PTR_ERR(v->data);
	v->irq = gpiod_to_irq(v->data);
	if (v->irq < 0)
		return v->irq;
	v->clock = devm_gpiod_get(dev, "clock", GPIOD_OUT_HIGH);
	if (IS_ERR(v->clock))
		return PTR_ERR(v->clock);
	v->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(v->reset))
		return PTR_ERR(v->reset);

	ret = vooc_mcu_init(dev, &v->mcu, v->short_ic->adapter, id, strap);
	if (ret)
		return ret;

	mutex_init(&v->lock);
	INIT_WORK(&v->frame, vooc_frame_work);
	INIT_DELAYED_WORK(&v->monitor, vooc_monitor);
	platform_set_drvdata(pdev, v);
	v->psy_nb.notifier_call = vooc_notifier;
	ret = device_init_wakeup(dev, true);
	if (ret)
		return ret;
	v->shutdown = true;
	ret = devm_device_add_group(dev, &vooc_mcu_group);
	if (ret)
		goto err_wakeup;
	v->cooling = thermal_of_cooling_device_register(dev->of_node,
					"vooc", v, &vooc_cooling_ops);
	if (IS_ERR(v->cooling)) {
		ret = PTR_ERR(v->cooling);
		goto err_wakeup;
	}
	ret = power_supply_reg_notifier(&v->psy_nb);
	if (ret) {
		thermal_cooling_device_unregister(v->cooling);
		goto err_wakeup;
	}
	WRITE_ONCE(v->shutdown, false);
	dev_info(dev, "%s VOOC MCU strap\n", v->mcu.profile->name);
	queue_delayed_work(system_wq, &v->monitor, VOOC_POLL);
	return 0;

err_wakeup:
	device_init_wakeup(dev, false);
	return ret;
}

static void oplus_vooc_shutdown(struct platform_device *pdev)
{
	struct oplus_vooc *v = platform_get_drvdata(pdev);

	mutex_lock(&v->lock);
	WRITE_ONCE(v->shutdown, true);
	vooc_stop(v);
	mutex_unlock(&v->lock);
	thermal_cooling_device_unregister(v->cooling);
	power_supply_unreg_notifier(&v->psy_nb);
	cancel_delayed_work_sync(&v->monitor);
	cancel_work_sync(&v->frame);
	device_init_wakeup(v->dev, false);
}

static int oplus_vooc_remove(struct platform_device *pdev)
{
	oplus_vooc_shutdown(pdev);
	return 0;
}

static const struct of_device_id oplus_vooc_match[] = {
	{ .compatible = "oplus,reno-vooc-switch" },
	{ }
};
MODULE_DEVICE_TABLE(of, oplus_vooc_match);

static struct platform_driver oplus_vooc_driver = {
	.probe = oplus_vooc_probe,
	.remove = oplus_vooc_remove,
	.shutdown = oplus_vooc_shutdown,
	.driver = {
		.name = "oplus-vooc-switch",
		.of_match_table = oplus_vooc_match,
	},
};
module_platform_driver(oplus_vooc_driver);

MODULE_DESCRIPTION("OPPO Reno single-cell VOOC and FFC");
MODULE_LICENSE("GPL");
