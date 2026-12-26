# SPDX-License-Identifier: GPL-2.0-only
#
# Unified De-OEM V2-SlotA + V2-XLATE Native Bare-Metal NPU Driver (`kmod-zte-npu-native` v3.1.0)
# Single AutoLoad module (`zte-npu-native.ko`, default `v2-slota` ABI 2.2/2.3 + runtime switchable
# `v2-xlate` / `v2-xlate-mc` ABI 2.4 NAT46/NAT64 dual-track) supporting ZX279133 & ZX279132 via
# 1 `zv2_chip_caps` table and boot-time DTS selection.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-npu-native
PKG_VERSION:=3.1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-npu-native
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279133/132 Unified V2-SlotA & V2-XLATE (NAT46/NAT64) Native NPU Driver
  DEPENDS:=@TARGET_zte +kmod-phylink +kmod-nf-flow +kmod-nft-offload +zte-npu-native-firmware
  FILES:=$(PKG_BUILD_DIR)/zte-npu-native.ko
  AUTOLOAD:=$(call AutoLoad,30,zte-npu-native,1)
endef

define KernelPackage/zte-npu-native/description
  Unified clean-sheet C11 bare-metal NPU driver (`zte-npu-native.ko`) supporting
  V2-SlotA baseline plus runtime-switchable V2-XLATE / V2-XLATE-MC ABI 2.4
  (NAT46 464XLAT/SIIT/MAP-T & stateful RFC 6146 /96 NAT64 via IOCTL 0x10/0x11
  and 5s SMMU0 dual-AF OR aging), 3 dynamic PPU hook anchors in PC [4096..8176),
  `/dev/zte-npu-v2`, `/dev/zte-pon`, and M2 WOE/USB ext API.
endef

include $(INCLUDE_DIR)/kernel-defaults.mk

NNP_V2_C11_DIR:=$(TOPDIR)/../../npu-sdk/nnp/c11/v2
PKG_FILE_DEPENDS:=$(NNP_V2_C11_DIR)

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/generated/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/include/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/src/*.c $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/kmod/*.h $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/kmod/*.c $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" modules
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/zte $(1)/usr/include/linux $(1)/usr/share/zte-npu-native
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_npu_v2_uapi.h $(1)/usr/include/zte/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_npu_ext_api.h $(1)/usr/include/zte/
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_pon_uapi.h $(1)/usr/include/zte/zte_pon.h
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_pon_uapi.h $(1)/usr/include/linux/zte_pon.h
	if [ -f "$(PKG_SYMVERS_DIR)/zte-npu-native.symvers" ]; then $(INSTALL_DATA) "$(PKG_SYMVERS_DIR)/zte-npu-native.symvers" $(1)/usr/share/zte-npu-native/Module.symvers; fi
endef

$(eval $(call KernelPackage,zte-npu-native))
