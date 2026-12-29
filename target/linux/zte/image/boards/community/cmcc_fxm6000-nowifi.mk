# SPDX-License-Identifier: GPL-2.0-only
#
# CMCC FXM6000 (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded (FTTR optical drivers retained).

define Device/cmcc_fxm6000-nowifi
  $(Device/zte-xgpon-onu-zxboot-ubi)
  BOARD_NAME := cmcc_fxm6000
  DEVICE_VENDOR := CMCC
  DEVICE_MODEL := FXM6000
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-cmcc-fxm6000-nowifi
  DEVICE_DTS_CONFIG := conf@01080481 conf@1080481 conf@01080440 conf@1080440 conf@133
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := cmcc,fxm6000
endef
TARGET_DEVICES += cmcc_fxm6000-nowifi
