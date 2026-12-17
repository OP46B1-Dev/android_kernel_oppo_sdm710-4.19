// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2017-2019 Guangdong OPLUS Mobile Comm Corp., Ltd.
 *
 * OPPO Reno single-cell VOOC. The MCU uses a seven-bit GPIO request and
 * a three-bit AP response. Its firmware owns the gauge between requests.
 */
#include <drm/drm_panel.h>
#include <linux/capability.h>
#include <linux/delay.h>
#include <linux/extcon.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pmic-voter.h>
#include <linux/power_supply.h>
#include <linux/thermal.h>
#include <linux/usb/dwc3-msm.h>
#include <linux/workqueue.h>

#include "oplus_vooc.h"
#include "vooc_ic/oplus_vooc_fw.h"
#include "vooc_ic/oplus_stm.h"

#define VOOC_VOTER		"OPLUS_VOOC"
#define VOOC_PRESENT		0x52
#define VOOC_LOW_TEMP_FULL	0x53
#define VOOC_ABSENT		0x54
#define VOOC_FW_VERSION		0x56
#define VOOC_READ_GAUGE		0x58
#define VOOC_BAD_CONNECTION	0x59
#define VOOC_NORMAL_FULL	0x5a
#define VOOC_ADAPTER_UPDATE	0x5b
#define VOOC_TEMP_OVER		0x5c
#define VOOC_BTB_OVER		0x5d
#define VOOC_ADAPTER_MODEL	0x5e

/* Two response bits plus the gauge ID bit on both 18097 MCUs. */
#define VOOC_NORMAL		2
#define VOOC_LIMIT_2A		1
#define VOOC_ACK		2
#define VOOC_STOP		3
#define VOOC_UNPLUG_DELAY	(3 * HZ)
#define FFC_WAIT_COUNTS		4
#define FFC_THRESHOLD_UV	4430000

enum vooc_state {
	VOOC_IDLE,
	VOOC_HANDSHAKE,
	VOOC_ACTIVE,
	VOOC_DUMMY,
	VOOC_BTB,
	VOOC_UPDATING,
	VOOC_TAPER_WAIT,
	VOOC_TAPER_FIRST,
	VOOC_TAPER_SECOND,
};

enum ffc_temp {
	FFC_NORMAL,
	FFC_WARM,
	FFC_HIGH,
	FFC_LOW,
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
	struct device *dwc3;
	struct gpio_desc *mux, *select, *reset, *clock, *data;
	struct pinctrl *pinctrl;
	struct pinctrl_state *clock_low, *clock_high, *data_in, *data_out;
	struct iio_channel *charger_id, *usb_temp;
	struct extcon_dev *pd, *pmic, *eud;
	struct power_supply *usb, *batt, *gauge;
	struct i2c_client *short_ic;
	struct votable *role, *disable, *fcc;
	struct votable *hvdcp_disable;
	struct notifier_block psy_nb, panel_nb;
	struct drm_panel *panel;
	struct thermal_cooling_device *cooling;
	unsigned long cooling_state;
	bool ffc_enabled;
	enum ffc_temp ffc_temp;
	struct delayed_work adapter_work;
	struct delayed_work factory_work;
	struct delayed_work monitor;
	struct work_struct frame;
	struct mutex lock; /* Serialize IRQ work, role changes and shutdown. */
	enum vooc_state state;
	enum vooc_payload payload;
	unsigned long deadline;
	int irq;
	bool irq_armed;
	bool id_valid;
	bool allow_real;
	bool dummy;
	bool to_normal;
	bool to_warm;
	bool update_mcu;
	bool updated;
	bool sink_vote;
	bool gauge_ack;
	bool retry_disable;
	bool direct;
	struct oplus_pack pack;
	bool shutdown;
	u8 gauge_bit;
	u8 voltage_count;
	u8 current_count[2];
	u8 temp_count[4];
	u8 wait_count;
	bool taper_allowed;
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

	if (level < 0 || v->cooling_state == VOOC_COOL_STOP)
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

/* A returning DCP can trigger discovery resets during handover and FFC. */
static bool vooc_port_taken(struct oplus_vooc *v, bool taper)
{
	return vooc_read(v->usb, POWER_SUPPLY_PROP_PD_ACTIVE) ||
		vooc_read(v->usb, POWER_SUPPLY_PROP_PR_SWAP) ||
		(!taper && vooc_read(v->usb, POWER_SUPPLY_PROP_PD_IN_HARD_RESET)) ||
		extcon_get_state(v->pd, EXTCON_USB) ||
		extcon_get_state(v->pd, EXTCON_USB_HOST) ||
		extcon_get_state(v->pmic, EXTCON_USB) ||
		extcon_get_state(v->pmic, EXTCON_USB_HOST) ||
		extcon_get_state(v->eud, EXTCON_USB);
}

static bool vooc_vbus_present(struct oplus_vooc *v)
{
	int uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);

