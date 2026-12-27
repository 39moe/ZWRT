# SPDX-License-Identifier: Apache-2.0

include $(TOPDIR)/rules.mk

PKG_NAME:=zte-iptv-epg-shanghai
PKG_VERSION:=1.0.0
PKG_RELEASE:=2

PKG_MAINTAINER:=OpenWrt ZTE Port <dev@openwrt.org>
PKG_LICENSE:=Apache-2.0
PKG_LICENSE_FILES:=files/mpegts.LICENSE

include $(INCLUDE_DIR)/package.mk

define Package/zte-iptv-epg-shanghai
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Shanghai Telecom EPG playlist fetcher and web player for zte-iptv-msd
  # udhcpc is a BusyBox applet on ZWRT (there is no standalone udhcpc package).
  DEPENDS:=+luci-app-zte-iptv +zte-iptv-msd +ucode +ucode-mod-fs +ucode-mod-uci \
	+curl +openssl-util +ip-full +ip-bridge +kmod-macvlan
endef

define Package/zte-iptv-epg-shanghai/description
  Optional Shanghai Telecom IPTV extension for zte-iptv-msd. Fetches the
  channel list through the operator EPG authentication chain into an M3U
  playlist and serves a self-hosted mpegts.js web player. Kept as a separate
  package so the core zte-iptv-msd package stays GPL-2.0-only.
endef

define Build/Compile
endef

define Package/zte-iptv-epg-shanghai/install
	$(INSTALL_DIR) $(1)/usr/libexec
	$(INSTALL_BIN) ./files/zte-iptv-playlist $(1)/usr/libexec/zte-iptv-playlist
	$(INSTALL_BIN) ./files/zte-iptv-bplane.sh $(1)/usr/libexec/zte-iptv-bplane.sh
	$(INSTALL_DATA) ./files/zte-iptv-playlist.uc $(1)/usr/libexec/zte-iptv-playlist.uc
	$(INSTALL_DIR) $(1)/usr/share/zte-iptv-msd
	$(INSTALL_DATA) ./files/player.html $(1)/usr/share/zte-iptv-msd/player.html
	$(INSTALL_DATA) ./files/mpegts.min.js $(1)/usr/share/zte-iptv-msd/mpegts.min.js
	$(INSTALL_DATA) ./files/mpegts.LICENSE $(1)/usr/share/zte-iptv-msd/mpegts.LICENSE
endef

$(eval $(call BuildPackage,zte-iptv-epg-shanghai))
