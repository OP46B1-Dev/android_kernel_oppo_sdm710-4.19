// SPDX-License-Identifier: GPL-2.0-only
/*
 * Original NXP P73 driver notice
 * Copyright (C) 2012-2014 NXP Semiconductors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
/*
 * NXP P61/P73 SPI transport. The NQ controller owns VEN, ESE_PWR_REQ
 * and any controller-specific reset requests.
 */

#include <linux/fs.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>

#define P61_MAX_XFER	258

struct p61_dev {
	struct miscdevice misc;
	struct spi_device *spi;
	struct kref refs;
	struct mutex lock;
	bool opened;
};

static void p61_destroy(struct kref *ref)
{
	struct p61_dev *p61 = container_of(ref, struct p61_dev, refs);

	mutex_destroy(&p61->lock);
	kfree(p61);
}

static int p61_open(struct inode *inode, struct file *file)
{
	struct p61_dev *p61 = container_of(file->private_data,
					   struct p61_dev, misc);
	int ret = 0;

	mutex_lock(&p61->lock);
	if (p61->opened) {
		ret = -EBUSY;
	} else {
		kref_get(&p61->refs);
		p61->opened = true;
		file->private_data = p61;
		nonseekable_open(inode, file);
	}
	mutex_unlock(&p61->lock);

	return ret;
}

static int p61_release(struct inode *inode, struct file *file)
{
	struct p61_dev *p61 = file->private_data;

	mutex_lock(&p61->lock);
	p61->opened = false;
	mutex_unlock(&p61->lock);
	kref_put(&p61->refs, p61_destroy);
	return 0;
}

/* One system call clocks one transfer with chip select held throughout. */
static int p61_transfer(struct p61_dev *p61, struct spi_transfer *xfer)
{
	struct spi_message msg;
	int ret;

	spi_message_init(&msg);
	spi_message_add_tail(xfer, &msg);
	ret = mutex_lock_interruptible(&p61->lock);
	if (ret)
		return ret;
	if (p61->spi) {
		ret = spi_sync(p61->spi, &msg);
		if (!ret && msg.actual_length != xfer->len)
			ret = -EIO;
	} else {
		ret = -ENODEV;
	}
	mutex_unlock(&p61->lock);
	return ret;
}

static ssize_t p61_read(struct file *file, char __user *buf, size_t count,
			loff_t *pos)
{
	struct spi_transfer xfer = {};
	int ret;

	if (!count)
		return 0;
	if (count > P61_MAX_XFER)
		return -EMSGSIZE;
	xfer.rx_buf = kzalloc(count, GFP_KERNEL);
	if (!xfer.rx_buf)
		return -ENOMEM;
	xfer.len = count;
	ret = p61_transfer(file->private_data, &xfer);
	if (!ret && copy_to_user(buf, xfer.rx_buf, count))
		ret = -EFAULT;
	kzfree(xfer.rx_buf);
	return ret ? ret : (ssize_t)count;
}

static ssize_t p61_write(struct file *file, const char __user *buf,
			 size_t count, loff_t *pos)
{
	struct spi_transfer xfer = {};
	void *tx;
	int ret;

	if (!count)
		return 0;
	if (count > P61_MAX_XFER)
		return -EMSGSIZE;
	tx = memdup_user(buf, count);
	if (IS_ERR(tx))
		return PTR_ERR(tx);
	xfer.tx_buf = tx;
	xfer.len = count;
	ret = p61_transfer(file->private_data, &xfer);
	kzfree(tx);
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations p61_fops = {
	.owner = THIS_MODULE,
	.open = p61_open,
	.release = p61_release,
	.read = p61_read,
	.write = p61_write,
	.llseek = no_llseek,
};

static int p61_probe(struct spi_device *spi)
{
	struct p61_dev *p61;
	int ret;

	if (spi->mode & (SPI_CPOL | SPI_CPHA | SPI_LSB_FIRST))
		return -EINVAL;

	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	p61 = kzalloc(sizeof(*p61), GFP_KERNEL);
	if (!p61)
		return -ENOMEM;
	kref_init(&p61->refs);
	mutex_init(&p61->lock);
	p61->spi = spi;
	p61->misc.parent = &spi->dev;
	p61->misc.minor = MISC_DYNAMIC_MINOR;
	p61->misc.name = "nq-ese";
	p61->misc.fops = &p61_fops;
	ret = misc_register(&p61->misc);
	if (ret) {
		kref_put(&p61->refs, p61_destroy);
		return ret;
	}
	spi_set_drvdata(spi, p61);
	return 0;
}

static int p61_remove(struct spi_device *spi)
{
	struct p61_dev *p61 = spi_get_drvdata(spi);

	/* Drain new opens, then wait for any synchronous transfer to end. */
	misc_deregister(&p61->misc);
	mutex_lock(&p61->lock);
	p61->spi = NULL;
	mutex_unlock(&p61->lock);
	kref_put(&p61->refs, p61_destroy);
	return 0;
}

static const struct of_device_id p61_match[] = {
	{ .compatible = "nxp,p61" },
	{}
};
MODULE_DEVICE_TABLE(of, p61_match);

static const struct spi_device_id p61_ids[] = {
	{ "p61", 0 },
	{}
};
MODULE_DEVICE_TABLE(spi, p61_ids);

static struct spi_driver p61_driver = {
	.driver = {
		.name = "nxp-p61",
		.of_match_table = p61_match,
	},
	.id_table = p61_ids,
	.probe = p61_probe,
	.remove = p61_remove,
};
module_spi_driver(p61_driver);

MODULE_DESCRIPTION("NXP P61/P73 embedded secure element SPI transport");
MODULE_LICENSE("GPL v2");
