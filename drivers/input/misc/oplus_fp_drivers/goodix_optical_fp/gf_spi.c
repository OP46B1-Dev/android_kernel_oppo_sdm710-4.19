// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#define pr_fmt(fmt)    KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/ioctl.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/clk.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <asm/uaccess.h>
#include <linux/ktime.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/gpio.h>
#include <linux/regulator/consumer.h>
#include <linux/of_gpio.h>
#include <linux/timer.h>
#include <linux/notifier.h>
#include <linux/fb.h>
#include <linux/pm_qos.h>
#include <linux/cpufreq.h>

#include "../include/wakelock.h"
#include "gf_spi.h"
#include "../include/oppo_fp_common.h"
#if defined(USE_SPI_BUS)
#include <linux/spi/spi.h>
#include <linux/spi/spidev.h>
#elif defined(USE_PLATFORM_BUS)
#include <linux/platform_device.h>
#endif
#include <drm/drm_panel.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 0)
#include <linux/uaccess.h>
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
#define FB_EARLY_EVENT_BLANK    0x10
#endif



#define WAKELOCK_HOLD_TIME 500 /* in ms */
#define SENDCMD_WAKELOCK_HOLD_TIME 1000 /* in ms */

#define GF_SPIDEV_NAME       "goodix,goodix_fp"
/*device name after register in charater*/
#define GF_DEV_NAME          "goodix_fp"

#define CHRD_DRIVER_NAME     "goodix_fp_spi"
#define CLASS_NAME           "goodix_fp"
#define GF_INPUT_NAME "qwerty"  /*"goodix_fp" */

struct fp_underscreen_info fp_tpinfo;
static unsigned int lasttouchmode = 0;

static int gf_major;

static LIST_HEAD(device_list);
static DEFINE_MUTEX(device_list_lock);
static struct wake_lock fp_wakelock;
static struct wake_lock gf_cmd_wakelock;
static struct gf_dev gf;
struct gf_key_map maps[] = {
    {EV_KEY, GF_KEY_INPUT_HOME},
    {EV_KEY, GF_KEY_INPUT_MENU},
    {EV_KEY, GF_KEY_INPUT_BACK},
    {EV_KEY, GF_KEY_INPUT_POWER},
#if defined(SUPPORT_NAV_EVENT)
    {EV_KEY, GF_NAV_INPUT_UP},
    {EV_KEY, GF_NAV_INPUT_DOWN},
    {EV_KEY, GF_NAV_INPUT_RIGHT},
    {EV_KEY, GF_NAV_INPUT_LEFT},
    {EV_KEY, GF_KEY_INPUT_CAMERA},
    {EV_KEY, GF_NAV_INPUT_CLICK},
    {EV_KEY, GF_NAV_INPUT_DOUBLE_CLICK},
    {EV_KEY, GF_NAV_INPUT_LONG_PRESS},
    {EV_KEY, GF_NAV_INPUT_HEAVY},
#endif
};

static void gf_enable_irq(struct gf_dev *gf_dev)
{
    if (gf_dev->irq_enabled) {
        pr_warn("IRQ has been enabled.\n");
    } else {
        enable_irq(gf_dev->irq);
        gf_dev->irq_enabled = 1;
    }
}

static void gf_disable_irq(struct gf_dev *gf_dev)
{
    if (gf_dev->irq_enabled) {
        gf_dev->irq_enabled = 0;
        disable_irq(gf_dev->irq);
    } else {
        pr_warn("IRQ has been disabled.\n");
    }
}

#ifdef AP_CONTROL_CLK
static long spi_clk_max_rate(struct clk *clk, unsigned long rate)
{
    long lowest_available, nearest_low, step_size, cur;
    long step_direction = -1;
    long guess = rate;
    int max_steps = 10;

    cur = clk_round_rate(clk, rate);
    if (cur == rate) {
        return rate;
    }
    /* if we got here then: cur > rate */
    lowest_available = clk_round_rate(clk, 0);
    if (lowest_available > rate) {
        return -EINVAL;
    }

    step_size = (rate - lowest_available) >> 1;
    nearest_low = lowest_available;

    while (max_steps-- && step_size) {
        guess += step_size * step_direction;
        cur = clk_round_rate(clk, guess);

        if ((cur < rate) && (cur > nearest_low)) {
            nearest_low = cur;
        }
        /*
         * if we stepped too far, then start stepping in the other
         * direction with half the step size
         */
        if (((cur > rate) && (step_direction > 0))
                || ((cur < rate) && (step_direction < 0))) {
            step_direction = -step_direction;
            step_size >>= 1;
        }
    }
    return nearest_low;
}

