# SPDX-License-Identifier: GPL-2.0-only
#
# Skyworth SK-D849N CU (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption.

define Device/skyworth_sk-d849n-cu-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := skyworth_sk-d849n-cu
  DEVICE_VENDOR := Skyworth
  DEVICE_MODEL := SK-D849N CU
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-skyworth-d849n-cu-nowifi
  KERNEL_SIZE := 22528k
  SUPPORTED_DEVICES += skyworth,sk-d849n-cu
endef
TARGET_DEVICES += skyworth_sk-d849n-cu-nowifi
