# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7606V6 (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded (FTTR optical drivers and LED driver retained).

define Device/zte_g7606v6-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g7606v6
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7606V6
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-g7606v6-nowifi
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-leds-zx279133-sr \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g7606v6 zte,zxhn-g7606v6
endef
TARGET_DEVICES += zte_g7606v6-nowifi
