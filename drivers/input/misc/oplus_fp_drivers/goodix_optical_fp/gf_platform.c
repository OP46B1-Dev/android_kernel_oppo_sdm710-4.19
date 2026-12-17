// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018-2020 Oplus. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include "gf_spi.h"

int gf_parse_dts(struct gf_dev *gf)
{
	struct device *dev = &gf->spi->dev;
	u32 load;
	int ret;

	gf->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(gf->reset))
		return PTR_ERR(gf->reset);

	gf->ldo = devm_regulator_get(dev, "ldo");
	if (IS_ERR(gf->ldo))
		return PTR_ERR(gf->ldo);

	ret = of_property_read_u32(dev->of_node, "goodix,ldo-load-ua", &load);
	if (ret)
		return ret;
	return regulator_set_load(gf->ldo, load);
}

int gf_power_on(struct gf_dev *gf)
{
	int ret;

	if (gf->device_available)
		return 0;

	ret = regulator_enable(gf->ldo);
	if (ret)
		return ret;
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(gf->reset, 0);
	WRITE_ONCE(gf->device_available, true);
	return 0;
}

int gf_power_off(struct gf_dev *gf)
{
	int ret;

	if (!gf->device_available)
		return 0;

	gpiod_set_value_cansleep(gf->reset, 1);
	ret = regulator_disable(gf->ldo);
	if (ret) {
		gpiod_set_value_cansleep(gf->reset, 0);
		return ret;
	}
	WRITE_ONCE(gf->device_available, false);
	msleep(30);
	return 0;
}

int gf_hw_reset(struct gf_dev *gf, unsigned int delay_ms)
{
	gpiod_set_value_cansleep(gf->reset, 1);
	usleep_range(5000, 5500);
	gpiod_set_value_cansleep(gf->reset, 0);
	msleep(delay_ms);
	return 0;
}

int gf_power_reset(struct gf_dev *gf)
{
	int ret;

	if (gf->device_available) {
		ret = gf_power_off(gf);
		if (ret)
			return ret;
		msleep(50);
	}
	ret = gf_power_on(gf);
	if (ret)
		return ret;
	usleep_range(3000, 3500);
	return 0;
}
