/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __OPLUS_VOOC_H
#define __OPLUS_VOOC_H

/* The MCU also masters SE10. Only touch the gauge in an AP read window. */
bool oplus_vooc_bus_get(void);
void oplus_vooc_bus_put(void);

struct i2c_client;
struct power_supply;
int oplus_set_ffc(struct i2c_client *client, struct power_supply *batt,
		  bool enable);

#endif
