# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-ip6-mtu
PKG_VERSION:=1.0.0
PKG_RELEASE:=2
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-ip6-mtu
  SECTION:=net
  CATEGORY:=Network
  TITLE:=IPv6 path MTU probe and apply tool (optional)
  DEPENDS:=@TARGET_zte
endef

define Package/zte-ip6-mtu/description
  Measures the IPv6 path MTU of an uplink using ICMPv6 echo probes with
  IPV6_DONTFRAG bound to the uplink device and stores the measured value on
  a configured UCI logical interface. PPPoE overhead is applied only when
  that interface uses proto pppoe. Probe targets and the target interface
  are read from /etc/config/zte_ip6_mtu; nothing is hardcoded.
endef

define Package/zte-ip6-mtu/conffiles
/etc/config/zte_ip6_mtu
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

define Package/zte-ip6-mtu/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/config
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-ip6-mtu $(1)/usr/sbin/zte-ip6-mtu
	$(INSTALL_CONF) ./files/zte_ip6_mtu.config $(1)/etc/config/zte_ip6_mtu
endef

$(eval $(call BuildPackage,zte-ip6-mtu))
