# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Firmware (NNP v3.4.0, m10 Math-Compressed)
# Ships the single final dual-chip (`zx279133` & `zx279132`) V2-XLATE-MC runtime tree:
#   `/lib/firmware/zte/v2-xlate-mc/<chip>/{nnp.bin,nnp-eth.bin,SHA256SUMS}`

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-npu-native-firmware
PKG_VERSION:=3.4.0
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-npu-native-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 NNP V2 m10 Compressed Runtime Firmware (v2-xlate-mc)
endef

define Package/zte-npu-native-firmware/description
  Formally verified dual-chip m10 mathematically compressed PPU microcode runtime
  distribution for kmod-zte-npu-native across ZX279133 and ZX279132
  (/lib/firmware/zte/v2-xlate-mc/<chip>/{nnp.bin,nnp-eth.bin,SHA256SUMS}),
  covering full NAT44/NAPT66/PPPoE/PON/Wi-Fi 0-CPU/SQM/ZOAF/NAT46/NAT64.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

NNP_V2_XLATE_MC_DIST_DIR:=$(CURDIR)/flies/v2-xlate-mc
PKG_FILE_DEPENDS:=$(NNP_V2_XLATE_MC_DIST_DIR)

define Package/zte-npu-native-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/zte/v2-xlate-mc/zx279133 $(1)/lib/firmware/zte/v2-xlate-mc/zx279132
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279133/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate-mc/zx279133/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/nnp-eth.bin $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
	$(INSTALL_DATA) $(NNP_V2_XLATE_MC_DIST_DIR)/zx279132/SHA256SUMS $(1)/lib/firmware/zte/v2-xlate-mc/zx279132/
endef

$(eval $(call BuildPackage,zte-npu-native-firmware))