	return uv > 2000000 && uv <= 5800000;
}

static bool vooc_port_ready(struct oplus_vooc *v, int present)
{
	int mode, uv;

	/* VOOC itself holds CHG_DISABLE while the MCU charges the pack. */
	if (v->cooling_state == VOOC_COOL_STOP ||
	    is_client_vote_enabled(v->disable, "THERMAL_DAEMON_VOTER") ||
	    is_client_vote_enabled(v->disable, "OPLUS_BATTERY") ||
	    is_client_vote_enabled(v->disable, "OPLUS_FULL") ||
	    vooc_read(v->batt, POWER_SUPPLY_PROP_INPUT_SUSPEND) ||
	    vooc_port_taken(v, false))
		return false;
	if (v->sink_vote &&
	    vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_POWER_ROLE) !=
						POWER_SUPPLY_TYPEC_PR_SINK)
		return false;

	if (v->usb_temp &&
	    (iio_read_channel_processed(v->usb_temp, &uv) < 0 ||
	     uv <= 608000 || uv > 1779000))
		return false;

	/* USBIN_PLUGIN can fall ahead of the MCU's completion frame. */
	if (!present && v->state == VOOC_ACTIVE)
		return vooc_vbus_present(v);

	/* Wait for PD discovery to rule out a host, even with QC disabled. */
	if (present != 1 ||
	    get_client_vote(v->hvdcp_disable, "PD_INACTIVE_VOTER") ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_REAL_TYPE) !=
						POWER_SUPPLY_TYPE_USB_DCP)
		return false;
	mode = vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_MODE);
	if (mode != POWER_SUPPLY_TYPEC_SOURCE_DEFAULT &&
	    mode != POWER_SUPPLY_TYPEC_SOURCE_HIGH)
		return false;
	uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);
	return uv >= 3400000 && uv <= 5800000;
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
	if (enable) {
		ret = dwc3_msm_block_host(v->dwc3, true);
		if (ret)
			return ret;
	}
	ret = vote(v->role, VOOC_VOTER, enable, 0);
	if (ret)
		return ret;

	expected = get_effective_result(v->role) ? POWER_SUPPLY_TYPEC_PR_SINK :
						  POWER_SUPPLY_TYPEC_PR_DUAL;
	if ((enable && expected != POWER_SUPPLY_TYPEC_PR_SINK) ||
	    vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_POWER_ROLE) != expected)
		return -EIO;

	if (!enable)
		dwc3_msm_block_host(v->dwc3, false);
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

	if (v->irq_armed)
		return 0;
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

/* Bias the clock before each edge, including MCU bootloader entry. */
static int vooc_set_clock(struct oplus_vooc *v, bool high)
{
	int ret;

	ret = pinctrl_select_state(v->pinctrl, high ? v->clock_high :
						     v->clock_low);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(v->clock, high);
	return 0;
}

static int vooc_clock(struct oplus_vooc *v, unsigned int low_us,
		      unsigned int high_us)
{
	int ret;

	ret = vooc_set_clock(v, false);
	if (ret)
		return ret;
	usleep_range(low_us, low_us + 100);
	ret = vooc_set_clock(v, true);
	if (ret)
		return ret;
	usleep_range(high_us, high_us + 100);
	return 0;
}

static int vooc_data_input(struct oplus_vooc *v)
{
	int ret;

	ret = gpiod_direction_input(v->data);
	if (ret)
		return ret;
	return pinctrl_select_state(v->pinctrl, v->data_in);
}

