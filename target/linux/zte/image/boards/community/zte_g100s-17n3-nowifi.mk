# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXEN G100S/G100P-17N3 (512M NAND, NoWiFi variant):
# PCIe, MSI, Wi-Fi, and WOE disabled to reduce power consumption; Wi-Fi drivers
# and packages excluded (FTTR optical drivers retained).

define Device/zte_g100s-17n3-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g100s-17n3
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100S/G100P-17N3
  DEVICE_VARIANT := 512M NAND NoWiFi
  DEVICE_DTS := zx279133-zte-g100s-17n3-nowifi
  DEVICE_COMPAT_VERSION := 2.0
  DEVICE_COMPAT_MESSAGE := 464 MiB single-system UBI layout (16 MiB kernel @ 0x1c00000 + 464 MiB ubi @ 0x2c00000)
  KERNEL_SIZE := 15360k
  IMAGES :=
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	zte-fttrd \
	luci-app-zte-fttr
  SUPPORTED_DEVICES := zte,g100s-17n3 zte,zxen-g100s-17n3
endef
TARGET_DEVICES += zte_g100s-17n3-nowifi
