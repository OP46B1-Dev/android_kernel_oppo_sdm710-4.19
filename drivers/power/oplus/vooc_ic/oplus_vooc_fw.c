// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2008-2012 OPLUS Mobile Comm Corp., Ltd.
 */

#include <crypto/hash.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <asm/unaligned.h>

#include "oplus_vooc_fw.h"

static void vooc_mcu_put(void *data)
{
	struct i2c_client *client = data;

	put_device(&client->dev);
}

/*
 * The two I2C addresses are mutually exclusive bootloader endpoints.
 * The switch owns the shared GPIOs. Never discover an MCU by sending
 * commands to the other endpoint when the selected one fails.
 */
int vooc_mcu_init(struct device *dev, struct vooc_mcu *mcu,
		  struct i2c_adapter *adapter, struct gpio_desc *id, int strap)
{
	const struct vooc_mcu_profile *p = strap ? &vooc_stm8s : &vooc_n76e;
	struct device_node *np;
	struct i2c_client *client;
	u32 fw_type;
	int ret;

	np = of_parse_phandle(dev->of_node, "oplus,vooc-mcus", strap);
	if (!np)
		return -EINVAL;

	if (!of_device_is_available(np) ||
	    !of_device_is_compatible(np, p->compatible) ||
	    of_property_read_u32(np, "qcom,vooc-fw-type", &fw_type) ||
	    fw_type != p->fw_type) {
		of_node_put(np);
		return -EINVAL;
	}

	client = of_find_i2c_device_by_node(np);
	of_node_put(np);
	if (!client)
		return -EPROBE_DEFER;

	ret = devm_add_action_or_reset(dev, vooc_mcu_put, client);
	if (ret)
		return ret;

	if (client->adapter != adapter || client->addr != p->addr ||
	    !i2c_check_functionality(adapter, I2C_FUNC_SMBUS_I2C_BLOCK))
		return -ENODEV;

	mcu->client = client;
	mcu->profile = p;
	mcu->id = id;
	mcu->version = -ENODATA;
	return 0;
}

int vooc_mcu_read(struct i2c_client *client, u8 cmd, u8 *buf, u8 len)
{
	int ret = i2c_smbus_read_i2c_block_data(client, cmd, len, buf);

	if (ret < 0)
		return ret;
	return ret == len ? 0 : -EIO;
}

int vooc_mcu_set_addr(struct i2c_client *client, u16 addr)
{
	u8 bytes[] = { addr >> 8, addr & 0xff };

	return i2c_smbus_write_i2c_block_data(client, 0x01, sizeof(bytes),
					      bytes);
}

/* Only the immutable, board-specific firmware in the kernel is accepted. */
static int vooc_validate_image(const struct vooc_mcu_profile *p)
{
	struct crypto_shash *tfm;
	u8 hash[sizeof(p->digest)];
	unsigned int stride = p->row_size + 2;
	size_t off;
	u16 addr;
	int ret;

	if (p->size < 2 * stride || p->size % stride)
		return -EINVAL;

	/* The last record is separated from the program by a sparse gap. */
	for (off = 0; off < p->size; off += stride) {
		addr = get_unaligned_le16(p->image + off);
		if (off + stride == p->size) {
			if (addr != p->trailer)
				return -EINVAL;
		} else if (addr != p->start + off / stride * p->row_size ||
			   addr >= p->trailer) {
			return -EINVAL;
		}
	}

	tfm = crypto_alloc_shash("sha256", 0, 0);
	if (IS_ERR(tfm))
		return PTR_ERR(tfm);

	{
		SHASH_DESC_ON_STACK(desc, tfm);

		desc->tfm = tfm;
		desc->flags = 0;
		ret = crypto_shash_digest(desc, p->image, p->size, hash);
	}
	crypto_free_shash(tfm);
	if (ret)
		return ret;
	return memcmp(hash, p->digest, sizeof(hash)) ? -EBADMSG : 0;
}

static int vooc_validate_id(struct vooc_mcu *mcu)
{
	int strap = gpiod_get_value_cansleep(mcu->id);

	if (strap < 0)
		return strap;
	if (mcu->client->addr != mcu->profile->addr ||
	    mcu->profile != (strap ? &vooc_stm8s : &vooc_n76e))
		return -ENODEV;

	return 0;
}

