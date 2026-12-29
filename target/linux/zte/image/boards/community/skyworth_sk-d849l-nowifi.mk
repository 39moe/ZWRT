# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D849L (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/skyworth_sk-d849l-nowifi
  $(Device/zte-xgpon-onu-zxboot-ubi)
  BOARD_NAME := skyworth_sk-d849l
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D849L
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-skyworth-sk-d849l-nowifi
  DEVICE_DTS_CONFIG := conf@133
  SUPPORTED_DEVICES := skyworth,sk-d849l
endef
TARGET_DEVICES += skyworth_sk-d849l-nowifi
