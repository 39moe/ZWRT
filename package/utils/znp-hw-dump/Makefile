# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=znp-hw-dump
PKG_VERSION:=1.3.1
PKG_RELEASE:=1

PKG_LICENSE:=GPL-2.0-only
PKG_MAINTAINER:=Scheme-A ZWRT NPU SDK

include $(INCLUDE_DIR)/package.mk

TARGET_CFLAGS += \
	-std=c11 -Os \
	-Wall -Wextra -Werror -pedantic \
	-Wframe-larger-than=512 \
	-ffunction-sections -fdata-sections

TARGET_LDFLAGS += -Wl,--gc-sections

define Package/znp-hw-dump
  SECTION:=utils
  CATEGORY:=Utilities
  DEPENDS:=@TARGET_zte +znp-oem-ctl
  TITLE:=ZX279133/ZX279132 OEM NPU Schema Decoder & Hardware Snapshot Exporter
endef

define Package/znp-hw-dump/description
 Pure C11 zero-libm hardware snapshot exporter (znp-hw-dump-v1) and 71+1 SDT
 bitfield decoder (<512B stack frame, zero .znp2 firmware installation per
 FG-W3-101a).
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		-I$(PKG_BUILD_DIR) \
		$(PKG_BUILD_DIR)/main.c \
		$(PKG_BUILD_DIR)/znp_oem_decode.c \
		$(PKG_BUILD_DIR)/znp_hw_dump.c \
		$(PKG_BUILD_DIR)/znp2_loader.c \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/znp-hw-dump
endef

define Package/znp-hw-dump/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/znp-hw-dump $(1)/usr/bin/znp-hw-dump
	$(INSTALL_BIN) ./files/sg350h-scheme-a-selftest.sh $(1)/usr/bin/sg350h-scheme-a-selftest.sh
endef

$(eval $(call BuildPackage,znp-hw-dump))
