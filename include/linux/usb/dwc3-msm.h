/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __LINUX_USB_DWC3_MSM_H
#define __LINUX_USB_DWC3_MSM_H

#include <linux/types.h>

struct device;

int dwc3_msm_block_host(struct device *dev, bool block);

#endif
