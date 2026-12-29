# SPDX-License-Identifier: GPL-2.0-only
#
# STAR SG659HZ (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/star_sg659hz-nowifi
  $(Device/zte-xgpon-onu-zxboot-ubi)
  BOARD_NAME := star_sg659hz
  DEVICE_VENDOR := STAR
  DEVICE_MODEL := SG659HZ
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-star-sg659hz-nowifi
  DEVICE_DTS_CONFIG := conf@00080009
  KERNEL = kernel-bin | lzma | fit lzma $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb | zte-onu-kernel-slot 0x600000 0000200000006000000080000000000000008000000060000000e00000000000 extra-header-crc
  KERNEL_SIZE := 5632k
  IMAGES :=
  DEVICE_PACKAGES := $(ZTE_ONU_COMMON_PACKAGES)
  SUPPORTED_DEVICES += star,sg659hz
endef
TARGET_DEVICES += star_sg659hz-nowifi
