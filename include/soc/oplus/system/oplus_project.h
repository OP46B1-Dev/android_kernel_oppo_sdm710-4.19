/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */
#ifndef _SOC_OPLUS_PROJECT_H
#define _SOC_OPLUS_PROJECT_H

#include <linux/types.h>

/* Legacy PCB codes used by SDM710 boards. */
enum {
	HW_VERSION__UNKNOWN,
	HW_VERSION__10,
	HW_VERSION__11,
	HW_VERSION__12,
	HW_VERSION__13,
	HW_VERSION__14,
	HW_VERSION__15,
	HW_VERSION__16,
	HW_VERSION__17,
};

unsigned int is_new_cdt(void);
unsigned int get_project(void);
unsigned int is_project(int project);
unsigned int get_PCB_Version(void);
unsigned int get_Oppo_Boot_Mode(void);
int get_Modem_Version(void);
int get_Operator_Version(void);
unsigned int get_cdt_version(void);
unsigned int get_eng_version(void);
bool is_confidential(void);
unsigned int get_audio(void);
unsigned int get_dtsiNo(void);
u32 get_oppo_feature(unsigned int index);

#endif
