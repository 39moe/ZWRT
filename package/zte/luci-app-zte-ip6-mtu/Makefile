# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=IPv6 path MTU probe
LUCI_DESCRIPTION:=Measures the real IPv6 path MTU of the uplinks and offers to apply it.
LUCI_DEPENDS:=+luci-base +zte-ip6-mtu
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-ip6-mtu
PKG_VERSION:=1.0.0
PKG_RELEASE:=3
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
