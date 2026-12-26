# SPDX-License-Identifier: GPL-2.0-only
#
# Optional ZWRT Level-2 Wi-Fi WOE Offload Adapter for MediaTek MT76 (`kmod-zte-npu-woe-mt76`)
# Default `n` (opt-in incremental package); zero dependency on `patches-7.3/`.

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-npu-woe-mt76
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-npu-woe-mt76
  SUBMENU:=Network Devices
  TITLE:=ZTE NPU Wi-Fi WOE Offload Adapter (MediaTek MT76)
  DEPENDS:=@TARGET_zte +kmod-zte-npu-native
  FILES:=$(PKG_BUILD_DIR)/zte-npu-woe-mt76.ko
  AUTOLOAD:=$(call AutoLoad,70,zte-npu-woe-mt76)
endef

define KernelPackage/zte-npu-woe-mt76/description
  Optional Level-2 MediaTek MT76 Wi-Fi Offload Engine (WOE) adapter binding
  strictly through zte-npu-native.ko exported zte_npu_ext_api.h symbols with
  zero dependency on patches-7.3/. Automatically manages MT76 wlan vport
  bindings via netdevice_notifier and drives SDT 0 WOE gate / SDT 12 STA BA.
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

$(eval $(call KernelPackage,zte-npu-woe-mt76))
