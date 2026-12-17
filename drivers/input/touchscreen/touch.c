// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2008-2030 OPPO Mobile Communication Corp., Ltd.
 */

#include <soc/oplus/system/oplus_project.h>
#include "oplus_touchscreen/touchpanel_common.h"

bool tp_judge_ic_match_commandline(struct panel_info *panel)
{
	unsigned int project = get_project();
	int i;

	for (i = 0; i < panel->project_num; i++)
		if (panel->platform_support_project[i] == project)
			return true;

	return false;
}

int tp_util_get_vendor(struct hw_resource *hw, struct panel_info *panel)
{
	struct manufacture_info *info = &panel->manufacture_info;

	panel->tp_type = TP_SAMSUNG;
	strscpy(info->manufacture, "SAMSUNG", MAX_DEVICE_MANU_LENGTH);
	snprintf(panel->fw_name, MAX_FW_NAME_LENGTH, "tp/18097/FW_%s_%s.img",
		 panel->chip_name, info->manufacture);
	info->fw_path = panel->fw_name;

	panel->test_limit_name = kasprintf(GFP_KERNEL, "tp/18097/LIMIT_%s_%s.img",
					   panel->chip_name, info->manufacture);
	return panel->test_limit_name ? 0 : -ENOMEM;
}
