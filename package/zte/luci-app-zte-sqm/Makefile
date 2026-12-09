include $(TOPDIR)/rules.mk

LUCI_TITLE:=ZTE ZX279133/ZX279132 NPU Hardware SQM v5
LUCI_DESCRIPTION:=Zero-builtin NPU SQM v5: uniform 8-queue pass-through until external OAF rules load, 2028-bucket PLCR-4K, MAC behavior charts, and scheduled MAC guard
LUCI_DEPENDS:=@TARGET_zte_zx279133 +luci-base +sqm-npu-policy
PKG_VERSION:=2.2.0
PKG_RELEASE:=11

define Package/luci-app-zte-sqm/postinst
[ -n "$${IPKG_INSTROOT}" ] || { \
	# Zero-builtin icons: serve the user-supplied pack (extracted from oaf.db
	# by zte-core into tmpfs) through a luci-static symlink. The repo/firmware
	# ship no icon assets; without a pack the path 404s and chips stay textual.
	rm -rf /www/luci-static/resources/zte-sqm-icons; \
	mkdir -p /www/luci-static/resources; \
	ln -sfn /tmp/run/sqm-npu-icons /www/luci-static/resources/zte-sqm-icons; \
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/ucitrack reload 2>/dev/null
	/etc/init.d/rpcd reload 2>/dev/null
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