static void spi_clock_set(struct gf_dev *gf_dev, int speed)
{
    long rate;
    int rc;

    rate = spi_clk_max_rate(gf_dev->core_clk, speed);
    if (rate < 0) {
        pr_info("%s: no match found for requested clock frequency:%d",
                __func__, speed);
        return;
    }

    rc = clk_set_rate(gf_dev->core_clk, rate);
}

static int gfspi_ioctl_clk_init(struct gf_dev *data)
{
    pr_debug("%s: enter\n", __func__);

    data->clk_enabled = 0;
    data->core_clk = clk_get(&data->spi->dev, "core_clk");
    if (IS_ERR_OR_NULL(data->core_clk)) {
        pr_err("%s: fail to get core_clk\n", __func__);
        return -EPERM;
    }
    data->iface_clk = clk_get(&data->spi->dev, "iface_clk");
    if (IS_ERR_OR_NULL(data->iface_clk)) {
        pr_err("%s: fail to get iface_clk\n", __func__);
        clk_put(data->core_clk);
        data->core_clk = NULL;
        return -ENOENT;
    }
    return 0;
}

static int gfspi_ioctl_clk_enable(struct gf_dev *data)
{
    int err;

    pr_debug("%s: enter\n", __func__);

    if (data->clk_enabled)
        return 0;

    err = clk_prepare_enable(data->core_clk);
    if (err) {
        pr_debug("%s: fail to enable core_clk\n", __func__);
        return -EPERM;
    }

    err = clk_prepare_enable(data->iface_clk);
    if (err) {
        pr_debug("%s: fail to enable iface_clk\n", __func__);
        clk_disable_unprepare(data->core_clk);
        return -ENOENT;
    }

    data->clk_enabled = 1;

    return 0;
}

static int gfspi_ioctl_clk_disable(struct gf_dev *data)
{
    pr_debug("%s: enter\n", __func__);

    if (!data->clk_enabled) {
        return 0;
    }

    clk_disable_unprepare(data->core_clk);
    clk_disable_unprepare(data->iface_clk);
    data->clk_enabled = 0;

    return 0;
}

static int gfspi_ioctl_clk_uninit(struct gf_dev *data)
{
    pr_debug("%s: enter\n", __func__);

    if (data->clk_enabled) {
        gfspi_ioctl_clk_disable(data);
    }

    if (!IS_ERR_OR_NULL(data->core_clk)) {
        clk_put(data->core_clk);
        data->core_clk = NULL;
    }

    if (!IS_ERR_OR_NULL(data->iface_clk)) {
        clk_put(data->iface_clk);
        data->iface_clk = NULL;
    }

    return 0;
}
#endif

static void gf_kernel_key_input(struct gf_dev *gf_dev, struct gf_key *gf_key)
{
    uint32_t key_input = 0;
    if (GF_KEY_HOME == gf_key->key)
    {
        key_input = GF_KEY_INPUT_HOME;
    }
    else if (GF_KEY_POWER == gf_key->key)
    {
        key_input = GF_KEY_INPUT_POWER;
    }
    else if (GF_KEY_CAMERA == gf_key->key)
    {
        key_input = GF_KEY_INPUT_CAMERA;
    }
    else
    {
        /* add special key define */
        key_input = gf_key->key;
    }
    pr_info("%s: received key event[%d], key=%d, value=%d\n",
            __func__, key_input, gf_key->key, gf_key->value);

    if ((GF_KEY_POWER == gf_key->key || GF_KEY_CAMERA == gf_key->key) && (gf_key->value == 1))
    {
        input_report_key(gf_dev->input, key_input, 1);
        input_sync(gf_dev->input);
        input_report_key(gf_dev->input, key_input, 0);
        input_sync(gf_dev->input);
    }

    if (GF_KEY_HOME == gf_key->key)
    {
        input_report_key(gf_dev->input, key_input, gf_key->value);
        input_sync(gf_dev->input);
    }
}

