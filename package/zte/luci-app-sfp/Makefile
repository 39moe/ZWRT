# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

LUCI_TITLE:=SFP / SFP+ Optical Port Info & Speed Control
LUCI_DESCRIPTION:=View SFP/SFP+ module EEPROM, DDM optical telemetry, hardware signal pins, and configure port link speed (10G priority) on SFP-capable ZTE boards.
LUCI_DEPENDS:=+luci-base +ethtool +ucode-mod-fs +ucode-mod-uci @TARGET_zte @(TARGET_zte_zx279132_DEVICE_zte_g100||TARGET_DEVICE_zte_zx279132_DEVICE_zte_g100||TARGET_zte_zx279132_DEVICE_zte_g100-nowifi||TARGET_DEVICE_zte_zx279132_DEVICE_zte_g100-nowifi||TARGET_zte_zx279133_DEVICE_zte_zxslc-sr7420||TARGET_DEVICE_zte_zx279133_DEVICE_zte_zxslc-sr7420)
LUCI_PKGARCH:=all

PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

define Package/luci-app-sfp/conffiles
/etc/config/sfp
endef

define Package/luci-app-sfp/postinst
#!/bin/sh
[ -n "$${IPKG_INSTROOT}" ] || {
	rm -f /tmp/luci-indexcache.*
	rm -rf /tmp/luci-modulecache/
	/etc/init.d/ucitrack reload 2>/dev/null
	/etc/init.d/rpcd reload 2>/dev/null
	/etc/init.d/sfp enable 2>/dev/null
	exit 0
}
endef

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
