# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXEN G100S-17N3 / G100P-17N3 with 512 MiB SPI-NAND (FTTR Wi-Fi 7 gateway):
#  - ZX279133 (133s, dual Cortex-A53, capped at 1.2 GHz), 512 MiB DDR3,
#    512 MiB SPI-NAND (256 KiB PEB): 16 MiB raw FIT kernel @ 0x01c00000 +
#    464 MiB shared dynamic UBI @ 0x02c00000; u-boot/others/parameter tags/
#    wlan/usercfg/dbus stay read-only, single U-Boot env @ 0x300000.
#  - 1x 2.5G RTL8226B behind the ZX279201 companion (lan1) + 4x 1G
#    (lan2..lan5), XG-PON GN28L95 upstream BoB on SoC I2C0.
#  - FTTR master: ZX279201 GPON mini-OLT + UX3326S BoB (zte-fttrd).
#  - MediaTek MT7993 Wi-Fi 7 (mt7996e), caldata from JFFS2 "wlan".
#
# The device name, DT compatible, compat version 2.0, SUPPORTED_DEVICES and
# the flash layout match the Heroicus ZWRT-G100S-17N3 464 MiB builds, so the
# two firmwares can sysupgrade to each other (use -n across them).
# U-Boot reads 0xf00000 bytes of the kernel partition: KERNEL_SIZE 15360k
# leaves 1 MiB (4 PEBs) for bad blocks.

define Device/zte_g100s-17n3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100S/G100P-17N3
  DEVICE_VARIANT := 512M NAND
  DEVICE_DTS := zx279133-zte-g100s-17n3
  DEVICE_COMPAT_VERSION := 2.0
  DEVICE_COMPAT_MESSAGE := 464 MiB single-system UBI layout (16 MiB kernel @ 0x1c00000 + 464 MiB ubi @ 0x2c00000)
  KERNEL_SIZE := 15360k
  DEVICE_PACKAGES += \
	kmod-zte-zx279201 \
	kmod-mt7996e \
	kmod-mt7990-firmware \
	kmod-zte-nnp-wed \
	zte-nnp-wed-diag \
	zte-wlan-caldata \
	wpad-openssl \
	iw \
	iwinfo \
	zte-fttrd \
	luci-app-zte-fttr \
	$(ZTE_WIFI_MESH_PACKAGES)
  IMAGES :=
  SUPPORTED_DEVICES := zte,g100s-17n3 zte,zxen-g100s-17n3
endef
TARGET_DEVICES += zte_g100s-17n3
