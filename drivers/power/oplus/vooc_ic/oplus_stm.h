/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2008-2015 Guangdong OPLUS Mobile Comm Corp., Ltd
 */

#ifndef __OPLUS_STM_H
#define __OPLUS_STM_H

struct gpio_desc;

int vooc_adapter_update(struct gpio_desc *tx, struct gpio_desc *rx);

#endif