static int vooc_receive(struct oplus_vooc *v)
{
	int data = 0, bit, i, ret;

	for (i = 0; i < 7; i++) {
		ret = vooc_clock(v, 1000, 19000);
		if (ret)
			return ret;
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

	/* The stock msleep(2) waits one to two ticks at HZ=100. */
	usleep_range(10000, 20000);
	/* GPIO123 must be released from IRQ use before driving the reply. */
	ret = pinctrl_select_state(v->pinctrl, v->data_out);
	if (ret)
		return ret;
	ret = gpiod_direction_output(v->data, 0);
	if (ret)
		return ret;
	for (i = 2; i >= 0; i--) {
		gpiod_set_value_cansleep(v->data, !!(frame & BIT(i)));
		ret = vooc_clock(v, 1000, 19000);
		if (ret)
			return ret;
	}
	ret = vooc_data_input(v);
	if (ret)
		return ret;
	return vooc_clock(v, 10000, 25000);
}

static void vooc_release_vote(struct oplus_vooc *v, struct votable *votable)
{
	if (vote(votable, VOOC_VOTER, false, 0) && rerun_election(votable))
		dev_err(v->dev, "failed to restore charger vote\n");
}

/* A failed callback can leave CHG_DISABLE with a cached, unapplied vote. */
static int vooc_disable_pmic(struct oplus_vooc *v, bool disable)
{
	int ret = vote(v->disable, VOOC_VOTER, disable, 0);

	if ((ret || v->retry_disable) &&
	    get_client_vote(v->disable, VOOC_VOTER) == disable)
		ret = rerun_election(v->disable);
	v->retry_disable = ret != 0;
	if (ret)
		dev_err_ratelimited(v->dev, "CHG_DISABLE=%d failed: %d\n",
				    disable, ret);
	return ret;
}

static void vooc_set_direct(struct oplus_vooc *v, bool direct)
{
	if (v->direct == direct)
		return;

	v->direct = direct;
	oplus_gauge_set_direct(v->gauge, direct);
	dev_info(v->dev, "direct charging %s\n", direct ? "on" : "off");
	power_supply_changed(v->gauge);
	power_supply_changed(v->usb);
}

static void vooc_switch_normal(struct oplus_vooc *v)
{
	gpiod_set_value_cansleep(v->select, 0);
	gpiod_set_value_cansleep(v->mux, 0);
}

static void vooc_release_sink(struct oplus_vooc *v)
{
	int ret;

	ret = vooc_set_sink(v, false);
	if (ret) {
		rerun_election(v->role);
		ret = vooc_set_sink(v, false);
		if (ret)
			dev_err_ratelimited(v->dev, "role restore: %d\n", ret);
	}
}

static void vooc_release_path(struct oplus_vooc *v)
{
	vooc_disarm(v);
	vooc_set_direct(v, false);
	vooc_switch_normal(v);
	gpiod_set_value_cansleep(v->reset, 0);
	vooc_set_clock(v, true);
	vooc_data_input(v);
	vooc_bus_set(false, false);
}

static void vooc_stop(struct oplus_vooc *v)
{
	v->update_mcu = false;
	if (v->state < VOOC_TAPER_WAIT)
		vooc_release_path(v);
	if (v->state >= VOOC_TAPER_FIRST &&
	    oplus_set_ffc(v->short_ic, v->batt, false))
		dev_err(v->dev, "failed to restore battery profile\n");
	vooc_release_vote(v, v->fcc);
	vooc_disable_pmic(v, false);
	v->state = VOOC_IDLE;
	oplus_smb2_set_vooc_session(v->batt, false);
	v->gauge_ack = false;
	v->payload = VOOC_COMMAND;
	pm_relax(v->dev);
}

static void vooc_mcu_reset(struct oplus_vooc *v)
{
	vooc_mcu_reset_line(&v->mcu);
}

static void vooc_watchdog(struct oplus_vooc *v)
{
	v->deadline = jiffies + VOOC_WATCHDOG;
	mod_delayed_work(system_wq, &v->monitor, VOOC_WATCHDOG);
}

static void vooc_start(struct oplus_vooc *v, int present)
{
	int ret, uv;

	if (v->retry_disable || v->to_normal ||
	    (!v->allow_real && (v->dummy || v->to_warm)))
		return;
	if (!vooc_port_ready(v, present) || get_effective_result(v->disable) ||
	    vooc_current_reply(v) == VOOC_STOP)
		return;

	pm_stay_awake(v->dev);
	/* Hold UFP from charger identification through any adapter reset. */
	if (!v->sink_vote) {
		ret = vooc_set_sink(v, true);
		if (ret)
			goto fail;
	}

	oplus_smb2_set_vooc_session(v->batt, true);
	gpiod_set_value_cansleep(v->select, 1);
	if (!v->id_valid) {
		usleep_range(20000, 22000);
		ret = iio_read_channel_processed(v->charger_id, &uv);
		if (ret < 0)
			goto fail;
		v->id_valid = true;
		dev_info(v->dev, "charger ID %d uV\n", uv);
	}

	ret = vooc_arm(v);
	if (ret)
		goto fail;
	if (!vooc_port_ready(v, vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT))) {
		ret = -ENODEV;
		goto fail;
	}
	gpiod_set_value_cansleep(v->mux, 1);
	ret = vooc_set_clock(v, true);
	if (ret)
		goto fail;
	vooc_mcu_reset(v);
	v->state = VOOC_HANDSHAKE;
	vooc_watchdog(v);
	return;

fail:
	dev_info(v->dev, "handshake setup failed: %d\n", ret);
	v->id_valid = false;
	vooc_stop(v);
	if (v->sink_vote)
		vooc_release_sink(v);
}

