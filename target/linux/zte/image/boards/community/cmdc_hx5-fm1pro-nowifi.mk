# SPDX-License-Identifier: GPL-2.0-only
#
# CMDC HX5-FM1Pro (NoWiFi variant):
# PCIe, MSI, WOE, and Wi-Fi power rails disabled to reduce power consumption;
# Wi-Fi drivers and packages excluded.

define Device/cmdc_hx5-fm1pro-nowifi
  $(Device/zte-zx279132-onu-syzygy)
  BOARD_NAME := cmdc_hx5-fm1pro
  DEVICE_VENDOR := CMDC
  DEVICE_MODEL := HX5-FM1Pro
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279132-cmdc-hx5-fm1pro-nowifi
  SUPPORTED_DEVICES := cmdc,hx5-fm1pro
endef
TARGET_DEVICES += cmdc_hx5-fm1pro-nowifi
