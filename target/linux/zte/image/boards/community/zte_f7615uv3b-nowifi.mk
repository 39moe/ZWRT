# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615UV3b (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/zte_f7615uv3b-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_f7615uv3b
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615UV3b
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-f7615uv3b-nowifi
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7615uv3b zte,zxhn-f7615uv3b zte,f7615uv3
endef
TARGET_DEVICES += zte_f7615uv3b-nowifi
