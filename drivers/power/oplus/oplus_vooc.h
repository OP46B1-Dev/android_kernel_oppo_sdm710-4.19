/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __OPLUS_VOOC_H
#define __OPLUS_VOOC_H

#define VOOC_WATCHDOG	(25 * HZ)

/* The MCU also masters SE10. Only touch the gauge in an AP read window. */
bool oplus_vooc_bus_get(void);
void oplus_vooc_bus_put(void);

struct i2c_client;
struct power_supply;
struct oplus_vooc;

struct oplus_soc {
	int ui, status, up, down, low;
	unsigned long sleep;
};

struct oplus_short_ic {
	bool ready;
	bool hw_enabled;
	bool sw_fault;
	bool limit_chg;
	bool limit_rechg;
	bool fault;
	u8 errors;
};

struct oplus_pack {
	int soc;
	int temp;
	int uv;
	int ua;
};

int oplus_gauge_read_pack_locked(struct power_supply *psy, struct oplus_pack *pack,
				 bool vooc);
void oplus_gauge_set_direct(struct power_supply *psy, bool direct);
int oplus_protection_sample(struct i2c_client *client, struct oplus_pack *pack);
void oplus_set_screen_on(struct i2c_client *client, bool on);
int oplus_gauge_cached_pack(struct power_supply *psy, struct oplus_pack *pack);
void oplus_soc_update(struct oplus_soc *soc, const struct oplus_pack *pack,
		      int status, bool online, bool ramp_full);
void oplus_smb2_aicl(struct power_supply *batt, int vbat_uv, int screen_ua);
int oplus_smb2_batt_status(struct power_supply *batt);
void oplus_smb2_set_vooc_session(struct power_supply *batt, bool online);
void oplus_smb2_set_ui(struct power_supply *batt, int capacity, int status);
void oplus_short_read(struct i2c_client *client, struct oplus_short_ic *ic);
int oplus_short_register(struct i2c_client *client);
struct oplus_short_ic *oplus_short_get(struct i2c_client *client);
void oplus_charger_link(struct i2c_client *client, struct oplus_vooc *vooc);
void oplus_vooc_tick(struct oplus_vooc *v, const struct oplus_pack *pack,
		     int ui_soc, bool connected, bool allowed);
int oplus_set_ffc(struct i2c_client *client, struct power_supply *batt,
		  bool enable);

#endif
