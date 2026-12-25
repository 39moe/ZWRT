# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Firmware Matrix (NNP v3.3.0)
# Ships six side-by-side dual-chip (`zx279133` & `zx279132`) firmware trees:
#   1. `/lib/firmware/zte/<chip>/`         (V1 sealed baseline: 7 bases + 11 .nnp + SHA256SUMS = 19 files)
#   2. `/lib/firmware/zte/mc/<chip>/`      (V1 math-compressed: 7 bases + 11 .nnp + SHA256SUMS = 19 files)
#   3. `/lib/firmware/zte/slota/<chip>/`   (V1 Slot-A synced:   7 bases + 11 .nnp + SHA256SUMS = 19 files)
#   4. `/lib/firmware/zte/v2/<chip>/`      (V2 static-LTO baseline: nnp.bin, nnp-eth.bin, probe + SHA256SUMS)
#   5. `/lib/firmware/zte/v2-mc/<chip>/`   (V2 math-compressed:     nnp.bin, nnp-eth.bin, probe + SHA256SUMS)
#   6. `/lib/firmware/zte/v2-slota/<chip>/` (V2 ABI 2.2 Slot-A sync: nnp.bin, nnp-eth.bin, probe + SHA256SUMS)

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-npu-native-firmware
PKG_VERSION:=3.3.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-npu-native-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 NNP V1/V2 Baseline, Compressed & Slot-A Sync Firmware Matrix
endef

define Package/zte-npu-native-firmware/description
  Formally verified six-track PPU microcode distribution for kmod-zte-npu-native,
  zte-npu-native-v2, zte-npu-native-v2-mc, and zte-npu-native-v2-slota across
  ZX279133 and ZX279132: includes V1 baseline (/lib/firmware/zte/<chip>/),
  V1 math-compressed (/lib/firmware/zte/mc/<chip>/), V1 Slot-A synced
  (/lib/firmware/zte/slota/<chip>/), V2 static-LTO baseline
  (/lib/firmware/zte/v2/<chip>/), V2 math-compressed (/lib/firmware/zte/v2-mc/<chip>/),
  and V2 ABI 2.2 Slot-A synced (/lib/firmware/zte/v2-slota/<chip>/) with SHA256SUMS.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

NNP_V2_SLOTA_DIST_DIR:=$(TOPDIR)/../../npu-sdk/dist/v2-slota
PKG_FILE_DEPENDS:=$(NNP_V2_SLOTA_DIST_DIR)

define Package/zte-npu-native-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/zte/v2-slota/zx279133 $(1)/lib/firmware/zte/v2-slota/zx279132
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279133/nnp.bin $(1)/lib/firmware/zte/v2-slota/zx279133/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279133/nnp-eth.bin $(1)/lib/firmware/zte/v2-slota/zx279133/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279133/nnp-probe-v2-slota.bin $(1)/lib/firmware/zte/v2-slota/zx279133/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279133/*.json $(1)/lib/firmware/zte/v2-slota/zx279133/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279133/SHA256SUMS $(1)/lib/firmware/zte/v2-slota/zx279133/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279132/nnp.bin $(1)/lib/firmware/zte/v2-slota/zx279132/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279132/nnp-eth.bin $(1)/lib/firmware/zte/v2-slota/zx279132/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279132/nnp-probe-v2-slota.bin $(1)/lib/firmware/zte/v2-slota/zx279132/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279132/*.json $(1)/lib/firmware/zte/v2-slota/zx279132/
	$(INSTALL_DATA) $(NNP_V2_SLOTA_DIST_DIR)/zx279132/SHA256SUMS $(1)/lib/firmware/zte/v2-slota/zx279132/
endef

$(eval $(call BuildPackage,zte-npu-native-firmware))
