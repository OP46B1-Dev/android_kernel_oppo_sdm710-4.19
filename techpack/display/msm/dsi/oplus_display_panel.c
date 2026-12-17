// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2020 OPLUS Mobile Comm Corp., Ltd.
 *
 * Character interface for the primary Reno DSI panel. Keep the Oplus
 * 32-bit scalar ioctl ABI and expose only features wired on this panel.
 */
#include <linux/compat.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "dsi_display.h"
#include "dsi_clk.h"
#include "sde_connector.h"
#include "oplus_display_panel.h"

enum oplus_power_state {
	OPLUS_DISPLAY_OFF,
	OPLUS_DISPLAY_DOZE,
	OPLUS_DISPLAY_ON,
	OPLUS_DISPLAY_DOZE_SUSPEND,
	OPLUS_DISPLAY_ON_UNKNOWN,
};

struct oplus_panel {
	struct miscdevice misc;
	struct kref ref;
	struct mutex lock; /* Serializes files against DSI unbind. */
	struct dsi_display *display;
	struct file *fp_owner;
	struct notifier_block notifier;
	wait_queue_head_t wait;
	unsigned int seq;
	unsigned int power;
};

struct oplus_file {
	struct oplus_panel *panel;
	unsigned int seen;
};

static void oplus_panel_free(struct kref *ref)
{
	struct oplus_panel *p = container_of(ref, struct oplus_panel, ref);

	kfree(p);
}

static int oplus_panel_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct oplus_panel *p = container_of(misc, struct oplus_panel, misc);
	struct oplus_file *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	/* misc_open holds the misc registry lock until .open returns. */
	kref_get(&p->ref);
	ctx->panel = p;
	file->private_data = ctx;
	return nonseekable_open(inode, file);
}

static __poll_t oplus_panel_poll(struct file *file, poll_table *wait)
{
	struct oplus_file *ctx = file->private_data;
	struct oplus_panel *p = ctx->panel;
	__poll_t mask = 0;

	poll_wait(file, &p->wait, wait);
	mutex_lock(&p->lock);
	if (!p->display)
		mask = EPOLLHUP | EPOLLERR;
	else if (ctx->seen != p->seq)
		mask = EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&p->lock);
	return mask;
}

static void oplus_set_power(struct oplus_panel *p, unsigned int power)
{
	mutex_lock(&p->lock);
	if (p->power != power) {
		p->power = power;
		p->seq++;
		wake_up_interruptible(&p->wait);
	}
	mutex_unlock(&p->lock);
}

static int oplus_blank(struct notifier_block *nb, unsigned long event,
		       void *data)
{
	struct oplus_panel *p = container_of(nb, struct oplus_panel, notifier);
	struct drm_panel_notifier *note = data;

	if (event != DRM_PANEL_EARLY_EVENT_BLANK || !note || !note->data)
		return NOTIFY_DONE;

	switch (*(int *)note->data) {
	case DRM_PANEL_BLANK_UNBLANK:
		oplus_set_power(p, OPLUS_DISPLAY_ON);
		break;
	case DRM_PANEL_BLANK_POWERDOWN:
		oplus_set_power(p, OPLUS_DISPLAY_OFF);
		break;
	case DRM_PANEL_BLANK_LP:
		if (sde_connector_get_lp(p->display->drm_conn) == SDE_MODE_DPMS_LP2)
			oplus_set_power(p, OPLUS_DISPLAY_DOZE_SUSPEND);
		else
			oplus_set_power(p, OPLUS_DISPLAY_DOZE);
		break;
	default:
		return NOTIFY_DONE;
	}
	return NOTIFY_OK;
}

/* The early notifier collapses both low-power modes to DRM_PANEL_BLANK_LP. */
void oplus_display_power_mode(struct dsi_display *display, int mode)
{
	struct oplus_panel *p = display->oplus_panel;

	if (!p)
		return;

	switch (mode) {
	case SDE_MODE_DPMS_LP1:
		oplus_set_power(p, OPLUS_DISPLAY_DOZE);
		break;
	case SDE_MODE_DPMS_LP2:
		oplus_set_power(p, OPLUS_DISPLAY_DOZE_SUSPEND);
		break;
	case SDE_MODE_DPMS_ON:
		oplus_set_power(p, OPLUS_DISPLAY_ON);
		break;
	}
}

