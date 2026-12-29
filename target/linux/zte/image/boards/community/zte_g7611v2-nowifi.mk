# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7611V2 (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded (FTTR optical drivers retained).

define Device/zte_g7611v2-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g7611v2
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7611V2
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-g7611v2-nowifi
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g7611v2 zte,zxhn-g7611v2
  IMAGES :=
endef
TARGET_DEVICES += zte_g7611v2-nowifi