static int vooc_command(struct oplus_vooc *v, int cmd)
{
	enum vooc_payload payload = v->payload;
	int reply;

	v->payload = VOOC_COMMAND;
	switch (payload) {
	case VOOC_VERSION:
		if (vooc_mcu_needs_update(&v->mcu, cmd)) {
			v->update_mcu = true;
			return VOOC_ACK;
		}
		v->payload = VOOC_ADAPTER_VERSION;
		return 1;
	case VOOC_ADAPTER_VERSION:
		/* The vendor only updates an adapter on an explicit 0x5b. */
		vooc_watchdog(v);
		return 1;
	case VOOC_MODEL:
		return vooc_adapter_supported(cmd) ? VOOC_ACK : VOOC_STOP;
	default:
		break;
	}

	switch (cmd) {
	case VOOC_PRESENT:
		v->to_warm = false;
		v->gauge_ack = false;
		v->dummy = !v->allow_real;
		vooc_set_direct(v, false);
		if (v->dummy) {
			vooc_bus_set(false, false);
			vooc_switch_normal(v);
			vooc_disable_pmic(v, false);
			oplus_smb2_set_vooc_session(v->batt, false);
			v->state = VOOC_DUMMY;
		} else {
			vooc_bus_set(true, false);
			v->state = VOOC_ACTIVE;
		}
		vooc_watchdog(v);
		if (v->updated) {
			v->updated = false;
			return 1;
		}
		return VOOC_ACK;
	case VOOC_READ_GAUGE:
		if (v->state != VOOC_ACTIVE)
			return VOOC_STOP;
		vooc_bus_set(true, true);
		reply = oplus_protection_sample(v->short_ic, &v->pack) ?
			VOOC_STOP : vooc_current_reply(v);
		vooc_bus_set(true, false);
		if (reply == VOOC_STOP ||
		    (!v->gauge_ack && vooc_disable_pmic(v, true)))
			return VOOC_STOP;
		vooc_watchdog(v);
		return reply;
	case VOOC_ADAPTER_MODEL:
		v->payload = VOOC_MODEL;
		return VOOC_ACK;
	case VOOC_FW_VERSION:
		v->payload = VOOC_VERSION;
		return VOOC_ACK;
	case VOOC_ADAPTER_UPDATE:
		v->state = VOOC_UPDATING;
		oplus_smb2_set_vooc_session(v->batt, true);
		return VOOC_ACK;
	default:
		return -EPROTO;
	}
}

/* The adapter can already be dropping VBUS as it sends its last frame. */
static bool vooc_finish(struct oplus_vooc *v, int cmd)
{
	int uv;

	switch (cmd) {
	case VOOC_BTB_OVER:
		/* Keep the MCU connected to receive its recovery/absent frame. */
		v->state = VOOC_BTB;
		oplus_smb2_set_vooc_session(v->batt, true);
		v->dummy = false;
		v->to_normal = false;
		v->to_warm = false;
		vooc_set_direct(v, false);
		vooc_disable_pmic(v, true);
		vooc_watchdog(v);
		if (vooc_reply(v, VOOC_ACK) || vooc_arm(v))
			vooc_stop(v);
		return true;
	case VOOC_ABSENT:
	case VOOC_LOW_TEMP_FULL:
	case VOOC_BAD_CONNECTION:
	case VOOC_TEMP_OVER:
	case VOOC_NORMAL_FULL:
		break;
	default:
		return false;
	}

	dev_info(v->dev, "MCU exit %#x, gauge=%d direct=%d\n", cmd,
		 v->gauge_ack, v->direct);
	vooc_switch_normal(v);
	if (vooc_reply(v, VOOC_ACK)) {
		vooc_stop(v);
		return true;
	}
	if (cmd == VOOC_ABSENT) {
		uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);
		if (!v->dummy || (uv >= 0 && uv < 2000000)) {
			v->dummy = false;
			v->id_valid = false;
		}
		v->to_normal = false;
		v->to_warm = false;
		vooc_stop(v);
		mod_delayed_work(system_wq, &v->monitor, 0);
		return true;
	}

	usleep_range(350000, 350100);
	vooc_release_path(v);
	v->to_normal = cmd == VOOC_NORMAL_FULL || cmd == VOOC_BAD_CONNECTION;
	v->to_warm = cmd == VOOC_TEMP_OVER;
	v->state = VOOC_TAPER_WAIT;
	v->taper_allowed = v->to_normal || v->to_warm;
	oplus_smb2_set_vooc_session(v->batt, v->taper_allowed);
	v->wait_count = 0;
	v->deadline = jiffies + VOOC_UNPLUG_DELAY;
	mod_delayed_work(system_wq, &v->monitor, VOOC_UNPLUG_DELAY);
	return true;
}