static irqreturn_t gf_irq(int irq, void *handle)
{
#if defined(GF_NETLINK_ENABLE)
    char msg = GF_NET_EVENT_IRQ;
    wake_lock_timeout(&fp_wakelock, msecs_to_jiffies(WAKELOCK_HOLD_TIME));
    sendnlmsg(&msg);
#elif defined (GF_FASYNC)
    struct gf_dev *gf_dev = &gf;
    if (gf_dev->async) {
        kill_fasync(&gf_dev->async, SIGIO, POLL_IN);
    }
#endif

    return IRQ_HANDLED;
}

static int irq_setup(struct gf_dev *dev)
{
	int ret;

	ret = request_threaded_irq(dev->irq, NULL, gf_irq, IRQF_ONESHOT,
				   "gf", dev);
	if (ret)
		return ret;

	ret = enable_irq_wake(dev->irq);
	if (ret) {
		free_irq(dev->irq, dev);
		return ret;
	}

	dev->irq_enabled = 1;
	return 0;
}

static void irq_cleanup(struct gf_dev *dev)
{
	disable_irq_wake(dev->irq);
	free_irq(dev->irq, dev);
	dev->irq_enabled = 0;
}

static long gf_do_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct gf_dev *gf_dev = &gf;
    int retval = 0;
    u8 netlink_route = NETLINK_TEST;
    struct gf_ioc_chip_info info;
    struct gf_key gf_key;

    if (_IOC_TYPE(cmd) != GF_IOC_MAGIC) {
        return -ENODEV;
    }

    if (_IOC_DIR(cmd) & _IOC_READ) {
        #if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
        retval = !access_ok((void __user *)arg, _IOC_SIZE(cmd));
        #else
        retval = !access_ok(VERIFY_WRITE, (void __user *)arg, _IOC_SIZE(cmd));
        #endif
    } else if (_IOC_DIR(cmd) & _IOC_WRITE) {
        #if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
        retval = !access_ok((void __user *)arg, _IOC_SIZE(cmd));
        #else
        retval = !access_ok(VERIFY_READ, (void __user *)arg, _IOC_SIZE(cmd));
        #endif
    }
    if (retval) {
        return -EFAULT;
    }

	switch (cmd) {
	case GF_IOC_ENABLE_POWER:
		return gf_power_on(gf_dev);
	case GF_IOC_DISABLE_POWER:
		return gf_power_off(gf_dev);
	case GF_IOC_POWER_RESET:
		return gf_power_reset(gf_dev);
	}

	if (!gf_dev->device_available)
		return -ENODEV;

	switch (cmd) {
        case GF_IOC_INIT:
            pr_debug("%s GF_IOC_INIT\n", __func__);
            if (copy_to_user((void __user *)arg, (void *)&netlink_route, sizeof(u8))) {
                retval = -EFAULT;
                break;
            }
            break;
        case GF_IOC_EXIT:
            pr_debug("%s GF_IOC_EXIT\n", __func__);
            break;
        case GF_IOC_DISABLE_IRQ:
            pr_debug("%s GF_IOC_DISABEL_IRQ\n", __func__);
            gf_disable_irq(gf_dev);
            break;
        case GF_IOC_ENABLE_IRQ:
            pr_debug("%s GF_IOC_ENABLE_IRQ\n", __func__);
            gf_enable_irq(gf_dev);
            break;
        case GF_IOC_RESET:
            pr_info("%s GF_IOC_RESET. \n", __func__);
            gf_hw_reset(gf_dev, 10);
            break;
        case GF_IOC_INPUT_KEY_EVENT:
            if (copy_from_user(&gf_key, (struct gf_key *)arg, sizeof(struct gf_key))) {
                pr_info("Failed to copy input key event from user to kernel\n");
                retval = -EFAULT;
                break;
            }

            gf_kernel_key_input(gf_dev, &gf_key);
            break;
        case GF_IOC_ENABLE_SPI_CLK:
            pr_debug("%s GF_IOC_ENABLE_SPI_CLK\n",  __func__);
#ifdef AP_CONTROL_CLK
            gfspi_ioctl_clk_enable(gf_dev);
#else
            pr_debug("Doesn't support control clock.\n");
#endif
            break;
        case GF_IOC_DISABLE_SPI_CLK:
            pr_debug("%s GF_IOC_DISABLE_SPI_CLK\n", __func__);
#ifdef AP_CONTROL_CLK
            gfspi_ioctl_clk_disable(gf_dev);
#else
            pr_debug("Doesn't support control clock\n");
#endif
            break;
        case GF_IOC_ENTER_SLEEP_MODE:
            pr_debug("%s GF_IOC_ENTER_SLEEP_MODE\n", __func__);
            break;
        case GF_IOC_GET_FW_INFO:
            pr_debug("%s GF_IOC_GET_FW_INFO\n", __func__);
            break;

        case GF_IOC_REMOVE:
            return -EOPNOTSUPP;

        case GF_IOC_CHIP_INFO:
            pr_debug("%s GF_IOC_CHIP_INFO\n", __func__);
            if (copy_from_user(&info, (struct gf_ioc_chip_info *)arg, sizeof(struct gf_ioc_chip_info))) {
                retval = -EFAULT;
                break;
            }
            pr_info("vendor_id : 0x%x\n", info.vendor_id);
            pr_info("mode : 0x%x\n", info.mode);
            pr_info("operation: 0x%x\n", info.operation);
            break;
        case GF_IOC_WAKELOCK_TIMEOUT_ENABLE:
            pr_debug("%s GF_IOC_WAKELOCK_TIMEOUT_ENABLE\n", __func__);
            wake_lock_timeout(&gf_cmd_wakelock, msecs_to_jiffies(SENDCMD_WAKELOCK_HOLD_TIME));
            break;
        case GF_IOC_WAKELOCK_TIMEOUT_DISABLE:
            pr_debug("%s GF_IOC_WAKELOCK_TIMEOUT_DISABLE\n", __func__);
            wake_unlock(&gf_cmd_wakelock);
            break;
        case GF_IOC_CLEAN_TOUCH_FLAG:
            lasttouchmode = 0;
            pr_debug("%s GF_IOC_CLEAN_TOUCH_FLAG\n", __func__);
            break;
        default:
            pr_warn("unsupport cmd:0x%x\n", cmd);
            break;
    }

    return retval;
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	long ret;

	mutex_lock(&device_list_lock);
	if (list_empty(&device_list))
		ret = -ENODEV;
	else
		ret = gf_do_ioctl(filp, cmd, arg);
	mutex_unlock(&device_list_lock);
	return ret;
}

