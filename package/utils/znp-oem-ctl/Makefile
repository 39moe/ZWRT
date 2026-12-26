# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

PKG_NAME:=znp-oem-ctl
PKG_VERSION:=1.0.0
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

define Package/znp-oem-ctl
  SECTION:=utils
  CATEGORY:=Utilities
  DEPENDS:=@TARGET_zte
  TITLE:=ZX279133/ZX279132 Scheme-A Pure-C11 Zero-libm OEM Flow & PLCR Control Tool
endef

define Package/znp-oem-ctl/description
 Pure C11 zero-libm (<512B stack frame) OEM NPU control-plane utility (libznpa):
 RFC 1624 + RFC 8200 §8.1 IPv6 UDP zero-checksum guard (FG-55), OEM FAST_KEY
 (v4/v6 0x04c11db7 CRC32), FAST_MULTI (0xc1) -> FAST_FULL (0xe0) promotion gate,
 zero-flow-loss atomic 4-way ZCAM Cuckoo planner (FG-56), and board-calibrated
 344.064 MHz (44,041 bps/token) integer PLCR compiler (FG-57).
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) $(TARGET_CPPFLAGS) \
		-I$(PKG_BUILD_DIR) \
		$(PKG_BUILD_DIR)/main.c \
		$(PKG_BUILD_DIR)/znpa_ctl.c \
		$(PKG_BUILD_DIR)/znpa_zfp5.c \
		$(TARGET_LDFLAGS) \
		-o $(PKG_BUILD_DIR)/znp-oem-ctl
endef

define Package/znp-oem-ctl/install
	$(INSTALL_DIR) $(1)/usr/bin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/znp-oem-ctl $(1)/usr/bin/znp-oem-ctl
endef

$(eval $(call BuildPackage,znp-oem-ctl))
