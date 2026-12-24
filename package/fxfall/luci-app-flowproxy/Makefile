include $(TOPDIR)/rules.mk

PKG_NAME:=luci-app-flowproxy
PKG_VERSION:=2.0.0
PKG_RELEASE:=8

LUCI_TITLE:=LuCI Support for FlowProxy
LUCI_DEPENDS:=+luci-base +rpcd +ucode +ucode-mod-fs +ucode-mod-uci +ucode-mod-ubus +nftables +ip-full +iputils-arping +curl +jsonfilter

define Package/$(PKG_NAME)/conffiles
/etc/config/flowproxy
endef

define Package/$(PKG_NAME)/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	if [ -f /etc/uci-defaults/97-flowproxy-v2-npu ]; then
		sh /etc/uci-defaults/97-flowproxy-v2-npu >/dev/null 2>&1 && rm -f /etc/uci-defaults/97-flowproxy-v2-npu || true
	fi
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	if [ -x /etc/init.d/flowproxy-guard ]; then
		/etc/init.d/flowproxy-guard stop >/dev/null 2>&1 || true
		/etc/init.d/flowproxy-guard disable >/dev/null 2>&1 || true
	fi
	rm -f /etc/rc.d/*flowproxy-guard /etc/rc.d/*flowproxy-dns
	/etc/init.d/rpcd restart >/dev/null 2>&1 || true
	/etc/init.d/flowproxy enable >/dev/null 2>&1 || true
	/etc/init.d/flowproxy reload >/dev/null 2>&1 || true
}
exit 0
endef

define Package/$(PKG_NAME)/prerm
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ]; then
	if [ -x /etc/init.d/flowproxy-guard ]; then
		/etc/init.d/flowproxy-guard stop >/dev/null 2>&1 || true
		/etc/init.d/flowproxy-guard disable >/dev/null 2>&1 || true
	fi
	/etc/init.d/flowproxy stop >/dev/null 2>&1 || true
	/etc/init.d/flowproxy-dns stop >/dev/null 2>&1 || true
	/etc/init.d/flowproxy disable >/dev/null 2>&1 || true
fi
exit 0
endef

define Package/$(PKG_NAME)/postrm
#!/bin/sh
if [ -z "$${IPKG_INSTROOT}" ] && [ "$${1:-remove}" = remove ]; then
	/usr/sbin/flowproxy-engine seddr-scrub >/dev/null 2>&1 || true
	rm -rf /tmp/flowproxy
	rm -f /etc/flowproxy/dns_backup.state
	rm -f /var/log/flowproxy.log*
	rm -f /var/run/flowproxy.*
	rm -rf /var/lock/flowproxy*
fi
exit 0
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