#ifdef CONFIG_COMPAT
static long gf_compat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    return gf_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif /*CONFIG_COMPAT*/


static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *dev;
	int ret = -ENXIO;

	mutex_lock(&device_list_lock);
	list_for_each_entry(dev, &device_list, device_entry) {
		if (dev->devt != inode->i_rdev)
			continue;
		if (!dev->users) {
			ret = irq_setup(dev);
			if (ret)
				break;
		}
		dev->users++;
		filp->private_data = dev;
		ret = nonseekable_open(inode, filp);
		break;
	}
	mutex_unlock(&device_list_lock);
	return ret;
}

#ifdef GF_FASYNC
static int gf_fasync(int fd, struct file *filp, int mode)
{
    struct gf_dev *gf_dev = filp->private_data;
    int ret;

    ret = fasync_helper(fd, filp, mode, &gf_dev->async);
    pr_info("ret = %d\n", ret);
    return ret;
}
#endif

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *dev = filp->private_data;
	int ret = 0;

	mutex_lock(&device_list_lock);
	dev->users--;
	if (!dev->users && !list_empty(&dev->device_entry)) {
		irq_cleanup(dev);
		ret = gf_power_off(dev);
	}
	mutex_unlock(&device_list_lock);

	return ret;
}

static const struct file_operations gf_fops = {
    .owner = THIS_MODULE,
    /* REVISIT switch to aio primitives, so that userspace
     * gets more complete API coverage.  It'll simplify things
     * too, except for the locking.
     */
    .unlocked_ioctl = gf_ioctl,
#ifdef CONFIG_COMPAT
    .compat_ioctl = gf_compat_ioctl,
#endif /*CONFIG_COMPAT*/
    .open = gf_open,
    .release = gf_release,
#ifdef GF_FASYNC
    .fasync = gf_fasync,
#endif
};

