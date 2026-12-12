# SPDX-License-Identifier: GPL-2.0-only
#
# zte-audit - ZWRT network behaviour audit daemon (P1)
#
# Contract: _review/audit/CONTRACT-P1.md (frozen v1)
#   - kernel side: patches 738/739 provide the 4096-entry audit ring and
#     ZTE_SQM_AUDIT_INFO/GET/SET ioctls on /dev/zx279133-ctl
#   - this package: userspace daemon, ubus object "zte.audit", CSV export
#   - P1 does not link libcrypto (QUIC Initial decryption is P2)

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-audit
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=OpenWrt ZTE Port <dev@openwrt.org>
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files

include $(INCLUDE_DIR)/package.mk

define Package/zte-audit
  SECTION:=net
  CATEGORY:=Network
  TITLE:=ZWRT network behaviour audit daemon (TLS/HTTP/DNS first-packet audit)
  DEPENDS:=@TARGET_zte_zx279133 +libubox +libubus +libblobmsg-json +libjson-c +libopenssl
endef

define Package/zte-audit/description
  User space consumer of the SQM/NPU first-packet audit ring.  Keeps a
  4096 entry enriched in-memory ring (terminal MAC/IP/hostname, app/group,
  SNI/Host/QNAME, engine, action), exposes it through the ubus object
  "zte.audit" (status/list/devices/export/clear/rename/config_get/
  config_set), writes CSV exports to /tmp and hot-applies the audit engine
  switches through the ZTE_SQM_AUDIT_SET ioctl.  Pure memory, no disk
  persistence in P1.
endef

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)
	$(CP) ./src/* $(PKG_BUILD_DIR)/
endef

define Build/Compile
	$(MAKE) -C $(PKG_BUILD_DIR) \
		CC="$(TARGET_CC)" \
		CFLAGS="$(TARGET_CFLAGS)" \
		CPPFLAGS="$(TARGET_CPPFLAGS)" \
		LDFLAGS="$(TARGET_LDFLAGS)"
endef

define Package/zte-audit/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-auditd $(1)/usr/sbin/zte-auditd
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) ./files/etc/init.d/zte-audit $(1)/etc/init.d/zte-audit
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) ./files/etc/config/zte-audit $(1)/etc/config/zte-audit
	$(INSTALL_DIR) $(1)/lib/preinit
	$(INSTALL_BIN) ./files/lib/preinit/99_zte_audit_repair_etc $(1)/lib/preinit/99_zte_audit_repair_etc
endef

$(eval $(call BuildPackage,zte-audit))
