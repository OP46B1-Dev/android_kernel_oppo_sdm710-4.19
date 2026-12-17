/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef _SOC_OPLUS_PROJECT_DATA_OCDT_H
#define _SOC_OPLUS_PROJECT_DATA_OCDT_H

#include <linux/types.h>

#define OCDT_VERSION_1_0	1
#define FEATURE_COUNT		10

/* Bootloader layout of SMEM item 135, including the SCDT tail padding. */
struct oplus_project_info {
	__le32 version;
	__le32 project;
	__le32 dtsi;
	__le32 audio;
	__le32 feature[FEATURE_COUNT];
	__le32 boot_mode;
	__le32 rf;
	__le32 pcb;
	u8 pmic_ocp[6];
	u8 operator;
	u8 reserved[15];
	u8 padding[2];
	__le32 eng_version;
	__le32 confidential;
};

#endif