static int goodix_panel_event(struct notifier_block *nb,
			      unsigned long event, void *data)
{
	struct gf_dev *dev = container_of(nb, struct gf_dev, notifier);
	struct drm_panel_notifier *ev = data;
	int blank;
	char msg;

	if (!ev || !ev->data || !READ_ONCE(dev->device_available))
		return NOTIFY_DONE;

	if (event == DRM_PANEL_EVENT_FINGERPRINT) {
		msg = *(int *)ev->data ? GF_NET_EVENT_UI_READY :
					 GF_NET_EVENT_UI_DISAPPEAR;
	} else if (event == DRM_PANEL_EARLY_EVENT_BLANK) {
		blank = *(int *)ev->data;
		if (blank == DRM_PANEL_BLANK_UNBLANK) {
			dev->fb_black = 0;
			msg = GF_NET_EVENT_FB_UNBLACK;
		} else if (blank == DRM_PANEL_BLANK_POWERDOWN ||
			   blank == DRM_PANEL_BLANK_LP) {
			dev->fb_black = 1;
			msg = GF_NET_EVENT_FB_BLACK;
		} else {
			return NOTIFY_DONE;
		}
	} else {
		return NOTIFY_DONE;
	}
	sendnlmsg(&msg);
	return NOTIFY_OK;
}

static struct notifier_block goodix_noti_block = {
    .notifier_call = goodix_panel_event,
};

static int gf_opticalfp_irq_handler(struct fp_underscreen_info *tp_info)
{
    char msg = 0;
    fp_tpinfo = *tp_info;
    if(tp_info->touch_state== lasttouchmode){
        return IRQ_HANDLED;
    }
    wake_lock_timeout(&fp_wakelock, msecs_to_jiffies(WAKELOCK_HOLD_TIME));
    if (1 == tp_info->touch_state) {
        msg = GF_NET_EVENT_TP_TOUCHDOWN;
        sendnlmsg(&msg);
        lasttouchmode = tp_info->touch_state;
    } else {
        msg = GF_NET_EVENT_TP_TOUCHUP;
        sendnlmsg(&msg);
        lasttouchmode = tp_info->touch_state;
    }

    return IRQ_HANDLED;
}


static struct class *gf_class;

static int gf_probe(struct platform_device *pdev)
{
	struct gf_dev *dev = &gf;
	struct device_node *np;
	struct device *chardev;
	int i, ret;

	if (get_fpsensor_type() == FP_UNKNOWN)
		return -EPROBE_DEFER;
	if (get_fpsensor_type() != FP_GOODIX_OPTICAL_95)
		return -ENODEV;

	/* The touch callback and sensor are singletons. Old files may linger. */
	mutex_lock(&device_list_lock);
	if (dev->users || !list_empty(&device_list)) {
		ret = -EBUSY;
		goto unlock;
	}

	np = of_parse_phandle(pdev->dev.of_node, "panel", 0);
	if (!np) {
		ret = -EINVAL;
		goto unlock;
	}
	dev->panel = of_drm_find_panel(np);
	of_node_put(np);
	if (IS_ERR(dev->panel)) {
		ret = PTR_ERR(dev->panel);
		goto unlock;
	}

	dev->spi = pdev;
	dev->irq = platform_get_irq(pdev, 0);
	if (dev->irq < 0) {
		ret = dev->irq;
		goto unlock;
	}
	dev->device_available = false;
	dev->fb_black = 0;
	ret = gf_parse_dts(dev);
	if (ret)
		goto unlock;

	dev->input = input_allocate_device();
	if (!dev->input) {
		ret = -ENOMEM;
		goto unlock;
	}
	for (i = 0; i < ARRAY_SIZE(maps); i++)
		input_set_capability(dev->input, maps[i].type, maps[i].code);

	dev->input->name = GF_INPUT_NAME;
	dev->input->dev.parent = &pdev->dev;
	ret = input_register_device(dev->input);
	if (ret) {
		input_free_device(dev->input);
		goto unlock;
	}

	dev->notifier = goodix_noti_block;
	ret = drm_panel_notifier_register(dev->panel, &dev->notifier);
	if (ret)
		goto unregister_input;

	wake_lock_init(&fp_wakelock, WAKE_LOCK_SUSPEND, "fp_wakelock");
	wake_lock_init(&gf_cmd_wakelock, WAKE_LOCK_SUSPEND, "gf_cmd_wakelock");
	dev->devt = MKDEV(gf_major, 0);
	chardev = device_create(gf_class, &pdev->dev, dev->devt, dev,
				GF_DEV_NAME);
	if (IS_ERR(chardev)) {
		ret = PTR_ERR(chardev);
		goto unregister_panel;
	}

	lasttouchmode = 0;
	opticalfp_irq_handler_register(gf_opticalfp_irq_handler);
	list_add(&dev->device_entry, &device_list);
	mutex_unlock(&device_list_lock);

	return 0;

unregister_panel:
	wake_lock_destroy(&gf_cmd_wakelock);
	wake_lock_destroy(&fp_wakelock);
	drm_panel_notifier_unregister(dev->panel, &dev->notifier);
unregister_input:
	input_unregister_device(dev->input);
unlock:
	mutex_unlock(&device_list_lock);
	return ret;
}

