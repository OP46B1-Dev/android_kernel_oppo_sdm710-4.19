// SPDX-License-Identifier: GPL-2.0-only
/* OPPO Reno GC5035 one-time programmable calibration. */

#include "cam_sensor_core.h"
#include "cam_gc5035.h"

static const struct cam_sensor_i2c_reg_array otp_init[] = {
	{ 0xfc, 0x01, 0, 0 },
	{ 0xf4, 0x40, 0, 0 },
	{ 0xf5, 0xe9, 0, 0 },
	{ 0xf6, 0x14, 0, 0 },
	{ 0xf8, 0x49, 0, 0 },
	{ 0xf9, 0x82, 0, 0 },
	{ 0xfa, 0x10, 0, 0 },
	{ 0xfc, 0x81, 0, 0 },
	{ 0xfe, 0x00, 0, 0 },
	{ 0x36, 0x01, 0, 0 },
	{ 0xd3, 0x87, 0, 0 },
	{ 0x36, 0x00, 0, 0 },
	{ 0xf7, 0x01, 0, 0 },
	{ 0xfc, 0x8f, 0, 0 },
	{ 0xfc, 0x8f, 0, 0 },
	{ 0xfc, 0x8e, 0, 0 },
	{ 0xfe, 0x02, 0, 0 },
	{ 0x55, 0x80, 0, 0 },
	{ 0x65, 0x7e, 0, 0 },
	{ 0x66, 0x03, 0, 0 },
	{ 0x67, 0xc0, 0, 0 },
	{ 0x68, 0x11, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array otp_page0[] = {
	{ 0xe0, 0x00, 0, 0 },
	{ 0x67, 0xf0, 0, 0 },
	{ 0xf3, 0x10, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array otp_close[] = {
	{ 0x67, 0xc0, 0, 0 },
	{ 0xf3, 0x00, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array dpc_begin[] = {
	{ 0xfa, 0x10, 0, 0 },
	{ 0xfe, 0x02, 0, 0 },
	{ 0x67, 0xc0, 0, 0 },
	{ 0xbe, 0x00, 0, 0 },
	{ 0xa9, 0x01, 0, 0 },
	{ 0x09, 0x33, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array dpc_end[] = {
	{ 0x03, 0x00, 0, 0 },
	{ 0x04, 0x80, 0, 0 },
	{ 0x95, 0x0a, 0, 0 },
	{ 0x96, 0x30, 0, 0 },
	{ 0x97, 0x0a, 0, 0 },
	{ 0x98, 0x32, 0, 0 },
	{ 0x99, 0x07, 0, 0 },
	{ 0x9a, 0xa9, 0, 0 },
	{ 0xf3, 0x80, 10000, 0 },
	{ 0xbe, 0x01, 0, 0 },
	{ 0x09, 0x00, 0, 0 },
	{ 0xfe, 0x01, 0, 0 },
	{ 0x80, 0x02, 0, 0 },
	{ 0xfe, 0x02, 0, 0 },
	{ 0x67, 0x00, 0, 0 },
	{ 0xfe, 0x00, 0, 0 },
	{ 0xfa, 0x00, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array otp_page8[] = {
	{ 0xe0, 0x08, 0, 0 },
	{ 0x67, 0xf0, 0, 0 },
	{ 0xf3, 0x10, 0, 0 },
};

static const struct cam_sensor_i2c_reg_array otp_page9[] = {
	{ 0xe0, 0x09, 0, 0 },
	{ 0x67, 0xf0, 0, 0 },
	{ 0xf3, 0x10, 0, 0 },
};

static int gc5035_write(struct camera_io_master *io,
			const struct cam_sensor_i2c_reg_array *regs,
			size_t count, u16 delay)
{
	struct cam_sensor_i2c_reg_array buf[ARRAY_SIZE(otp_init)];
	struct cam_sensor_i2c_reg_setting setting = {
		.reg_setting = buf,
		.size = count,
		.addr_type = CAMERA_SENSOR_I2C_TYPE_BYTE,
		.data_type = CAMERA_SENSOR_I2C_TYPE_BYTE,
		.delay = delay,
	};

	if (count > ARRAY_SIZE(buf))
		return -EINVAL;
	memcpy(buf, regs, count * sizeof(*regs));
	return camera_io_dev_write(io, &setting, false);
}

static int gc5035_read_page(struct camera_io_master *io,
			    const struct cam_sensor_i2c_reg_array *page,
			    u8 addr, u8 *buf, unsigned int count)
{
	u32 value;
	unsigned int i;
	int rc, close_rc;

	rc = gc5035_write(io, page, ARRAY_SIZE(otp_page0), 1);
	for (i = 0; !rc && i < count; i++) {
		rc = camera_io_dev_read(io, addr + i, &value,
					CAMERA_SENSOR_I2C_TYPE_BYTE,
					CAMERA_SENSOR_I2C_TYPE_BYTE);
		if (!rc)
			buf[i] = value;
	}
	close_rc = gc5035_write(io, otp_close, ARRAY_SIZE(otp_close), 1);
	return rc ? rc : close_rc;
}

int gc5035_read_otp(struct camera_io_master *io, struct gc5035_otp *otp)
{
	u8 dpc[3];
	int rc;

	memset(otp, 0, sizeof(*otp));
	rc = gc5035_write(io, otp_init, ARRAY_SIZE(otp_init), 1);
	if (rc)
		return rc;
	rc = gc5035_read_page(io, otp_page0, 0xcd, dpc, sizeof(dpc));
	if (rc)
		return rc;
	if (dpc[0] == 1)
		otp->defects = dpc[1] + dpc[2];

	/* The register patch spans the end of page 8 and start of page 9. */
	rc = gc5035_read_page(io, otp_page8, 0xd0, otp->patch, 16);
	if (rc)
		return rc;
	return gc5035_read_page(io, otp_page9, 0xc0, otp->patch + 16, 10);
}

static int gc5035_apply_dpc(struct camera_io_master *io, u16 defects)
{
	struct cam_sensor_i2c_reg_array count[] = {
		{ 0x01, (defects >> 8) & 0x07, 0, 0 },
		{ 0x02, defects & 0xff, 0, 0 },
	};
	int rc;

	rc = gc5035_write(io, dpc_begin, ARRAY_SIZE(dpc_begin), 0);
	if (rc)
		return rc;
	rc = gc5035_write(io, count, ARRAY_SIZE(count), 0);
	if (rc)
		return rc;
	return gc5035_write(io, dpc_end, ARRAY_SIZE(dpc_end), 1);
}

int gc5035_apply_otp(struct camera_io_master *io, const struct gc5035_otp *otp)
{
	struct cam_sensor_i2c_reg_array regs[21] = {};
	unsigned int i, j, n = 0;
	int rc;

	if (otp->defects) {
		rc = gc5035_apply_dpc(io, otp->defects);
		if (rc)
			return rc;
	}
	if ((otp->patch[0] & 3) != 1)
		return 0;

	/* Each five-byte group has two page/valid nibbles and two pairs. */
	for (i = 1; i < ARRAY_SIZE(otp->patch); i += 5) {
		for (j = 0; j < 2; j++) {
			u8 page = otp->patch[i] >> (4 * j);

			if (!(page & BIT(3)))
				continue;
			regs[n].reg_addr = 0xfe;
			regs[n++].reg_data = page & 7;
			regs[n].reg_addr = otp->patch[i + 2 * j + 1];
			regs[n++].reg_data = otp->patch[i + 2 * j + 2];
		}
	}

	if (!n)
		return 0;
	regs[n++].reg_addr = 0xfe;
	return gc5035_write(io, regs, n, 0);
}