static void vooc_frame_work(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(work, struct oplus_vooc, frame);
	bool gauge_request;
	int cmd, reply;

	mutex_lock(&v->lock);
	if (v->shutdown || !v->irq_armed)
		goto out;
	usleep_range(2000, 2100);
	if (gpiod_get_value_cansleep(v->data) != 1)
		goto out;

	vooc_disarm(v);
	cmd = vooc_receive(v);
	if (v->payload == VOOC_COMMAND && vooc_finish(v, cmd))
		goto out;
	if (cmd < 0 || v->state == VOOC_IDLE ||
	    time_after_eq(jiffies, v->deadline) ||
	    !vooc_port_ready(v, vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT)))
		goto stop;
	gauge_request = v->payload == VOOC_COMMAND && cmd == VOOC_READ_GAUGE;
	reply = vooc_command(v, cmd);
	if (reply < 0) {
		vooc_switch_normal(v);
		vooc_mcu_reset(v);
		msleep(100);
		goto stop;
	}
	if (vooc_reply(v, reply) || reply == VOOC_STOP)
		goto stop;

	if (gauge_request) {
		/* The first sample can include current from the PMIC. */
		if (!v->gauge_ack)
			dev_info(v->dev, "first 0x58 reply %d, %d uV %d uA\n",
				 reply, v->pack.uv, v->pack.ua);
		vooc_set_direct(v, v->gauge_ack && v->pack.ua < 0);
		v->gauge_ack = true;
	}
	if (v->state == VOOC_UPDATING) {
		vooc_set_direct(v, false);
		vooc_bus_set(false, false);
		mod_delayed_work(system_wq, &v->adapter_work, msecs_to_jiffies(1400));
		goto out;
	}
	if (v->update_mcu) {
		v->update_mcu = false;
		vooc_bus_set(true, false);
		msleep(500);
		if (vooc_mcu_update(&v->mcu))
			goto stop;
		v->updated = true;
		vooc_watchdog(v);
	}
	if (vooc_arm(v))
		goto stop;
	goto out;
stop:
	dev_info(v->dev, "ending handshake or charge on frame %#x\n", cmd);
	vooc_stop(v);
	mod_delayed_work(system_wq, &v->monitor, 0);
out:
	mutex_unlock(&v->lock);
}

static void vooc_ffc_temperature(struct oplus_vooc *v)
{
	int temp = v->pack.temp;
	enum ffc_temp band = temp >= 400 ? FFC_HIGH :
			     temp >= 350 ? FFC_WARM :
			     temp >= 120 ? FFC_NORMAL : FFC_LOW;

	if (++v->temp_count[band] == 2) {
		v->ffc_temp = band;
		memset(v->temp_count, 0, sizeof(v->temp_count));
	}
}

/* Called exactly once per eligible policy tick, including the fourth check. */
static int vooc_ffc_poll(struct oplus_vooc *v)
{
	int exit_ua, target;
	bool warm = v->ffc_temp == FFC_WARM;

	if (v->cooling_state ||
	    vooc_read(v->batt, POWER_SUPPLY_PROP_CHARGE_CONTROL_LIMIT) ||
	    is_client_vote_enabled(v->fcc, "THERMAL_DAEMON_VOTER"))
		return -ERANGE;

	if (v->state == VOOC_TAPER_WAIT && ++v->wait_count < FFC_WAIT_COUNTS)
		return 0;
	if (v->ffc_temp == FFC_LOW || v->ffc_temp == FFC_HIGH)
		return -ERANGE;
	if (v->state == VOOC_TAPER_WAIT) {
		if (!v->ffc_enabled ||
		    vooc_read(v->batt, POWER_SUPPLY_PROP_CHARGING_ENABLED) ||
		    vote(v->fcc, VOOC_VOTER, true, 1000000) ||
		    oplus_set_ffc(v->short_ic, v->batt, true))
			return -EIO;
		v->state = VOOC_TAPER_FIRST;
		v->voltage_count = 0;
		memset(v->current_count, 0, sizeof(v->current_count));
		dev_info(v->dev, "SMB2 FFC1, 1000 mA\n");
		if (vooc_disable_pmic(v, false))
			return -EIO;
		oplus_smb2_set_vooc_session(v->batt, false);
		oplus_smb2_aicl(v->batt, v->pack.uv, 0);
	}

	/* Stock counts voltage hits across dips, before testing current. */
	if (v->pack.uv >= FFC_THRESHOLD_UV && ++v->voltage_count == 4) {
		if (v->state == VOOC_TAPER_SECOND)
			return -ENODATA;
		v->state = VOOC_TAPER_SECOND;
		v->voltage_count = 0;
		target = v->pack.temp >= 350 ? 850000 : 750000;
		dev_info(v->dev, "SMB2 FFC2, %d mA\n", target / 1000);
		return vote(v->fcc, VOOC_VOTER, true, target);
	}

	if (v->state == VOOC_TAPER_FIRST)
		exit_ua = warm ? 650000 : 600000;
	else
		exit_ua = warm ? 750000 : 650000;
	if (v->pack.ua <= -exit_ua)
		v->current_count[warm] = 0;
	else if (++v->current_count[warm] == 2)
		return -ENODATA;
	return 0;
}