static int gf_remove(struct platform_device *pdev)
{
	struct gf_dev *dev = &gf;

	mutex_lock(&device_list_lock);
	list_del_init(&dev->device_entry);
	device_destroy(gf_class, dev->devt);
	opticalfp_irq_handler_register(NULL);
	drm_panel_notifier_unregister(dev->panel, &dev->notifier);
	if (dev->users)
		irq_cleanup(dev);
	if (gf_power_off(dev))
		dev_err(&pdev->dev, "Cannot disable sensor supply\n");
	wake_lock_destroy(&gf_cmd_wakelock);
	wake_lock_destroy(&fp_wakelock);
	input_unregister_device(dev->input);
	mutex_unlock(&device_list_lock);

	return 0;
}

static struct of_device_id gx_match_table[] = {
    { .compatible = GF_SPIDEV_NAME },
    {},
};

#if defined(USE_SPI_BUS)
static struct spi_driver gf_driver = {
#elif defined(USE_PLATFORM_BUS)
static struct platform_driver gf_driver = {
#endif
    .driver = {
        .name = GF_DEV_NAME,
	.suppress_bind_attrs = true,
        .owner = THIS_MODULE,
        .of_match_table = gx_match_table,
    },
    .probe = gf_probe,
    .remove = gf_remove,
};

static int __init gf_init(void)
{
	int ret;

	ret = register_chrdev(0, CHRD_DRIVER_NAME, &gf_fops);
	if (ret < 0)
		return ret;
	gf_major = ret;

	gf_class = class_create(THIS_MODULE, CLASS_NAME);
	if (IS_ERR(gf_class)) {
		ret = PTR_ERR(gf_class);
		goto unregister_chrdev;
	}

	ret = netlink_init();
	if (ret)
		goto destroy_class;

	ret = platform_driver_register(&gf_driver);
	if (!ret)
		return 0;

	netlink_exit();
destroy_class:
	class_destroy(gf_class);
unregister_chrdev:
	unregister_chrdev(gf_major, CHRD_DRIVER_NAME);
	return ret;
}
late_initcall(gf_init);

static void __exit gf_exit(void)
{
	platform_driver_unregister(&gf_driver);
	netlink_exit();
	class_destroy(gf_class);
	unregister_chrdev(gf_major, CHRD_DRIVER_NAME);
}
module_exit(gf_exit);

MODULE_AUTHOR("Jiangtao Yi, <yijiangtao@goodix.com>");
MODULE_AUTHOR("Jandy Gou, <gouqingsong@goodix.com>");
MODULE_DESCRIPTION("goodix fingerprint sensor device driver");
MODULE_LICENSE("GPL");
