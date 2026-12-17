/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (C) 2020 OPLUS Mobile Comm Corp., Ltd. */
#ifndef _OPLUS_DISPLAY_PANEL_H_
#define _OPLUS_DISPLAY_PANEL_H_

#include <linux/ioctl.h>

#define OPLUS_PANEL_NAME "oplus_display"
#define OPLUS_PANEL_IOCTL_BASE 'o'
#define PANEL_IOW(nr)		_IOW(OPLUS_PANEL_IOCTL_BASE, nr, unsigned int)
#define PANEL_IOWR(nr)		_IOWR(OPLUS_PANEL_IOCTL_BASE, nr, unsigned int)

#define PANEL_IOCTL_SET_SEED		PANEL_IOW(0x03)
#define PANEL_IOCTL_GET_SEED		PANEL_IOWR(0x04)
#define PANEL_IOCTL_SET_HBM		PANEL_IOW(0x0f)
#define PANEL_IOCTL_GET_HBM		PANEL_IOWR(0x10)
#define PANEL_IOCTL_GET_POWER_STATUS	PANEL_IOWR(0x19)
#define PANEL_IOCTL_SET_DIMLAYER_HBM	PANEL_IOW(0x1f)
#define PANEL_IOCTL_GET_DIMLAYER_HBM	PANEL_IOWR(0x20)
#define PANEL_IOCTL_SET_DIMLAYER_BL_EN	PANEL_IOW(0x21)
#define PANEL_IOCTL_GET_DIMLAYER_BL_EN	PANEL_IOWR(0x22)
#define PANEL_IOCTL_SET_FP_PRESS	PANEL_IOW(0x29)

struct dsi_display;

int oplus_display_register(struct dsi_display *display);
void oplus_display_unregister(struct dsi_display *display);
void oplus_display_power_mode(struct dsi_display *display, int mode);

#endif
