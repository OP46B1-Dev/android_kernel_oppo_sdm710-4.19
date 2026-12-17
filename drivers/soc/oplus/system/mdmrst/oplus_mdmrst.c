// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/soc/qcom/smem.h>
#include <soc/qcom/subsystem_notif.h>
#include <soc/qcom/subsystem_restart.h>

#define MDMREASON_BUF_LEN	128

static DECLARE_WAIT_QUEUE_HEAD(mdmreason_wq);
static DEFINE_MUTEX(mdmreason_lock);
static char mdmreason_buf[MDMREASON_BUF_LEN];
static size_t mdmreason_len;
static u64 mdmreason_seq;
static atomic_t mdmrst_count = ATOMIC_INIT(0);
static void *mdmrst_handle;

static int mdmrst_notify(struct notifier_block *nb, unsigned long event,
			 void *data)
{
	const struct notif_data *info = data;
	const char *reason;
	size_t size, len;
	u32 id;

	if (event != SUBSYS_BEFORE_SHUTDOWN && event != SUBSYS_SOC_RESET)
		return NOTIFY_DONE;
	if (!info || !info->crashed)
		return NOTIFY_DONE;

	atomic_inc(&mdmrst_count);
	if (!info->pdev || of_property_read_u32(info->pdev->dev.of_node,
						"qcom,smem-id", &id))
		return NOTIFY_DONE;

	reason = qcom_smem_get(QCOM_SMEM_HOST_ANY, id, &size);
	if (IS_ERR_OR_NULL(reason) || !size)
		return NOTIFY_DONE;

	len = strnlen(reason, min(size, sizeof(mdmreason_buf) - 1));
	if (!len)
		return NOTIFY_DONE;

	mutex_lock(&mdmreason_lock);
	memcpy(mdmreason_buf, reason, len);
	mdmreason_len = len;
	mdmreason_seq++;
	mutex_unlock(&mdmreason_lock);
	wake_up_interruptible(&mdmreason_wq);

	return NOTIFY_OK;
}

static struct notifier_block mdmrst_nb = {
	.notifier_call = mdmrst_notify,
};

static int mdmreason_open(struct inode *inode, struct file *file)
{
	/* Serialize reads sharing a file position, including across dup(). */
	file->f_mode |= FMODE_ATOMIC_POS;
	return nonseekable_open(inode, file);
}

static __poll_t mdmreason_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	poll_wait(file, &mdmreason_wq, wait);
	mutex_lock(&mdmreason_lock);
	if (file->f_version != mdmreason_seq ||
	    READ_ONCE(file->f_pos) < mdmreason_len)
		mask = EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&mdmreason_lock);

	return mask;
}

static ssize_t mdmreason_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	char reason[MDMREASON_BUF_LEN];
	ssize_t ret;
	size_t len;
	u64 seq;

	/* Each open file starts at byte zero when a new reason arrives. */
	mutex_lock(&mdmreason_lock);
	seq = mdmreason_seq;
	if (file->f_version != seq)
		*ppos = 0;
	len = mdmreason_len;
	memcpy(reason, mdmreason_buf, len);
	mutex_unlock(&mdmreason_lock);

	ret = simple_read_from_buffer(buf, count, ppos, reason, len);
	if (ret > 0) {
		mutex_lock(&mdmreason_lock);
		file->f_version = seq;
		mutex_unlock(&mdmreason_lock);
	}

	return ret;
}

static const struct file_operations mdmreason_fops = {
	.owner = THIS_MODULE,
	.open = mdmreason_open,
	.read = mdmreason_read,
	.poll = mdmreason_poll,
	.llseek = no_llseek,
};

static struct miscdevice mdmreason_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mdmreason",
	.fops = &mdmreason_fops,
};

static ssize_t mdmrst_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	u8 crashes = atomic_read(&mdmrst_count);

	return simple_read_from_buffer(buf, count, ppos, &crashes,
				       sizeof(crashes));
}

static const struct file_operations mdmrst_fops = {
	.owner = THIS_MODULE,
	.open = nonseekable_open,
	.read = mdmrst_read,
	.llseek = no_llseek,
};

static struct miscdevice mdmrst_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mdmrst",
	.fops = &mdmrst_fops,
};

static int __init mdmrst_init(void)
{
	int ret;

	mdmrst_handle = subsys_notif_register_notifier("modem", &mdmrst_nb);
	if (IS_ERR(mdmrst_handle))
		return PTR_ERR(mdmrst_handle);

	ret = misc_register(&mdmreason_device);
	if (ret)
		goto unregister_notifier;

	ret = misc_register(&mdmrst_device);
	if (!ret)
		return 0;

	misc_deregister(&mdmreason_device);
unregister_notifier:
	subsys_notif_unregister_notifier(mdmrst_handle, &mdmrst_nb);
	return ret;
}
module_init(mdmrst_init);

static void __exit mdmrst_exit(void)
{
	subsys_notif_unregister_notifier(mdmrst_handle, &mdmrst_nb);
	misc_deregister(&mdmrst_device);
	misc_deregister(&mdmreason_device);
}
module_exit(mdmrst_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Oplus");
MODULE_DESCRIPTION("Oplus modem restart reporting");