/* Read every defined byte, including the version and validity marker. */
static int vooc_verify(struct vooc_mcu *mcu, bool include_trailer)
{
	const struct vooc_mcu_profile *p = mcu->profile;
	unsigned int stride = p->row_size + 2;
	size_t size = include_trailer ? p->size : p->size - stride;
	u8 data[32];
	bool match = true;
	size_t off;
	int ret;

	for (off = 0; off < size; off += stride) {
		const u8 *row = p->image + off;

		ret = vooc_mcu_set_addr(mcu->client, get_unaligned_le16(row));
		if (ret)
			return ret;
		ret = p->read_row(mcu->client, data);
		if (ret)
			return ret;
		if (!off && data[0] != p->vector)
			return -ENODEV;
		if (off + stride == p->size) {
			if (memcmp(data + p->row_size - 3,
				   p->image + p->size - 3, 3))
				return -ENODEV;
			mcu->version = data[p->row_size - 4];
		}
		if (memcmp(data, row + 2, p->row_size))
			match = false;
	}
	return match ? 0 : -EUCLEAN;
}

int vooc_mcu_check(struct vooc_mcu *mcu)
{
	int ret;

	mcu->version = -ENODATA;
	mcu->status = VOOC_FW_ERROR;
	ret = vooc_validate_id(mcu);
	if (ret)
		return ret;
	ret = vooc_validate_image(mcu->profile);
	if (ret)
		return ret;

	ret = vooc_verify(mcu, true);
	if (ret && ret != -EUCLEAN)
		return ret;
	mcu->status = ret ? VOOC_FW_MISMATCH : VOOC_FW_MATCH;
	if (!ret)
		mcu->update_failed = false;
	return 0;
}

static int vooc_mcu_command(struct i2c_client *client, u8 cmd)
{
	u8 zero = 0, reply;
	int ret;

	ret = i2c_smbus_write_i2c_block_data(client, cmd, 1, &zero);
	if (ret)
		return ret;
	return vooc_mcu_read(client, cmd, &reply, 1);
}

static int vooc_write_row(struct vooc_mcu *mcu, const u8 *row)
{
	struct i2c_client *client = mcu->client;
	int ret, i;

	ret = vooc_mcu_set_addr(client, get_unaligned_le16(row));
	if (ret)
		return ret;

	for (i = 0; i < mcu->profile->row_size; i += 16) {
		ret = i2c_smbus_write_i2c_block_data(client, 0x02, 16,
						    row + 2 + i);
		if (ret)
			return ret;
		ret = vooc_mcu_command(client, 0x05);
		if (ret)
			return ret;
	}
	usleep_range(2000, 2100);
	return 0;
}

/* Caller holds the switch lock and retains the bus since the full check. */
int vooc_mcu_update(struct vooc_mcu *mcu)
{
	const struct vooc_mcu_profile *p = mcu->profile;
	unsigned int stride = p->row_size + 2;
	size_t off;
	int ret;

	if (mcu->status != VOOC_FW_MISMATCH || mcu->version <= 0 ||
	    mcu->version >= p->image[p->size - 4])
		return -EPERM;

	ret = vooc_validate_id(mcu);
	if (ret)
		return ret;

	mcu->status = VOOC_FW_ERROR;
	mcu->version = -ENODATA;
	mcu->update_failed = true;
	ret = p->erase(mcu->client);
	if (ret)
		return ret;
	usleep_range(10000, 11000);

	for (off = 0; off < p->size - stride; off += stride) {
		ret = vooc_write_row(mcu, p->image + off);
		if (ret)
			return ret;
	}
	ret = vooc_verify(mcu, false);
	if (ret)
		return ret;

	/* Commit the validity record only after the entire program matches. */
	ret = vooc_write_row(mcu, p->image + off);
	if (ret)
		return ret;
	ret = vooc_verify(mcu, true);
	if (ret)
		return ret;
	ret = vooc_mcu_command(mcu->client, 0x06);
	if (!ret) {
		mcu->status = VOOC_FW_MATCH;
		mcu->update_failed = false;
	}
	return ret;
}
