# SPDX-License-Identifier: GPL-2.0-only

# The other video techpack handles the multi-platform Kona/Lito/Bengal build.
ifeq ($(filter y,$(CONFIG_ARCH_KONA) $(CONFIG_ARCH_LITO) $(CONFIG_ARCH_BENGAL)),)
ifeq ($(CONFIG_ARCH_SDM670), y)
include $(srctree)/techpack/video-legacy/config/sdm845vid.conf
LINUXINCLUDE += -include $(srctree)/techpack/video-legacy/config/sdm845vidconf.h
endif
endif

ifeq ($(CONFIG_ARCH_SDM845), y)
include $(srctree)/techpack/video-legacy/config/sdm845vid.conf
endif

ifeq ($(CONFIG_ARCH_SDM845), y)
LINUXINCLUDE    += -include $(srctree)/techpack/video-legacy/config/sdm845vidconf.h
endif

obj-y +=msm/
