/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _CAM_PACKET_WIRE_H_
#define _CAM_PACKET_WIRE_H_

#include <media/cam_defs.h>

/*
 * The OP46B1 CamX places one extra u64 between the standard header
 * and the packet descriptors. Keep this read-only view separate from
 * the public packet ABI. Command, IO and patch offsets are relative
 * to payload in either format. Hardware requests refer to the original
 * mapped buffer for page fault diagnostics, so do not shift it in place.
 */
#ifdef CONFIG_MACH_OPLUS_OP46B1
typedef struct {
	struct cam_packet_header header;
	u64 vendor_mode;
	u32 cmd_buf_offset;
	u32 num_cmd_buf;
	u32 io_configs_offset;
	u32 num_io_configs;
	u32 patch_offset;
	u32 num_patches;
	u32 kmd_cmd_buf_index;
	u32 kmd_cmd_buf_offset;
	u64 payload[1];
} cam_packet_wire;
#else
typedef struct cam_packet cam_packet_wire;
#endif

#endif /* _CAM_PACKET_WIRE_H_ */
