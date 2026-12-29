# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G100L (China Unicom, NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded (FTTR optical drivers retained).

define Device/zte_g100l-cu-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g100l-cu
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G100L
  DEVICE_VARIANT := China Unicom NoWiFi
  DEVICE_DTS := zx279133-zte-g100l-cu-nowifi
  KERNEL_SIZE := 16384k
  IMAGES :=
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g100l-cu zte,zxhn-g100l-cu
endef
TARGET_DEVICES += zte_g100l-cu-nowifi
