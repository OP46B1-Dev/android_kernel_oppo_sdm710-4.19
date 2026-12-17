/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef _OPLUS_DEVICE_INFO_H
#define _OPLUS_DEVICE_INFO_H

struct manufacture_info {
	char *version;
	char *manufacture;
	char *fw_path;
};

int register_device_proc(char *name, char *version, char *manufacture);
int register_devinfo(char *name, struct manufacture_info *info);

#endif
