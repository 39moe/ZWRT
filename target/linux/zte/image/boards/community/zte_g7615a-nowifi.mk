# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN G7615A (NoWiFi variant):
# PCIe, MSI, and WOE disabled to reduce power consumption; Wi-Fi drivers and
# packages excluded.

define Device/zte_g7615a-nowifi
  $(Device/zte-zx279132-onu-syzygy)
  BOARD_NAME := zte_g7615a
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN G7615A
  DEVICE_VARIANT := NoWiFi
  DEVICE_DTS := zx279132-zte-g7615a-nowifi
  DEVICE_PACKAGES += \
	kmod-leds-zx279133-sr
  SUPPORTED_DEVICES := zte,g7615a zte,zxhn-g7615a
endef
TARGET_DEVICES += zte_g7615a-nowifi
