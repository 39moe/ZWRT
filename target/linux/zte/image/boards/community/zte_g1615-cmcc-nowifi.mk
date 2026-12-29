# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G1615 CMCC (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/zte_g1615-cmcc-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g1615-cmcc
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G1615 CMCC
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-g1615-cmcc-nowifi
  KERNEL_SIZE := 16384k
  SUPPORTED_DEVICES := zte,g1615-cmcc zte,zxhn-g1615-cmcc
endef
TARGET_DEVICES += zte_g1615-cmcc-nowifi
