# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Firmware (NNP v3.4.0)
# Ships the unified dual-chip (`zx279133` & `zx279132`) NNP runtime tree:
#   `/lib/firmware/nnp/<chip>/{nnp.bin,nnp-eth.bin,SHA256SUMS}`

include $(TOPDIR)/rules.mk

PKG_NAME:=nnp-firmware
PKG_VERSION:=3.4.0
PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/nnp-firmware
  SECTION:=firmware
  CATEGORY:=Firmware
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 NNP Compressed Runtime Firmware
endef

define Package/nnp-firmware/description
  Formally verified dual-chip m10 mathematically compressed PPU microcode runtime
  distribution for kmod-nnp across ZX279133 and ZX279132
  (/lib/firmware/nnp/<chip>/{nnp.bin,nnp-eth.bin,SHA256SUMS}),
  covering full NAT44/NAPT66/PPPoE/PON/Wi-Fi 0-CPU/SQM/ZOAF/NAT46/NAT64.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
endef

define Build/Compile
endef

NNP_DIST_DIR:=$(CURDIR)/files/nnp
PKG_FILE_DEPENDS:=$(NNP_DIST_DIR)

define Package/nnp-firmware/install
	$(INSTALL_DIR) $(1)/lib/firmware/nnp/zx279133 $(1)/lib/firmware/nnp/zx279132
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279133/nnp.bin $(1)/lib/firmware/nnp/zx279133/
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279133/nnp-eth.bin $(1)/lib/firmware/nnp/zx279133/
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279133/SHA256SUMS $(1)/lib/firmware/nnp/zx279133/
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279132/nnp.bin $(1)/lib/firmware/nnp/zx279132/
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279132/nnp-eth.bin $(1)/lib/firmware/nnp/zx279132/
	$(INSTALL_DATA) $(NNP_DIST_DIR)/zx279132/SHA256SUMS $(1)/lib/firmware/nnp/zx279132/
endef

$(eval $(call BuildPackage,nnp-firmware))
