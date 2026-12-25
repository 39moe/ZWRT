# SPDX-License-Identifier: GPL-2.0-only
include $(TOPDIR)/rules.mk

PKG_NAME:=zte-loopd
PKG_VERSION:=1.0
PKG_RELEASE:=1
PKG_FILE_DEPENDS:=$(CURDIR)/src $(CURDIR)/files
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/zte-loopd
  SECTION:=net
  CATEGORY:=Network
  TITLE:=LAN loop detection
  DEPENDS:=@TARGET_zte_zx279133
endef

define Package/zte-loopd/description
  Sends a small test frame out of every wired LAN port and switches a port off
  for some minutes when the frame comes back, as the stock firmware does.
endef

define Package/zte-loopd/conffiles
/etc/config/zte_loopd
endef

TARGET_CFLAGS += -std=gnu11 -Wall -Wextra -ffunction-sections -fdata-sections
TARGET_LDFLAGS += -Wl,--gc-sections

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		$(PKG_BUILD_DIR)/zte_loopd.c \
		$(TARGET_LDFLAGS) -o $(PKG_BUILD_DIR)/zte-loopd
endef

define Package/zte-loopd/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/etc/config $(1)/etc/init.d
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/zte-loopd $(1)/usr/sbin/zte-loopd
	$(INSTALL_CONF) ./files/zte_loopd.config $(1)/etc/config/zte_loopd
	$(INSTALL_BIN) ./files/zte-loopd.init $(1)/etc/init.d/zte-loopd
endef

$(eval $(call BuildPackage,zte-loopd))
