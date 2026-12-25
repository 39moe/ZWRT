include $(TOPDIR)/rules.mk

LUCI_TITLE:=ZTE ZX279133 / ZX279132 NPU / CCI / NPPT Frequency Control
LUCI_DESCRIPTION:=Safe runtime NPU (PPU/SE/TM), independent CCI mux, and NPPT/WOE1 frequency control for ZX279133 and ZX279132 with automatic SQM/PLCR/WDT recalibration and 20s confirm-or-rollback protection
LUCI_DEPENDS:=@TARGET_zte_zx279133 +luci-base +ucode-mod-fs +ucode-mod-uci
PKG_VERSION:=1.0.0
PKG_RELEASE:=2

define Package/luci-app-zte-oc/conffiles
/etc/config/zte_oc
endef

define Package/luci-app-zte-oc/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/ucitrack reload 2>/dev/null
	/etc/init.d/rpcd reload 2>/dev/null
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
