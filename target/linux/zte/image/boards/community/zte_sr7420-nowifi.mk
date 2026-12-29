# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXSLC SR7420 (NoWiFi variant):
# PCIe, MSI, Wi-Fi (QCN9274 / WSI), and WOE disabled to reduce power
# consumption; Wi-Fi drivers and packages excluded.

define Device/zte_zxslc-sr7420-nowifi
  BOARD_NAME := zte_zx279133-sr7420
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXSLC SR7420
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279133-zte-sr7420-nowifi
  SUPPORTED_DEVICES := zte,zx279133-sr7420
  DEVICE_PACKAGES := $(ZTE_SR1010_COMMON_PACKAGES) \
	zte-sr1010-shared-overlay uboot-envtools \
	kmod-eeprom-at24 kmod-leds-zx279133-ledboard \
	luci-app-zte-fwslot luci-i18n-zte-fwslot-zh-cn
  KERNEL = kernel-bin | gzip | fit gzip $$(KDIR)/image-$$(firstword $$(DEVICE_DTS)).dtb
  IMAGES := $(if $(and $(SR7420_UBOOT_BIN),$(SR7420_HEADER_BIN)),sysupgrade.bin)
  IMAGE/sysupgrade.bin := sr7420-firmware
endef
TARGET_DEVICES += zte_zxslc-sr7420-nowifi
