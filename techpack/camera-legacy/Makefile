# SPDX-License-Identifier: GPL-2.0-only

ifeq ($(CONFIG_ARCH_SDM670), y)
include $(srctree)/techpack/camera-legacy/config/konacamera.conf
LINUXINCLUDE += -include $(srctree)/techpack/camera-legacy/config/konacameraconf.h
CONFIG_SPECTRA_CAMERA_LEGACY := y
endif

ifdef CONFIG_SPECTRA_CAMERA_LEGACY
# Use USERINCLUDE when you must reference the UAPI directories only.
USERINCLUDE     += \
                -I$(srctree)/techpack/camera-legacy/include/uapi

# Use LINUXINCLUDE when you must reference the include/ directory.
# Needed to be compatible with the O= option
LINUXINCLUDE    += \
                -I$(srctree)/techpack/camera-legacy/include/uapi \
                -I$(srctree)/techpack/camera-legacy/include
obj-y += drivers/
else
$(info Target not found)
endif
