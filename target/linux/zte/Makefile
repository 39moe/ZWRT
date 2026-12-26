# SPDX-License-Identifier: GPL-2.0-only

include $(TOPDIR)/rules.mk

BOARD:=zte
BOARDNAME:=ZTE SoCs
SUBTARGETS:=zx279133 zx279132
FEATURES:=dt gpio ramdisk cpiogz squashfs usb nand pci pcie
KERNEL_PATCHVER:=7.3

DEVICE_TYPE:=basic

# Board recipes live in image/boards/; include/scan.mk only watches
# image/*.mk, so list them here or a new board is missed by a cached scan.
SCAN_DEPS = image/boards/*.mk image/boards/community/*.mk

define Target/Description
	Build images for the ZTE ZX279133 / ZX279132 SoC family (routers and XGPON/10G-EPON ONUs).
endef

include $(INCLUDE_DIR)/target.mk
include $(TOPDIR)/target/linux/zte/sr1010.mk

ifneq ($(DUMP),1)
  ifneq ($(call qstrip,$(CONFIG_EXTERNAL_KERNEL_TREE))$(call qstrip,$(CONFIG_KERNEL_GIT_CLONE_URI)),)
    $(error The ZTE target uses its Linux 7.3 patch series. Clear CONFIG_EXTERNAL_KERNEL_TREE and CONFIG_KERNEL_GIT_CLONE_URI)
  endif
endif

$(eval $(call BuildTarget))