static bool vooc_detached(struct oplus_vooc *v)
{
	int uv;

	if (vooc_read(v->usb, POWER_SUPPLY_PROP_TYPEC_MODE) !=
	    POWER_SUPPLY_TYPEC_NONE)
		return false;
	uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);
	return uv >= 0 && uv < 2000000;
}

static bool vooc_port_lost(struct oplus_vooc *v, int present)
{
	bool waiting = v->state == VOOC_TAPER_WAIT;

	/* The delayed VBUS check owns detach while the adapter restarts. */
	return vooc_port_taken(v, v->state >= VOOC_TAPER_WAIT) ||
		(!waiting && !present && vooc_detached(v));
}

static void vooc_unplug(struct oplus_vooc *v)
{
	if (v->state != VOOC_IDLE || v->irq_armed)
		vooc_stop(v);
	v->id_valid = false;
	v->dummy = false;
	v->to_normal = false;
	v->to_warm = false;
	v->ffc_temp = FFC_NORMAL;
	memset(v->temp_count, 0, sizeof(v->temp_count));
	if (v->sink_vote)
		vooc_release_sink(v);
}

/* Only port changes, the 3 s VBUS check and the watchdog run out of band. */
static void vooc_monitor(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(to_delayed_work(work),
					   struct oplus_vooc, monitor);
	int present;

	mutex_lock(&v->lock);
	if (v->shutdown || v->state == VOOC_UPDATING)
		goto out;

	present = vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT);
	if (v->sink_vote && vooc_port_lost(v, present)) {
		vooc_unplug(v);
		goto out;
	}
	if (v->state == VOOC_IDLE) {
		if (v->retry_disable)
			vooc_disable_pmic(v, false);
		goto out;
	}
	if (v->state > VOOC_TAPER_WAIT)
		goto out;
	if (time_before(jiffies, v->deadline)) {
		mod_delayed_work(system_wq, &v->monitor, v->deadline - jiffies);
		goto out;
	}
	if (v->state == VOOC_TAPER_WAIT) {
		int uv = vooc_read(v->usb, POWER_SUPPLY_PROP_VOLTAGE_NOW);

		dev_dbg(v->dev, "handover VBUS %d uV, PD reset %d\n", uv,
			vooc_read(v->usb, POWER_SUPPLY_PROP_PD_IN_HARD_RESET));
		if (uv >= 0 && uv < 2000000)
			vooc_unplug(v);
		else if (!v->taper_allowed)
			vooc_stop(v);
	} else {
		dev_info(v->dev, "MCU watchdog expired\n");
		v->id_valid = false;
		v->to_warm = false;
		vooc_stop(v);
	}
out:
	mutex_unlock(&v->lock);
}

void oplus_vooc_tick(struct oplus_vooc *v, const struct oplus_pack *pack,
		     int ui_soc, bool connected, bool allowed)
{
	int present;

	mutex_lock(&v->lock);
	if (v->shutdown || v->state == VOOC_UPDATING)
		goto out;

	present = vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT);
	if (vooc_port_lost(v, present)) {
		vooc_unplug(v);
		goto out;
	}
	if (!connected) {
		if (v->state != VOOC_TAPER_WAIT || time_after_eq(jiffies, v->deadline))
			vooc_unplug(v);
		goto out;
	}
	if (!allowed) {
		if (v->state != VOOC_IDLE)
			vooc_stop(v);
		goto out;
	}

	v->pack = *pack;
	vooc_ffc_temperature(v);
	v->allow_real = ui_soc >= 1 && ui_soc <= 85 &&
			pack->temp >= 120 && pack->temp <= 430;
	if (v->state == VOOC_DUMMY && v->allow_real)
		vooc_stop(v);

	if (v->state >= VOOC_TAPER_WAIT) {
		if (!v->taper_allowed)
			goto out;
		/* FFC runs on SMB2 after admission. PD discovery may restart. */
		if ((v->state == VOOC_TAPER_WAIT &&
		     v->wait_count >= FFC_WAIT_COUNTS - 1 &&
		     !vooc_port_ready(v, present)) || vooc_ffc_poll(v))
			vooc_stop(v);
	} else if (v->state == VOOC_IDLE) {
		vooc_start(v, present);
	} else if (v->state != VOOC_BTB && !vooc_port_ready(v, present)) {
		vooc_stop(v);
	}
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

