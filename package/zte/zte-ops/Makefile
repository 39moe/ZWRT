# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-ops
PKG_VERSION:=1.0.0
PKG_RELEASE:=3
PKG_FILE_DEPENDS:=$(CURDIR)/src
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-ops
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZWRT read-only diagnostics for ZX279133/ZX279132
  DEPENDS:=@TARGET_zte +zte-core +libubus +libubox
endef

define Package/zte-ops/description
  Read-only on-device diagnostics built on the ZX279133/ZX279132 NPU exports:
  NPU acceleration path diagnosis (hardware flow table joined with conntrack),
  a tmpfs-backed per-client traffic ledger read from SQM hardware counters,
  and a sanitized diagnostics bundle for support.  Nothing modifies UCI,
  SQM/NPU rules or flash; no daemon is installed and optional integrations
  (zte-audit, sqm-npu-policy, npu-qos, zte-pon-tools) are detected at runtime.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		LD_CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		CPPFLAGS="$(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/zte-ops/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-ops $(1)/usr/sbin/zte-ops
endef

$(eval $(call BuildPackage,zte-ops))
