# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Firmware Matrix (NNP v3.4.0)
# Ships three side-by-side dual-chip (`zx279133` & `zx279132`) V2 firmware trees:
#   1. `/lib/firmware/zte/v2-slota/<chip>/`    (V2 Slot-A baseline: nnp.bin, nnp-eth.bin, probe + golden JSON + SHA256SUMS)
#   2. `/lib/firmware/zte/v2-xlate/<chip>/`    (V2 ABI 2.4 NAT46/NAT64 uncompressed + probe + golden JSON + SHA256SUMS)
#   3. `/lib/firmware/zte/v2-xlate-mc/<chip>/` (V2 ABI 2.4 NAT46/NAT64 m10 compressed + probe + golden JSON + SHA256SUMS)

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-npu-native-firmware
PKG_VERSION:=3.4.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-npu-native-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 NNP V2 Slot-A + NAT46/NAT64 (v2-xlate & v2-xlate-mc) Firmware Matrix
endef

define Package/zte-npu-native-firmware/description
  Formally verified dual-chip PPU microcode distribution for kmod-zte-npu-native
  across ZX279133 and ZX279132: includes default V2 Slot-A baseline
  (/lib/firmware/zte/v2-slota/<chip>/), ABI 2.4 NAT46/NAT64 uncompressed track
  (/lib/firmware/zte/v2-xlate/<chip>/), and ABI 2.4 NAT46/NAT64 m10 compressed
  track (/lib/firmware/zte/v2-xlate-mc/<chip>/) with silicon probes and SHA256SUMS.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

NNP_V2_SLOTA_DIST_DIR:=$(TOPDIR)/../../npu-sdk/dist/v2-slota
NNP_V2_XLATE_DIST_DIR:=$(TOPDIR)/../../npu-sdk/dist/v2-xlate
NNP_V2_XLATE_MC_DIST_DIR:=$(TOPDIR)/../../npu-sdk/dist/v2-xlate-mc
PKG_FILE_DEPENDS:=$(NNP_V2_SLOTA_DIST_DIR) $(NNP_V2_XLATE_DIST_DIR) $(NNP_V2_XLATE_MC_DIST_DIR)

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
	$(INSTALL_DIR) $(1)/lib/firmware/zte/v2-xlate/zx279133 $(1)/lib/firmware/zte/v2-xlate/zx279132
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279133/nnp.bin $(1)/lib/firmware/zte/v2-xlate/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279133/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279133/nnp-probe-v2-xlate.bin $(1)/lib/firmware/zte/v2-xlate/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279133/nnp-probe-v2-xlate-golden.json $(1)/lib/firmware/zte/v2-xlate/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279133/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279132/nnp.bin $(1)/lib/firmware/zte/v2-xlate/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279132/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279132/nnp-probe-v2-xlate.bin $(1)/lib/firmware/zte/v2-xlate/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279132/nnp-probe-v2-xlate-golden.json $(1)/lib/firmware/zte/v2-xlate/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_DIST_DIR)/zx279132/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate/zx279132/
	$(INSTALL_DIR) $(1)/lib/firmware/zte/v2-xlate-mc/zx279133 $(1)/lib/firmware/zte/v2-xlate-mc/zx279132
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp-probe-v2-xlate.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp-probe-v2-xlate-golden.json $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp-probe-v2-xlate.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp-probe-v2-xlate-golden.json $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
endef

$(eval $(call BuildPackage,zte-npu-native-firmware))
