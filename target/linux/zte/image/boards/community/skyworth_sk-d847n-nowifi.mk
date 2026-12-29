# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D847N (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/skyworth_sk-d847n-nowifi
  $(Device/zte-xgpon-onu-zxboot-ubi)
  BOARD_NAME := skyworth_sk-d847n
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D847N
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-skyworth-sk-d847n-nowifi
  DEVICE_DTS_CONFIG := conf@133
  SUPPORTED_DEVICES := skyworth,sk-d847n
endef
TARGET_DEVICES += skyworth_sk-d847n-nowifi
