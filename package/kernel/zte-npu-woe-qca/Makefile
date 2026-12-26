# SPDX-License-Identifier: GPL-2.0-only
#
# Optional ZWRT Level-2 Wi-Fi WOE Offload Adapter for Qualcomm QCA/ath11k/ath12k (`kmod-zte-npu-woe-qca`)
# Default `n` (opt-in incremental package); zero dependency on `patches-7.3/`.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-npu-woe-qca
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-npu-woe-qca
  SUBMENU:=Network Devices
  TITLE:=ZTE NPU Wi-Fi WOE Offload Adapter (Qualcomm QCA/ath11k/ath12k)
  DEPENDS:=@TARGET_zte +kmod-zte-npu-native
  FILES:=$(PKG_BUILD_DIR)/zte-npu-woe-qca.ko
  AUTOLOAD:=$(call AutoLoad,70,zte-npu-woe-qca)
endef

define KernelPackage/zte-npu-woe-qca/description
  Optional Level-2 Qualcomm QCA/ath11k/ath12k Wi-Fi Offload Engine (WOE)
  adapter stub binding strictly through zte-npu-native.ko exported
  zte_npu_ext_api.h symbols with zero dependency on patches-7.3/.
endef

include $(INCLUDE_DIR)/kernel-defaults.mk

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	if [ ! -f "$(STAGING_DIR)/usr/include/zte/zte_npu_ext_api.h" ] && \
	   [ -f "$(TOPDIR)/package/kernel/zte-npu-native/src/zte_npu_ext_api.h" ]; then \
		mkdir -p $(PKG_BUILD_DIR)/include/zte; \
		$(CP) $(TOPDIR)/package/kernel/zte-npu-native/src/zte_npu_ext_api.h \
			$(PKG_BUILD_DIR)/include/zte/; \
	fi
endef

define Build/Compile
	$(KERNEL_MAKE) \
		M="$(PKG_BUILD_DIR)" \
		ZTE_NPU_INC="$(STAGING_DIR)/usr/include" \
		$(if $(wildcard $(PKG_SYMVERS_DIR)/zte-npu-native.symvers),,$(if $(wildcard $(STAGING_DIR)/usr/share/zte-npu-native/Module.symvers),KBUILD_EXTRA_SYMBOLS="$(wildcard $(PKG_SYMVERS_DIR)/*.symvers) $(STAGING_DIR)/usr/share/zte-npu-native/Module.symvers")) \
		modules
endef

$(eval $(call KernelPackage,zte-npu-woe-qca))
