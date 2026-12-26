# SPDX-License-Identifier: GPL-2.0-only
#
# ZWRT Slot C Standard MediaTek WED (`mtk_soc_wed_ops`) & Programmable WOE
# Wi-Fi 6 (`MT7916`) + Wi-Fi 7 (`MT7993/7992/7996` EHT/MLO) + Track B (`QCA 32B`)
# Hardware Offload Provider (`kmod-zte-nnp-wed` & `zte-nnp-wed-diag` v3.0.0)

include $(TOPDIR)/rules.mk
include $(INCLUDE_DIR)/kernel.mk

PKG_NAME:=zte-nnp-wed
PKG_VERSION:=3.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define KernelPackage/zte-nnp-wed
  SUBMENU:=Wireless Drivers
  TITLE:=ZTE ZX279133/132 Standard WED & Programmable WOE Wi-Fi 6/7 Offload
  DEPENDS:=@TARGET_zte +kmod-zte-npu-native
  FILES:=$(PKG_BUILD_DIR)/zte-nnp-wed.ko
  AUTOLOAD:=$(call AutoLoad,34,zte-nnp-wed)
endef

define KernelPackage/zte-nnp-wed/description
  Clean-sheet standard Linux 7.3.10 `mtk_soc_wed_ops` hardware offload provider
  for ZTE ZX279133 (6-Ring multi-band WOE + TKPLA) and ZX279132 (dual-core WOE0/1
  + Lockstep CPU_DMAD), supporting Wi-Fi 6 (`MT7916`) and Wi-Fi 7 (`MT7993/7992/7996`
  Connac3 802.11be EHT/MLO) with Track B (`QCN9224/6224` 32B) lease reservation.
endef

define Package/zte-nnp-wed-diag
  SECTION:=utils
  CATEGORY:=Utilities
  TITLE:=ZTE NNP Standard WED/WOE Wi-Fi 6/7 Diagnostics & Conservation CLI
  DEPENDS:=@TARGET_zte
endef

include $(INCLUDE_DIR)/kernel-defaults.mk

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/cli
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) ./cli/* $(PKG_BUILD_DIR)/cli/
endef

define Build/Compile
	$(KERNEL_MAKE) M="$(PKG_BUILD_DIR)" \
		ZTE_EXT_INC="$(STAGING_DIR)/usr/include/zte" \
		KBUILD_EXTRA_SYMBOLS="$(PKG_SYMVERS_DIR)/zte-npu-native.symvers" \
		modules
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/cli/zte-nnp-wed-diag \
		$(PKG_BUILD_DIR)/cli/zte_nnp_wed_diag.c
endef

define Build/InstallDev
	$(INSTALL_DIR) $(1)/usr/include/zte $(1)/usr/share/zte-nnp-wed
	$(INSTALL_DATA) $(PKG_BUILD_DIR)/zte_nnp_woe_provider.h $(1)/usr/include/zte/
	if [ -f "$(PKG_SYMVERS_DIR)/zte-nnp-wed.symvers" ]; then $(INSTALL_DATA) "$(PKG_SYMVERS_DIR)/zte-nnp-wed.symvers" $(1)/usr/share/zte-nnp-wed/Module.symvers; fi
endef

define Package/zte-nnp-wed-diag/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/cli/zte-nnp-wed-diag $(1)/usr/sbin/zte-nnp-wed-diag
endef

$(eval $(call KernelPackage,zte-nnp-wed))
$(eval $(call BuildPackage,zte-nnp-wed-diag))
