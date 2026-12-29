# SPDX-License-Identifier: GPL-2.0-only
#
# ZTE ZXHN F7615TV3 (China Telecom Wi-Fi 6 PON gateway, HW V3.0, vid=142):
#  - ZX279133 (133s Secure Boot, dual Cortex-A53), 512 MiB DDR (dedicated
#    32 MiB Wi-Fi WOE offload @ 0x93000000 + 576 KiB EL3 secmon @ 0x9ff70000),
#    256 MiB SPI-NAND (SPI-NAND S35ML02G300 on the tested unit: 128 KiB
#    eraseblock, 2 KiB page, 128 B OOB, 0 bad blocks).
#    OEM partition map is identical to the sister F7615MV3 and fully
#    preserved read-only (u-boot 3M / others 2M / parameter tags 2M /
#    wlan 2M / usercfg 8M / middle 6M) plus the trailing 1 MiB bbt_reserved;
#    ZWRT occupies 16 MiB raw FIT kernel @ 0x01700000 + 216 MiB shared
#    dynamic UBI @ 0x02700000.
#  - 1x 2.5G at MDIO0 PHY1 (this BOM reports the ZTE-branded ZX279051-class
#    C45 PHY, 2500base-x, hardware reset on gpio1.0; sibling RTL8221B/8226B
#    batches are handled by the same Clause 45 binding) + 3x 1G
#    (internal GE PHYs 0xb..0xd) + 1x exposed USB port.
#  - MediaTek MT7916 Wi-Fi 6 DBDC on dual PCIe HIF (0x790a + 0x7906) via
#    OpenWrt native mac80211/mt76 (kmod-mt7915e). The factory "wlan"
#    partition is read-only to ZWRT; zte-wlan-caldata extracts the MT7916
#    calibration dump from it at boot.
#  - Front panel: 5 lamps (power gpio0.5, LOS gpio4.2, WAN gpio4.3,
#    WLAN gpio4.4, storage/USB gpio4.5, all active low) plus a single RESET
#    key on gpio0.0, every one verified one-by-one on live hardware
#    (single-pin sysfs drive, panel observed per pin).
#
# Persistent nand-ubi layout: inherits Device/zte-xgpon-onu-nand-ubi, which
# emits both initramfs.itb and squashfs sysupgrade.bin (sysupgrade-tar with
# ubi0:rootfs + ubi0:rootfs_data on the shared dynamic UBI volume).

define Device/zte_f7615tv3
  $(Device/zte-xgpon-onu-nand-ubi)
  DEVICE_VENDOR := ZTE
  DEVICE_MODEL := ZXHN F7615TV3
  DEVICE_DTS := zx279133-zte-f7615tv3
  KERNEL_SIZE := 16384k
  DEVICE_PACKAGES += \
	kmod-mt7915e \
	kmod-mt7916-firmware \
	kmod-zte-nnp-wed \
	zte-nnp-wed-diag \
	wpad-openssl \
	zte-wlan-caldata \
	$(ZTE_WIFI_MESH_PACKAGES)
  SUPPORTED_DEVICES := zte,f7615tv3 zte,zxhn-f7615tv3
endef
TARGET_DEVICES += zte_f7615tv3
