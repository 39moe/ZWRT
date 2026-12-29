# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615MV30 (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/zte_f7615mv30-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_f7615mv30
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615MV30
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-f7615mv30-nowifi
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,f7615mv30 zte,zxhn-f7615mv30
endef
TARGET_DEVICES += zte_f7615mv30-nowifi
