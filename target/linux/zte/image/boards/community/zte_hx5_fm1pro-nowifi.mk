# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN HX5-FM1Pro (NoWiFi variant):
# PCIe, MSI, WOE, and Wi-Fi power rails disabled to reduce power consumption;
# Wi-Fi drivers and packages excluded.

define Device/zte_hx5_fm1pro-nowifi
  $(Device/zte-xgpon-onu-nand-ubi)
  BOARD_NAME := zte_hx5-fm1pro
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN HX5-FM1Pro
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279132-zte-hx5-fm1pro-nowifi
  DEVICE_DTS_CONFIG := conf@132SG
  KERNEL_SIZE := 40960k
  KERNEL_INITRAMFS = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb with-initrd
  KERNEL = kernel-bin | gzip | fit-64bit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  SUPPORTED_DEVICES := zte,hx5-fm1pro
endef
TARGET_DEVICES += zte_hx5_fm1pro-nowifi
