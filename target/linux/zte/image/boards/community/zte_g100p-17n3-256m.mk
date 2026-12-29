# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXEN G100P-17N3 with 256 MiB SPI-NAND (HeYangTek HYF2GQ4UTACAE), vid=10.
# Same board/hardware as the G100S/G100P-17N3; only the flash and layout differ:
#  - 2 KiB page, 128 KiB PEB, 128 B OOB
#  - kernel 16 MiB @ 0x01700000; ubi 213 MiB @ 0x02700000..0x0fc00000
#  - first 23 MiB and last 4 MiB stay untouched; all stock partitions including
#    u-boot-env are read-only, matching the G100S-17N3 baseline.

define Device/zte_g100p-17n3-256m
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXEN G100P-17N3
  DEVICE_VARIANT := 256M NAND
  DEVICE_DTS := zx279133-zte-g100p-17n3-256m
  DEVICE_COMPAT_VERSION := 1.0
  DEVICE_COMPAT_MESSAGE := 256 MiB NAND single-system UBI layout (16 MiB kernel @ 0x1700000 + 213 MiB ubi @ 0x2700000)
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
  IMAGES := sysupgrade.bin
  SUPPORTED_DEVICES := zte,g100p-17n3-256m
endef
TARGET_DEVICES += zte_g100p-17n3-256m
