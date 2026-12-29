# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXEN G100P-17N3 (256M NAND, NoWiFi variant):
# PCIe, MSI, Wi-Fi, and WOE disabled to reduce power consumption; Wi-Fi drivers
# and packages excluded (FTTR optical drivers retained).

define Device/zte_g100p-17n3-256m-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g100p-17n3-256m
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100P-17N3
  DEVICE_VARIANT := 256M NAND NoWiFi
  DEVICE_DTS := zx279133-zte-g100p-17n3-256m-nowifi
  DEVICE_COMPAT_VERSION := 1.0
  DEVICE_COMPAT_MESSAGE := 256 MiB NAND single-system UBI layout (16 MiB kernel @ 0x1700000 + 213 MiB ubi @ 0x2700000)
  KERNEL_SIZE := 15360k
  IMAGES := sysupgrade.bin
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g100p-17n3-256m
endef
TARGET_DEVICES += zte_g100p-17n3-256m-nowifi
