# SPDX-License-Identifier: GPL-2.0
ifeq ($(CONFIG_MACH_OPLUS_OP46B1),y)
ifeq ($(CONFIG_BUILD_ARM64_DT_OVERLAY),y)
dtb-y += sdm710-OP46B1.dtb
dtbo-y += sdm710-pm660a-mtp-OP46B1-overlay.dtbo
sdm710-pm660a-mtp-OP46B1-overlay.dtbo-base := sdm710-OP46B1.dtb
else
dtb-y += sdm710-pm660a-mtp-OP46B1.dtb
endif
else
dtb-$(CONFIG_ARCH_QCOM)	+= apq8016-sbc.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= apq8096-db820c.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= ipq8074-hk01.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= msm8916-mtp.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= msm8992-bullhead-rev-101.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= msm8994-angler-rev-101.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= msm8996-mtp.dtb
dtb-$(CONFIG_ARCH_QCOM)	+= sdm845-mtp.dtb

dtb-$(CONFIG_ARCH_SDM670) += sdm670.dtb
dtb-$(CONFIG_ARCH_SDM670) += sdm710.dtb

# SDM670/SDM710 boards
ifeq ($(CONFIG_BUILD_ARM64_DT_OVERLAY),y)
dtbo-$(CONFIG_ARCH_SDM670) += \
	sdm670-aqt1000-cdp-overlay.dtbo \
	sdm670-cdp-overlay.dtbo \
	sdm670-external-codec-cdp-overlay.dtbo \
	sdm670-external-codec-mtp-overlay.dtbo \
	sdm670-external-codec-pm660a-cdp-overlay.dtbo \
	sdm670-external-codec-pm660a-mtp-overlay.dtbo \
	sdm670-mtp-overlay.dtbo \
	sdm670-pm660a-aqt1000-cdp-overlay.dtbo \
	sdm670-pm660a-cdp-overlay.dtbo \
	sdm670-pm660a-mtp-overlay.dtbo \
	sdm670-pm660a-tasha-codec-cdp-overlay.dtbo \
	sdm670-qrd-overlay.dtbo \
	sdm670-qrd-sku2-overlay.dtbo \
	sdm670-rumi-overlay.dtbo \
	sdm670-tasha-codec-cdp-overlay.dtbo \
	sdm670-usbc-cdp-overlay.dtbo \
	sdm670-usbc-external-codec-cdp-overlay.dtbo \
	sdm670-usbc-external-codec-mtp-overlay.dtbo \
	sdm670-usbc-external-codec-pm660a-cdp-overlay.dtbo \
	sdm670-usbc-external-codec-pm660a-mtp-overlay.dtbo \
	sdm670-usbc-mtp-overlay.dtbo \
	sdm670-usbc-pm660a-cdp-overlay.dtbo \
	sdm670-usbc-pm660a-mtp-overlay.dtbo

dtbo-$(CONFIG_ARCH_SDM670) += \
	sdm710-aqt1000-cdp-overlay.dtbo \
	sdm710-cdp-overlay.dtbo \
	sdm710-external-codec-cdp-overlay.dtbo \
	sdm710-external-codec-mtp-overlay.dtbo \
	sdm710-external-codec-pm660a-cdp-overlay.dtbo \
	sdm710-external-codec-pm660a-mtp-overlay.dtbo \
	sdm710-mtp-overlay.dtbo \
	sdm710-pm660a-aqt1000-cdp-overlay.dtbo \
	sdm710-pm660a-cdp-overlay.dtbo \
	sdm710-pm660a-mtp-overlay.dtbo \
	sdm710-pm660a-tasha-codec-cdp-overlay.dtbo \
	sdm710-qrd-overlay.dtbo \
	sdm710-qrd-sku2-overlay.dtbo \
	sdm710-tasha-codec-cdp-overlay.dtbo \
	sdm710-usbc-cdp-overlay.dtbo \
	sdm710-usbc-external-codec-cdp-overlay.dtbo \
	sdm710-usbc-external-codec-mtp-overlay.dtbo \
	sdm710-usbc-external-codec-pm660a-cdp-overlay.dtbo \
	sdm710-usbc-external-codec-pm660a-mtp-overlay.dtbo \
	sdm710-usbc-mtp-overlay.dtbo \
	sdm710-usbc-pm660a-cdp-overlay.dtbo \
	sdm710-usbc-pm660a-mtp-overlay.dtbo