static int vooc_link_usb(struct oplus_vooc *v)
{
	struct platform_device *pdev;
	struct device_node *np;
	int ret = -EPROBE_DEFER;

	np = of_parse_phandle(v->dev->of_node, "usb-controller", 0);
	if (!np || !of_device_is_compatible(np, "qcom,dwc-usb3-msm")) {
		of_node_put(np);
		return -EINVAL;
	}
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return -EPROBE_DEFER;

	device_lock(&pdev->dev);
	if (device_is_bound(&pdev->dev) &&
	    device_link_add(v->dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		v->dwc3 = &pdev->dev;
		ret = 0;
	}
	device_unlock(&pdev->dev);
	put_device(&pdev->dev);
	return ret;
}

static int vooc_get_supplies(struct oplus_vooc *v)
{
	struct device *dev = v->dev;
	struct device_node *np;
	union power_supply_propval model;
	int ret;

	ret = vooc_link_usb(v);
	if (ret)
		return ret;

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
	v->disable = find_votable("CHG_DISABLE");
	v->fcc = find_votable("FCC");
	v->hvdcp_disable = find_votable("HVDCP_DISABLE_INDIRECT");
	if (!v->role || !v->disable || !v->fcc || !v->hvdcp_disable)
		return -EPROBE_DEFER;
	return 0;
}

static int vooc_mcu_service(struct oplus_vooc *v, bool update)
{
	bool charger = vooc_mcu_charger_mode();
	int ret;

	if (update && !vooc_mcu_factory_mode()) {
		ret = vooc_mcu_load(&v->mcu);
		if (ret)
			return ret;
	}

	mutex_lock(&v->lock);
	if (v->shutdown || v->state != VOOC_IDLE || v->sink_vote ||
	    extcon_get_state(v->pmic, EXTCON_USB_HOST) ||
	    extcon_get_state(v->pd, EXTCON_USB_HOST)) {
		ret = -EBUSY;
		goto unlock;
	}

	pm_stay_awake(v->dev);
	ret = vote(v->disable, "VOOC_MCU", true, 0);
	if (ret)
		goto release;

	vooc_bus_set(true, false);
	if (charger && update) {
		ret = vooc_mcu_update(&v->mcu);
		goto release_bus;
	}
	ret = vooc_set_clock(v, false);
	if (ret)
		goto release_bus;
	usleep_range(10000, 11000);
	vooc_mcu_reset(v);
	msleep(2500);
	ret = vooc_set_clock(v, true);
	if (ret)
		gpiod_set_value_cansleep(v->clock, 1);
	else
		ret = vooc_mcu_check(&v->mcu);
	if (!ret && update && v->mcu.status != VOOC_FW_MATCH)
		ret = vooc_mcu_update(&v->mcu);

	usleep_range(5000, 5100);
	vooc_mcu_reset(v);
release_bus:
	vooc_bus_set(false, false);
release:
	if (vote(v->disable, "VOOC_MCU", false, 0))
		rerun_election(v->disable);
	pm_relax(v->dev);
unlock:
	mutex_unlock(&v->lock);
	return ret;
}

static void vooc_factory_work(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(to_delayed_work(work),
					   struct oplus_vooc, factory_work);
	int ret;

	ret = vooc_mcu_service(v, true);
	if (ret)
		dev_warn(v->dev, "MCU recovery failed: %d\n", ret);
}

static void vooc_adapter_work(struct work_struct *work)
{
	struct oplus_vooc *v = container_of(to_delayed_work(work),
					   struct oplus_vooc, adapter_work);
	int ret;

	mutex_lock(&v->lock);
	if (v->shutdown || v->state != VOOC_UPDATING) {
		mutex_unlock(&v->lock);
		return;
	}

	/* 0x5b transfers the clock and data pins to the adapter UART. */
	ret = vooc_set_clock(v, true);
	if (!ret)
		ret = vooc_data_input(v);
	if (!ret && vooc_port_ready(v, vooc_read(v->usb, POWER_SUPPLY_PROP_PRESENT)))
		ret = vooc_adapter_update(v->clock, v->data);
	else if (!ret)
		ret = -ENODEV;
	vooc_stop(v);
	/* Hand GPIO123 back to the MCU before pulsing reset. */
	if (ret != -ENODEV && vooc_arm(v))
		dev_warn(v->dev, "cannot restore MCU interrupt\n");
	vooc_mcu_reset(v);
	mutex_unlock(&v->lock);
	if (!ret)
		msleep(2000);
	else
		dev_warn(v->dev, "adapter update failed: %d\n", ret);
	power_supply_changed(v->batt);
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

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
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

	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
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

static int vooc_panel_event(struct notifier_block *nb, unsigned long event,
			    void *data)
{
	struct oplus_vooc *v = container_of(nb, struct oplus_vooc, panel_nb);
	struct drm_panel_notifier *notify = data;
	int blank;

	if (event != DRM_PANEL_EARLY_EVENT_BLANK || !notify || !notify->data)
		return NOTIFY_DONE;
	blank = *(int *)notify->data;
	if (blank == DRM_PANEL_BLANK_FPS_CHANGE)
		return NOTIFY_DONE;
	oplus_set_screen_on(v->short_ic, blank == DRM_PANEL_BLANK_UNBLANK);
	return NOTIFY_OK;
}

static int oplus_vooc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct oplus_vooc *v;
	struct gpio_desc *id;
	struct device_node *np;
	int strap, ret;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;
	v->dev = dev;
	np = of_parse_phandle(dev->of_node, "panel", 0);
	if (!np)
		return -EINVAL;
	v->panel = of_drm_find_panel(np);
	of_node_put(np);
	if (IS_ERR(v->panel))
		return PTR_ERR(v->panel);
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
	if (of_property_match_string(dev->of_node, "io-channel-names",
				     "usb-temp") >= 0) {
		v->usb_temp = devm_iio_channel_get(dev, "usb-temp");
		if (IS_ERR(v->usb_temp))
			return PTR_ERR(v->usb_temp);
	}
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

	v->pinctrl = devm_pinctrl_get(dev);
	if (IS_ERR(v->pinctrl))
		return PTR_ERR(v->pinctrl);
	v->clock_low = pinctrl_lookup_state(v->pinctrl, "clock-low");
	if (IS_ERR(v->clock_low))
		return PTR_ERR(v->clock_low);
	v->clock_high = pinctrl_lookup_state(v->pinctrl, "clock-high");
	if (IS_ERR(v->clock_high))
		return PTR_ERR(v->clock_high);
	v->data_in = pinctrl_lookup_state(v->pinctrl, "data-in");
	if (IS_ERR(v->data_in))
		return PTR_ERR(v->data_in);
	v->data_out = pinctrl_lookup_state(v->pinctrl, "data-out");
	if (IS_ERR(v->data_out))
		return PTR_ERR(v->data_out);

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

	ret = vooc_mcu_init(dev, &v->mcu, v->short_ic->adapter, v->reset, strap);
	if (ret)
		return ret;

	mutex_init(&v->lock);
	INIT_WORK(&v->frame, vooc_frame_work);
	INIT_DELAYED_WORK(&v->monitor, vooc_monitor);
	INIT_DELAYED_WORK(&v->factory_work, vooc_factory_work);
	INIT_DELAYED_WORK(&v->adapter_work, vooc_adapter_work);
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
	v->panel_nb.notifier_call = vooc_panel_event;
	ret = drm_panel_notifier_register(v->panel, &v->panel_nb);
	if (ret) {
		power_supply_unreg_notifier(&v->psy_nb);
		thermal_cooling_device_unregister(v->cooling);
		goto err_wakeup;
	}
	WRITE_ONCE(v->shutdown, false);
	dev_info(dev, "%s VOOC MCU strap\n", v->mcu.profile->name);
	oplus_charger_link(v->short_ic, v);
	if (vooc_mcu_factory_mode())
		queue_delayed_work(system_wq, &v->factory_work,
				   round_jiffies_relative(HZ));
	return 0;

err_wakeup:
	device_init_wakeup(dev, false);
	return ret;
}

static void vooc_teardown(struct platform_device *pdev, bool shutdown)
{
	struct oplus_vooc *v = platform_get_drvdata(pdev);

	oplus_charger_link(v->short_ic, NULL);
	mutex_lock(&v->lock);
	WRITE_ONCE(v->shutdown, true);
	if (shutdown) {
		/* Both 18097 MCUs leave the data path before PM660 shutdown. */
		vooc_disarm(v);
		vooc_switch_normal(v);
		usleep_range(10000, 10100);
		if (v->state == VOOC_ACTIVE) {
			vooc_set_clock(v, true);
			usleep_range(10000, 10100);
			vooc_mcu_reset(v);
		}
		msleep(80);
		vooc_mcu_reset(v);
		vooc_switch_normal(v);
		msleep(30);
	}
	vooc_stop(v);
	if (!shutdown && v->sink_vote)
		vooc_release_sink(v);
	mutex_unlock(&v->lock);
	drm_panel_notifier_unregister(v->panel, &v->panel_nb);
	thermal_cooling_device_unregister(v->cooling);
	power_supply_unreg_notifier(&v->psy_nb);
	cancel_delayed_work_sync(&v->factory_work);
	cancel_delayed_work_sync(&v->adapter_work);
	cancel_delayed_work_sync(&v->monitor);
	cancel_work_sync(&v->frame);
	device_init_wakeup(v->dev, false);
}

static void oplus_vooc_shutdown(struct platform_device *pdev)
{
	vooc_teardown(pdev, true);
}

static int oplus_vooc_remove(struct platform_device *pdev)
{
	vooc_teardown(pdev, false);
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
