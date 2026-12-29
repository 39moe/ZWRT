# SPDX-License-Identifier: GPL-2.0-only
#
# CMDC DCMG150 (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded (FTTR optical drivers retained).

define Device/cmdc_dcmg150-nowifi
  $(Device/zte-xgpon-onu-zxboot-ubi)
  BOARD_NAME := cmdc_dcmg150
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := DCMG150
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-cmdc-dcmg150-nowifi
  ZTE_ONU_HEADER_LAYOUT := dcmg150
  DEVICE_DTS_CONFIG := conf@02080002 conf@2080002 conf@00080002 conf@00180491 conf@180491 conf@00180191 conf@180191 conf@133
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-i2c-gpio \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := cmdc,dcmg150
endef
TARGET_DEVICES += cmdc_dcmg150-nowifi
