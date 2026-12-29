# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G100 (512M NAND, NoWiFi variant):
# PCIe, MSI, Wi-Fi, WOE, and Wi-Fi power rails disabled to reduce power
# consumption; Wi-Fi / WED drivers and packages excluded.

define Device/zte_g100-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_g100
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G100
  DEVICE_VARIANT := 512M NAND NoWiFi
  DEVICE_DTS := zx279132-zte-g100-nowifi
  DEVICE_DTS_CONFIG := conf@132SG
  BLOCKSIZE := 256k
  PAGESIZE := 4096
  KERNEL_SIZE := 16384k
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  DEVICE_PACKAGES += \
	luci-app-sfp \
	luci-i18n-sfp-zh-cn
  SUPPORTED_DEVICES := zte,g100 zte,zxhn-g100
endef
TARGET_DEVICES += zte_g100-nowifi
