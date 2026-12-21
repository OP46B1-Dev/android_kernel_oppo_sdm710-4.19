// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2008-2012 OPLUS Mobile Comm Corp., Ltd.
 *
 * OP46B1 displayed capacity. Keep the raw BMS sample for charging decisions.
 */
#include <linux/power_supply.h>

#include "oplus_vooc.h"

#define SOC_POWER_OFF_UV	3300000
#define SOC_ONE_UV		3410000
#define SOC_SLEEP_STEP_SEC	600

/* Rates are in five-second charger updates. */
static int oplus_soc_down_limit(int ui, bool online)
{
	if (ui == 100)
		return 60;
	if (ui >= 95)
		return 30;
	if (ui >= 60)
		return 12;
	if (online && ui == 1)
		return 18;

	return 8;
}

static void oplus_soc_discharge(struct oplus_soc *soc, int raw, int limit,
				bool low)
{
	unsigned long steps = soc->sleep / SOC_SLEEP_STEP_SEC;
	int gap = soc->ui - raw;

	soc->up = 0;
	if (gap < 0 && !low)
		return;
	if (soc->down <= limit)
		soc->down++;

	/* Resume catches up once, at most one point per ten minutes. */
	if (soc->sleep && (steps || gap > 2)) {
		if (!steps)
			soc->ui--;
		else if (steps < (unsigned long)gap)
			soc->ui -= steps;
		else
			soc->ui = raw;
		soc->down = 0;
		soc->sleep = 0;
	}
	if (soc->down >= limit && (raw < soc->ui || low)) {
		soc->sleep = 0;
		soc->down = 0;
		soc->ui--;
	}
}

void oplus_soc_update(struct oplus_soc *soc, const struct oplus_pack *pack,
		      int status, bool online, bool ramp_full)
{
	bool low = pack->uv > 2500000 && pack->uv < SOC_POWER_OFF_UV;
	int limit;

	/* The 18097 SMB2 driver has no RTC capacity store. */
	if (soc->status == POWER_SUPPLY_STATUS_UNKNOWN)
		soc->ui = pack->soc;

	limit = low ? 3 : oplus_soc_down_limit(soc->ui, online);
	soc->status = status;
	if (status == POWER_SUPPLY_STATUS_FULL ||
	    status == POWER_SUPPLY_STATUS_CHARGING) {
		soc->sleep = 0;
		if (status == POWER_SUPPLY_STATUS_FULL && !ramp_full)
			goto finish;
		if (status == POWER_SUPPLY_STATUS_FULL || pack->soc > soc->ui) {
			soc->down = 0;
			if (++soc->up >= 2) {
				soc->up = 0;
				soc->ui = min(soc->ui + 1, 100);
			}
			if (status == POWER_SUPPLY_STATUS_FULL && soc->ui < 100)
				soc->status = POWER_SUPPLY_STATUS_CHARGING;
		} else if (pack->soc < soc->ui) {
			soc->up = 0;
			if (++soc->down >= limit) {
				soc->down = 0;
				soc->ui--;
			}
		} else {
			soc->up = 0;
			soc->down = 0;
		}
	} else {
		oplus_soc_discharge(soc, pack->soc, limit, low);
	}

finish:
	if (soc->ui < 2) {
		limit = online ? 12 : 4;
		if (pack->uv >= SOC_ONE_UV)
			soc->low = 0;
		else
			soc->low = min(soc->low + 1, limit + 1);
		soc->ui = soc->low > limit ? 0 : 1;
	}
}
