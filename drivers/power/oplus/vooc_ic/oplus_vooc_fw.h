/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __OPLUS_VOOC_FW_H
#define __OPLUS_VOOC_FW_H

#include <linux/i2c.h>

struct gpio_desc;

enum vooc_fw_status {
	VOOC_FW_UNCHECKED,
	VOOC_FW_MATCH,
	VOOC_FW_MISMATCH,
	VOOC_FW_ERROR,
};

struct vooc_mcu_profile {
	const char *name;
	const char *compatible;
	u8 addr;
	u8 fw_type;
	u8 row_size;
	u8 vector;
	u16 start;
	u16 trailer;
	const u8 *image;
	size_t size;
	u8 digest[32];
	int (*read_row)(struct i2c_client *client, u8 *data);
	int (*erase)(struct i2c_client *client);
};

struct vooc_mcu {
	struct i2c_client *client;
	const struct vooc_mcu_profile *profile;
	struct gpio_desc *reset;
	enum vooc_fw_status status;
	int version;
	bool update_failed;
	bool have_updated;
};

extern const struct vooc_mcu_profile vooc_stm8s;
extern const struct vooc_mcu_profile vooc_n76e;

int vooc_mcu_set_addr(struct i2c_client *client, u16 addr);
int vooc_mcu_read(struct i2c_client *client, u8 cmd, u8 *buf, u8 len);
int vooc_mcu_init(struct device *dev, struct vooc_mcu *mcu,
		  struct i2c_adapter *adapter, struct gpio_desc *reset,
		  int strap);
bool vooc_mcu_factory_mode(void);
bool vooc_mcu_charger_mode(void);
int vooc_mcu_load(struct vooc_mcu *mcu);
void vooc_mcu_reset_line(struct vooc_mcu *mcu);
bool vooc_mcu_needs_update(struct vooc_mcu *mcu, u8 version);
int vooc_mcu_check(struct vooc_mcu *mcu);
int vooc_mcu_update(struct vooc_mcu *mcu);

#endif
