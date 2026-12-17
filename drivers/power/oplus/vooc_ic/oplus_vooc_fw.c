// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2008-2012 OPLUS Mobile Comm Corp., Ltd.
 */

#include <crypto/hash.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <soc/oplus/system/boot_mode.h>
#include <asm/unaligned.h>

#include "oplus_vooc_fw.h"

#define FWUP_HEADER_SIZE	80
#define FWUP_TRAILER_SIZE	128

bool vooc_mcu_factory_mode(void)
{
	int mode;

	if (!IS_ENABLED(CONFIG_OPLUS_PROJECTINFO))
		return false;
	mode = get_boot_mode();
	return mode == MSM_BOOT_MODE__RF || mode == MSM_BOOT_MODE__WLAN ||
		mode == MSM_BOOT_MODE__FACTORY;
}

bool vooc_mcu_charger_mode(void)
{
	return IS_ENABLED(CONFIG_OPLUS_PROJECTINFO) &&
		(qpnp_is_power_off_charging() || qpnp_is_charger_reboot());
}

void vooc_mcu_reset_line(struct vooc_mcu *mcu)
{
	gpiod_set_value_cansleep(mcu->reset, 0);
	usleep_range(5000, 5100);
	gpiod_set_value_cansleep(mcu->reset, 1);
	usleep_range(10000, 10100);
	gpiod_set_value_cansleep(mcu->reset, 0);
	usleep_range(5000, 5100);
}

static void vooc_mcu_put(void *data)
{
	struct i2c_client *client = data;

	put_device(&client->dev);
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

	if (p->size < 2 * stride || p->size % stride ||
	    p->image[2] != p->vector)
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

/*
 * The two I2C addresses are mutually exclusive bootloader endpoints.
 * The switch owns the shared GPIOs. Never discover an MCU by sending
 * commands to the other endpoint when the selected one fails.
 */
int vooc_mcu_init(struct device *dev, struct vooc_mcu *mcu,
		  struct i2c_adapter *adapter, struct gpio_desc *reset,
		  int strap)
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
	mcu->reset = reset;
	mcu->version = -ENODATA;
	return vooc_validate_image(p);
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

/*
 * Android may supply the raw image or the stock FwUp container. Keep the
 * validated built-in copy so the next version frame can use it after the
 * firmware_class buffer has been released.
 */
static int vooc_mcu_compare(const struct vooc_mcu_profile *p,
			    const struct firmware *fw)
{
	const u8 *image = fw->data;

	if (fw->size == FWUP_HEADER_SIZE + p->size + FWUP_TRAILER_SIZE) {
		if (memcmp(image, "FwUp", 4) ||
		    get_unaligned_le32(image + 12) != p->size)
			return -EINVAL;
		image += FWUP_HEADER_SIZE;
	} else if (fw->size != p->size) {
		return -EINVAL;
	}
	return memcmp(p->image, image, p->size) ? -EBADMSG : 0;
}

int vooc_mcu_load(struct vooc_mcu *mcu)
{
	const char *name = mcu->profile == &vooc_stm8s ?
		"fastchg/18097/oplus_vooc_fw.bin" :
		"fastchg/18097/oplus_vooc_fw_n76e.bin";
	const struct firmware *fw;
	int ret, i;

	for (i = 0; i < 5; i++) {
		ret = firmware_request_nowarn(&fw, name, &mcu->client->dev);
		if (!ret) {
			ret = vooc_mcu_compare(mcu->profile, fw);
			release_firmware(fw);
			return ret;
		}
	}

	/* Some 18097 builds only ship the STM8S image in ODM. */
	if (ret == -ENOENT || ret == -EAGAIN) {
		dev_info(&mcu->client->dev, "%s unavailable, using built-in firmware\n",
			 name);
		return 0;
	}
	return ret;
}

bool vooc_mcu_needs_update(struct vooc_mcu *mcu, u8 version)
{
	const struct vooc_mcu_profile *p = mcu->profile;

	mcu->version = version;
	return !mcu->have_updated && version != p->image[p->size - 4];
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
		if (off + stride == p->size)
			mcu->version = data[p->row_size - 4];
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

static int vooc_write_program(struct vooc_mcu *mcu)
{
	const struct vooc_mcu_profile *p = mcu->profile;
	unsigned int stride = p->row_size + 2;
	size_t off;
	int ret;

	ret = p->erase(mcu->client);
	if (ret)
		return ret;
	usleep_range(10000, 11000);

	for (off = 0; off < p->size - stride; off += stride) {
		ret = vooc_write_row(mcu, p->image + off);
		if (ret)
			return ret;
	}
	return vooc_verify(mcu, false);
}

/* The caller owns SE10 and has already selected the MCU bootloader. */
int vooc_mcu_update(struct vooc_mcu *mcu)
{
	const struct vooc_mcu_profile *p = mcu->profile;
	const u8 *trailer = p->image + p->size - p->row_size - 2;
	int ret, retry = 0;

	mcu->status = VOOC_FW_ERROR;
	mcu->version = -ENODATA;
	mcu->update_failed = true;
	for (;;) {
		ret = vooc_write_program(mcu);
		if (ret != -EUCLEAN || retry++ == 3)
			break;
		vooc_mcu_reset_line(mcu);
		msleep(1000);
	}
	if (ret)
		return ret;

	/* Commit the validity record only after the entire program matches. */
	ret = vooc_write_row(mcu, trailer);
	if (ret)
		return ret;
	usleep_range(2000, 2100);
	ret = vooc_mcu_command(mcu->client, 0x06);
	if (!ret) {
		mcu->status = VOOC_FW_MATCH;
		mcu->version = p->image[p->size - 4];
		mcu->have_updated = true;
		mcu->update_failed = false;
	}
	return ret;
}
