/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_GC5035_H
#define _CAM_GC5035_H

#include <linux/types.h>

struct camera_io_master;

struct gc5035_otp {
	u16 defects;
	u8 patch[26];
};

int gc5035_read_otp(struct camera_io_master *io, struct gc5035_otp *otp);
int gc5035_apply_otp(struct camera_io_master *io, const struct gc5035_otp *otp);

#endif
