# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-ops
PKG_VERSION:=1.0.0
PKG_RELEASE:=2
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-ops
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZWRT operations toolkit for ZX279133/ZX279132
  DEPENDS:=@TARGET_zte +zte-core +libubus +libubox
endef

define Package/zte-ops/description
  On-device operations toolkit built on the ZX279133/ZX279132 NPU exports:
  NPU acceleration path diagnosis (hardware flow table joined with conntrack),
  hardware-accounted per-client/app traffic ledger with quota enforcement,
  PON optical health sampling/trend/alerts, sanitized diagnostics bundle,
  and an automatic observation-to-enforcement policy loop (audit admission
  quarantine, audit rule hits and monthly quota -> SQM mac_policy).

  Only zte-core is a hard dependency.  Integration with zte-audit,
  sqm-npu-policy, npu-qos and zte-pon-tools is optional and detected at
  runtime; the periodic daemon and PON polling are disabled by default.
endef

define Package/zte-ops/conffiles
/etc/config/zte_ops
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
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/config $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-ops $(1)/usr/sbin/zte-ops
	$(INSTALL_CONF) ./files/zte_ops.config $(1)/etc/config/zte_ops
	$(INSTALL_BIN) ./files/zte-ops.init $(1)/etc/init.d/zte-ops
endef

$(eval $(call BuildPackage,zte-ops))
