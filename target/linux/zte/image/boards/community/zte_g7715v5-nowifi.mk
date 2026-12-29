# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7715V5 (NoWiFi variant):
# PCIe, MSI, Wi-Fi, and WOE disabled to reduce power consumption; Wi-Fi drivers
# and packages excluded (FTTR optical drivers retained).

define Device/zte_g7715v5-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g7715v5
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7715V5
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-g7715v5-nowifi
  DEVICE_DTS_CONFIG := config-1
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g7715v5 zte,zxhn-g7715v5 zte,zx279133-g7715v5
endef
TARGET_DEVICES += zte_g7715v5-nowifi