static int oplus_apply(struct dsi_display *display)
{
	int rc, clk_rc;

	rc = dsi_display_clk_ctrl(display->dsi_clk_handle,
				  DSI_ALL_CLKS, DSI_CLK_ON);
	if (rc)
		return rc;
	rc = dsi_panel_update_hbm_locked(display->panel);
	clk_rc = dsi_display_clk_ctrl(display->dsi_clk_handle,
				      DSI_ALL_CLKS, DSI_CLK_OFF);
	return rc ? rc : clk_rc;
}

static int oplus_set_hbm(struct dsi_display *display, bool fp, bool enable)
{
	struct dsi_panel *panel = display->panel;
	struct dsi_backlight_config *bl = &panel->bl_config;
	bool *request = fp ? &bl->fingerprint_hbm : &bl->sunlight_hbm;
	int ret;

	if (fp && enable && !panel->panel_initialized)
		return -EAGAIN;

	*request = enable;
	if (!panel->panel_initialized)
		return 0;

	ret = oplus_apply(display);
	if (ret && enable) {
		*request = false;
		oplus_apply(display);
	}
	return ret;
}

static int oplus_set_color(struct dsi_display *display, bool dc,
			   unsigned int value)
{
	struct dsi_panel *panel = display->panel;
	struct dsi_backlight_config *bl = &panel->bl_config;
	u8 old = dc ? bl->dc_dimming : bl->seed_mode;
	int ret;

	if (!bl->seed_enabled)
		return -EOPNOTSUPP;

	if (dc)
		bl->dc_dimming = value;
	else
		bl->seed_mode = value;
	bl->seed_dirty = true;
	bl->restore_level = true;
	if (!panel->panel_initialized || !bl->scaled_level || bl->in_aod ||
	    bl->hbm_mode != DSI_HBM_OFF)
		return 0;

	ret = oplus_apply(display);
	if (ret) {
		if (dc)
			bl->dc_dimming = old;
		else
			bl->seed_mode = old;
		bl->seed_dirty = true;
		bl->restore_level = true;
	}
	return ret;
}

/* The dimlayer request arms a session. Only a press illuminates the panel. */
static int oplus_fp_session(struct oplus_panel *p, struct file *file,
			    bool enable)
{
	if (p->fp_owner && p->fp_owner != file)
		return -EBUSY;
	if (enable) {
		p->fp_owner = file;
		return 0;
	}
	if (!p->fp_owner)
		return 0;
	p->fp_owner = NULL;
	return oplus_set_hbm(p->display, true, false);
}

static int oplus_panel_release(struct inode *inode, struct file *file)
{
	struct oplus_file *ctx = file->private_data;
	struct oplus_panel *p = ctx->panel;

	mutex_lock(&p->lock);
	if (p->display && p->fp_owner == file) {
		struct dsi_panel *panel = p->display->panel;

		mutex_lock(&panel->panel_lock);
		oplus_fp_session(p, file, false);
		mutex_unlock(&panel->panel_lock);
	}
	mutex_unlock(&p->lock);
	kref_put(&p->ref, oplus_panel_free);
	kfree(ctx);
	return 0;
}

