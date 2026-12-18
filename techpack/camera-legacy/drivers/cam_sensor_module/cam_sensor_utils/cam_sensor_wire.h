/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_SENSOR_WIRE_H_
#define _CAM_SENSOR_WIRE_H_

#include <media/cam_sensor.h>

/*
 * CamX on Reno uses the 4.9 wire format. Only the input parsers read
 * these records. They populate the normal 4.19 power, I2C and flash
 * settings before scheduling a request. Never rewrite a mapped buffer.
 */
#ifdef CONFIG_MACH_OPLUS_OP46B1

typedef struct {
	uint16_t    slave_addr;
	uint8_t     i2c_freq_mode;
	uint8_t     cmd_type;
} __packed cam_cmd_i2c_info_wire;

typedef struct {
	uint16_t              slave_addr;
	uint8_t               i2c_freq_mode;
	uint8_t               cmd_type;
	uint8_t               ois_fw_flag;
	uint8_t               is_ois_calib;
	char                  ois_name[MAX_OIS_NAME_SIZE];
	struct cam_ois_opcode opcode;
} __packed cam_cmd_ois_info_wire;

typedef struct {
	uint16_t                    count;
	uint8_t                     reserved;
	uint8_t                     cmd_type;
	struct cam_power_settings   power_settings[1];
} __packed cam_cmd_power_wire;

typedef struct {
	uint16_t    count;
	uint8_t     op_code;
	uint8_t     cmd_type;
	uint8_t     data_type;
	uint8_t     addr_type;
	uint16_t    reserved;
} __packed i2c_rdwr_header_wire;

typedef struct {
	i2c_rdwr_header_wire       header;
	struct i2c_random_wr_payload random_wr_payload[1];
} __packed cam_cmd_i2c_random_wr_wire;

typedef struct {
	i2c_rdwr_header_wire  header;
	struct cam_cmd_read     data_read[1];
} __packed cam_cmd_i2c_random_rd_wire;

typedef struct {
	i2c_rdwr_header_wire  header;
	uint32_t                reg_addr;
	struct cam_cmd_read     data_read[1];
} __packed cam_cmd_i2c_continuous_wr_wire;

typedef struct {
	i2c_rdwr_header_wire  header;
	uint32_t                reg_addr;
} __packed cam_cmd_i2c_continuous_rd_wire;

typedef struct {
	uint8_t     data_type;
	uint8_t     addr_type;
	uint8_t     op_code;
	uint8_t     cmd_type;
	uint16_t    timeout;
	uint16_t    reserved;
	uint32_t    reg_addr;
	uint32_t    reg_data;
	uint32_t    data_mask;
} __packed cam_cmd_conditional_wait_wire;

typedef struct {
	int16_t     delay;
	uint8_t     op_code;
	uint8_t     cmd_type;
} __packed cam_cmd_unconditional_wait_wire;

typedef struct {
	uint8_t     flash_type;
	uint16_t    reserved;
	uint8_t     cmd_type;
} __packed cam_flash_init_wire;

typedef struct {
	uint16_t    count;
	uint8_t     opcode;
	uint8_t     cmd_type;
	uint16_t    num_iteration;
	uint16_t    reserved;
	uint32_t    led_on_delay_ms;
	uint32_t    led_off_delay_ms;
	uint32_t    led_current_ma[CAM_FLASH_MAX_LED_TRIGGERS];
} __packed cam_flash_set_rer_wire;

typedef struct {
	uint16_t    count;
	uint8_t     opcode;
	uint8_t     cmd_type;
	uint32_t    led_current_ma[CAM_FLASH_MAX_LED_TRIGGERS];
} __packed cam_flash_set_on_off_wire;

#else
typedef struct cam_cmd_i2c_info cam_cmd_i2c_info_wire;
typedef struct cam_cmd_ois_info cam_cmd_ois_info_wire;
typedef struct cam_cmd_power cam_cmd_power_wire;
typedef struct i2c_rdwr_header i2c_rdwr_header_wire;
typedef struct cam_cmd_i2c_random_wr cam_cmd_i2c_random_wr_wire;
typedef struct cam_cmd_i2c_random_rd cam_cmd_i2c_random_rd_wire;
typedef struct cam_cmd_i2c_continuous_wr cam_cmd_i2c_continuous_wr_wire;
typedef struct cam_cmd_i2c_continuous_rd cam_cmd_i2c_continuous_rd_wire;
typedef struct cam_cmd_conditional_wait cam_cmd_conditional_wait_wire;
typedef struct cam_cmd_unconditional_wait cam_cmd_unconditional_wait_wire;
typedef struct cam_flash_init cam_flash_init_wire;
typedef struct cam_flash_set_rer cam_flash_set_rer_wire;
typedef struct cam_flash_set_on_off cam_flash_set_on_off_wire;
#endif

#endif /* _CAM_SENSOR_WIRE_H_ */
