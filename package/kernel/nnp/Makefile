# SPDX-License-Identifier: GPL-2.0-only
#
# Unified Native Bare-Metal NNP Driver (`kmod-nnp` v3.1.0)
# Single AutoLoad module (`nnp.ko`) supporting ZX279133 & ZX279132 via
# unified `nnp_chip_caps` table and boot-time DTS selection.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=nnp
PKG_VERSION:=3.1.0
PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/nnp
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133/132 Unified Native NNP Driver (NAT44/NAPT66/NAT46/NAT64)
  DEPENDS:=@TARGET_zte +kmod-phylink +kmod-nf-flow +kmod-nft-offload +nnp-firmware
  FILES:=$(PKG_BUILD_DIR)/nnp.ko
  AUTOLOAD:=$(call AutoLoad,30,nnp,1)
endef

define KernelPackage/nnp/description
  Unified clean-sheet C11 bare-metal NNP driver (`nnp.ko`) supporting
  NAT44/NAPT66/PPPoE/PON/Wi-Fi 0-CPU/SQM/ZOAF plus ABI 2.4 NAT46/NAT64
  (via IOCTL 0x10/0x11 and 5s SMMU0 dual-AF OR aging), 3 dynamic PPU hook
  anchors in PC [4096..8176), `/dev/nnp`, `/dev/zte-pon`, and WOE/USB ext API.
endef

include $(INCLUDE_DIR)/kernel-defaults.mk

NNP_C11_DIR:=$(TOPDIR)/../../npu-sdk/nnp/c11/nnp
PKG_FILE_DEPENDS:=$(NNP_C11_DIR)

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) $(NNP_C11_DIR)/generated/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_C11_DIR)/include/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_C11_DIR)/src/*.c $(PKG_BUILD_DIR)/
	$(CP) $(NNP_C11_DIR)/kmod/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_C11_DIR)/kmod/*.c $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/zte $(1)/usr/include/linux $(1)/usr/share/nnp
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/nnp_uapi.h $(1)/usr/include/zte/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/nnp_ext_api.h $(1)/usr/include/zte/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_pon_uapi.h $(1)/usr/include/zte/zte_pon.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_pon_uapi.h $(1)/usr/include/linux/zte_pon.h
	if [ -f "$(PKG_SYMVERS_DIR)/nnp.symvers" ]; then $(INSTALL_DATA) "$(PKG_SYMVERS_DIR)/nnp.symvers" $(1)/usr/share/nnp/Module.symvers; fi
endef

define KernelPackage/nnp/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) ./files/nnp_direct_ft_selftest.sh $(1)/usr/sbin/nnp_direct_ft_selftest.sh
endef

$(eval $(call KernelPackage,nnp))
