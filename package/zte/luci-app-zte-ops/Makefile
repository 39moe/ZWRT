# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

LUCI_TITLE:=ZWRT operations toolkit
LUCI_DESCRIPTION:=NPU acceleration diagnosis, traffic ledger, PON optical health, automatic policy loop and diagnostics bundle.
LUCI_DEPENDS:=+luci-base +zte-ops
LUCI_PKGARCH:=all

PKG_NAME:=luci-app-zte-ops
PKG_VERSION:=1.0.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(TOPDIR)/feeds/luci/luci.mk

# call BuildPackage - OpenWrt buildroot signature