sdm670-aqt1000-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-external-codec-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-external-codec-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-external-codec-pm660a-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-external-codec-pm660a-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-pm660a-aqt1000-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-pm660a-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-pm660a-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-pm660a-tasha-codec-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-qrd-overlay.dtbo-base := sdm670.dtb
sdm670-qrd-sku2-overlay.dtbo-base := sdm670.dtb
sdm670-rumi-overlay.dtbo-base := sdm670.dtb
sdm670-tasha-codec-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-external-codec-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-external-codec-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-external-codec-pm660a-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-external-codec-pm660a-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-mtp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-pm660a-cdp-overlay.dtbo-base := sdm670.dtb
sdm670-usbc-pm660a-mtp-overlay.dtbo-base := sdm670.dtb
sdm710-aqt1000-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-external-codec-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-external-codec-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-external-codec-pm660a-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-external-codec-pm660a-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-pm660a-aqt1000-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-pm660a-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-pm660a-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-pm660a-tasha-codec-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-qrd-overlay.dtbo-base := sdm710.dtb
sdm710-qrd-sku2-overlay.dtbo-base := sdm710.dtb
sdm710-tasha-codec-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-external-codec-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-external-codec-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-external-codec-pm660a-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-external-codec-pm660a-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-mtp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-pm660a-cdp-overlay.dtbo-base := sdm710.dtb
sdm710-usbc-pm660a-mtp-overlay.dtbo-base := sdm710.dtb

else
dtb-$(CONFIG_ARCH_SDM670) += \
	sdm670-cdp.dtb \
	sdm670-external-codec-cdp.dtb \
	sdm670-external-codec-mtp.dtb \
	sdm670-external-codec-pm660a-cdp.dtb \
	sdm670-external-codec-pm660a-mtp.dtb \
	sdm670-mtp.dtb \
	sdm670-pm660a-cdp.dtb \
	sdm670-pm660a-mtp.dtb \
	sdm670-pm660a-tasha-codec-cdp.dtb \
	sdm670-qrd-sku2.dtb \
	sdm670-qrd.dtb \
	sdm670-rumi.dtb \
	sdm670-tasha-codec-cdp.dtb \
	sdm670-usbc-cdp.dtb \
	sdm670-usbc-external-codec-cdp.dtb \
	sdm670-usbc-external-codec-mtp.dtb \
	sdm670-usbc-external-codec-pm660a-cdp.dtb \
	sdm670-usbc-external-codec-pm660a-mtp.dtb \
	sdm670-usbc-mtp.dtb \
	sdm670-usbc-pm660a-cdp.dtb \
	sdm670-usbc-pm660a-mtp.dtb

dtb-$(CONFIG_ARCH_SDM670) += \
	sdm710-cdp.dtb \
	sdm710-external-codec-cdp.dtb \
	sdm710-external-codec-mtp.dtb \
	sdm710-external-codec-pm660a-cdp.dtb \
	sdm710-external-codec-pm660a-mtp.dtb \
	sdm710-mtp.dtb \
	sdm710-pm660a-cdp.dtb \
	sdm710-pm660a-mtp.dtb \
	sdm710-pm660a-tasha-codec-cdp.dtb \
	sdm710-qrd-sku2.dtb \
	sdm710-qrd.dtb \
	sdm710-tasha-codec-cdp.dtb \
	sdm710-usbc-cdp.dtb \
	sdm710-usbc-external-codec-cdp.dtb \
	sdm710-usbc-external-codec-mtp.dtb \
	sdm710-usbc-external-codec-pm660a-cdp.dtb \
	sdm710-usbc-external-codec-pm660a-mtp.dtb \
	sdm710-usbc-mtp.dtb \
	sdm710-usbc-pm660a-cdp.dtb \
	sdm710-usbc-pm660a-mtp.dtb

endif
endif # CONFIG_MACH_OPLUS_OP46B1

always		:= $(dtb-y)
subdir-y	:= $(dts-dirs)
clean-files    := *.dtb *.dtbo