static long oplus_panel_ioctl(struct file *file, unsigned int cmd,
			      unsigned long arg)
{
	struct oplus_file *ctx = file->private_data;
	struct oplus_panel *p = ctx->panel;
	unsigned int __user *ptr = (unsigned int __user *)arg;
	struct dsi_backlight_config *bl;
	struct dsi_panel *panel;
	unsigned int value = 0;
	int ret = 0;

	/* Match the complete command, including size and direction. */
	switch (cmd) {
	case PANEL_IOCTL_SET_SEED:
	case PANEL_IOCTL_SET_HBM:
	case PANEL_IOCTL_SET_DIMLAYER_HBM:
	case PANEL_IOCTL_SET_DIMLAYER_BL_EN:
	case PANEL_IOCTL_SET_FP_PRESS:
		if (!(file->f_mode & FMODE_WRITE))
			return -EBADF;
		if (get_user(value, ptr))
			return -EFAULT;
		if (value > (cmd == PANEL_IOCTL_SET_SEED ? 2 : 1))
			return -EINVAL;
		break;
	case PANEL_IOCTL_GET_POWER_STATUS:
	case PANEL_IOCTL_GET_SEED:
	case PANEL_IOCTL_GET_HBM:
	case PANEL_IOCTL_GET_DIMLAYER_HBM:
	case PANEL_IOCTL_GET_DIMLAYER_BL_EN:
		if (!(file->f_mode & FMODE_READ))
			return -EBADF;
		break;
	default:
		return -ENOTTY;
	}

	mutex_lock(&p->lock);
	if (!p->display) {
		ret = -ENODEV;
		goto out;
	}
	if (cmd == PANEL_IOCTL_GET_POWER_STATUS) {
		unsigned int seq = p->seq;

		value = p->power;
		mutex_unlock(&p->lock);
		if (put_user(value, ptr))
			return -EFAULT;
		mutex_lock(&p->lock);
		/* A newer blank during the copy must remain readable. */
		if (seq == p->seq)
			ctx->seen = seq;
		goto out;
	}

	panel = p->display->panel;
	bl = &panel->bl_config;
	mutex_lock(&panel->panel_lock);
	switch (cmd) {
	case PANEL_IOCTL_GET_SEED:
		value = bl->seed_mode;
		break;
	case PANEL_IOCTL_GET_HBM:
		value = bl->sunlight_hbm;
		break;
	case PANEL_IOCTL_GET_DIMLAYER_HBM:
		value = !!p->fp_owner;
		break;
	case PANEL_IOCTL_GET_DIMLAYER_BL_EN:
		value = bl->dc_dimming;
		break;
	case PANEL_IOCTL_SET_HBM:
		ret = oplus_set_hbm(p->display, false, value);
		break;
	case PANEL_IOCTL_SET_SEED:
	case PANEL_IOCTL_SET_DIMLAYER_BL_EN:
		ret = oplus_set_color(p->display, cmd != PANEL_IOCTL_SET_SEED,
				      value);
		break;
	case PANEL_IOCTL_SET_DIMLAYER_HBM:
		ret = oplus_fp_session(p, file, value);
		break;
	case PANEL_IOCTL_SET_FP_PRESS:
		if (p->fp_owner == file)
			ret = oplus_set_hbm(p->display, true, value);
		else if (value)
			ret = -EPERM;
		break;
	}
	mutex_unlock(&panel->panel_lock);
	mutex_unlock(&p->lock);
	if (!ret && (_IOC_DIR(cmd) & _IOC_READ))
		return put_user(value, ptr);
	return ret;
out:
	mutex_unlock(&p->lock);
	return ret;
}

#ifdef CONFIG_COMPAT
static long oplus_panel_compat_ioctl(struct file *file, unsigned int cmd,
				     unsigned long arg)
{
	return oplus_panel_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#endif

static const struct file_operations oplus_panel_fops = {
	.owner = THIS_MODULE,
	.open = oplus_panel_open,
	.release = oplus_panel_release,
	.unlocked_ioctl = oplus_panel_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = oplus_panel_compat_ioctl,
#endif
	.poll = oplus_panel_poll,
	.llseek = no_llseek,
};

int oplus_display_register(struct dsi_display *display)
{
	struct dsi_panel *panel = display->panel;
	struct oplus_panel *p;
	int rc;

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	p->display = display;
	p->misc.minor = MISC_DYNAMIC_MINOR;
	p->misc.name = OPLUS_PANEL_NAME;
	p->misc.parent = &display->pdev->dev;
	p->misc.fops = &oplus_panel_fops;
	p->notifier.notifier_call = oplus_blank;
	p->seq = 1;
	if (panel->panel_initialized)
		p->power = OPLUS_DISPLAY_ON;
	else if (display->is_cont_splash_enabled)
		p->power = OPLUS_DISPLAY_ON_UNKNOWN;
	else
		p->power = OPLUS_DISPLAY_OFF;
	kref_init(&p->ref);
	mutex_init(&p->lock);
	init_waitqueue_head(&p->wait);
	rc = drm_panel_notifier_register(&panel->drm_panel, &p->notifier);
	if (rc)
		goto free_panel;

	rc = misc_register(&p->misc);
	if (rc) {
		drm_panel_notifier_unregister(&panel->drm_panel, &p->notifier);
		goto free_panel;
	}
	display->oplus_panel = p;
	return 0;

free_panel:
	kref_put(&p->ref, oplus_panel_free);
	return rc;
}

void oplus_display_unregister(struct dsi_display *display)
{
	struct oplus_panel *p = display->oplus_panel;

	if (!p)
		return;
	display->oplus_panel = NULL;
	misc_deregister(&p->misc);
	drm_panel_notifier_unregister(&display->panel->drm_panel, &p->notifier);
	mutex_lock(&p->lock);
	p->display = NULL;
	p->fp_owner = NULL;
	mutex_unlock(&p->lock);
	wake_up_interruptible(&p->wait);
	kref_put(&p->ref, oplus_panel_free);
}
