include $(TOPDIR)/rules.mk

LUCI_TITLE:=ZTE Network Behavior Audit
LUCI_DESCRIPTION:=Self-designed audit dashboard for ZTE ZX279133: overview with NPU/POL2 engine state and top apps/domains, server-paged audit log (TLS SNI / HTTP Host / DNS QNAME / QUIC metadata) with CSV export, per-device audit profile and runtime engine switches
LUCI_DEPENDS:=+luci-base +rpcd +zte-audit
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-audit
PKG_VERSION:=0.1.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=ZTE ZWRT <support@example.invalid>

define Package/luci-app-zte-audit/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/rpcd reload 2>/dev/null
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
