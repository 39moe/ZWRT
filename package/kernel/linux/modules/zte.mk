# SPDX-License-Identifier: GPL-2.0-only
# ZX279133/ZX279132 clocks, PHYs, XPCS, I2C, BTTL SEC and DSA core are provided by the ZTE target.
# The unified V2-SlotA NPU datapath driver lives in package/kernel/zte-npu-native/.
#
# Packaging rule:
#   After `make target/linux/compile` and `make package/kernel/linux/{clean,compile}`,
#   ALWAYS run `make package/install` BEFORE `make target/linux/install` (never in parallel).

define KernelPackage/zte-zx279201
  SUBMENU:=Network Devices
  TITLE:=ZTE ZX279201 companion switch management interface
  DEPENDS:=@TARGET_zte @GPIO_SUPPORT
  KCONFIG:=CONFIG_SPI_ZX279133_SSP=m CONFIG_MFD_ZX279201=m
  FILES:= \
	$(LINUX_DIR)/drivers/spi/spi-zx279133-ssp.ko \
	$(LINUX_DIR)/drivers/mfd/zx279201.ko
  AUTOLOAD:=$(call AutoLoad,29,spi-zx279133-ssp zx279201,1)
endef

define KernelPackage/zte-zx279201/description
 ZTE ZX279133 SSP PIO controller and SPI management driver for the
 ZX279201 2.5G Ethernet companion switch.
endef

$(eval $(call KernelPackage,zte-zx279201))

define KernelPackage/leds-zx279133-sr
  SUBMENU:=$(LEDS_MENU)
  TITLE:=ZTE ZX279133 front-panel shift-register LEDs
  DEPENDS:=@TARGET_zte @GPIO_SUPPORT
  KCONFIG:=CONFIG_LEDS_ZX279133_SR=m
  FILES:=$(LINUX_DIR)/drivers/leds/leds-zx279133-sr.ko
  AUTOLOAD:=$(call AutoLoad,45,leds-zx279133-sr,1)
endef

define KernelPackage/leds-zx279133-sr/description
 GPIO-driven serial shift-register LED driver for ZTE ZX279133 boards
 with multi-LED front panels driven over DATA/CLK/LATCH lines.
endef

$(eval $(call KernelPackage,leds-zx279133-sr))

define KernelPackage/leds-zx279133-ledboard
  SUBMENU:=$(LEDS_MENU)
  TITLE:=ZTE ZX279133 SR7420 front-panel RGB LED MCU
  DEPENDS:=@TARGET_zte +kmod-i2c-core
  KCONFIG:=CONFIG_LEDS_ZX279133_LEDBOARD=m
  FILES:=$(LINUX_DIR)/drivers/leds/leds-zx279133-ledboard.ko
  AUTOLOAD:=$(call AutoLoad,45,leds-zx279133-ledboard,1)
endef

define KernelPackage/leds-zx279133-ledboard/description
 I2C front-panel RGB LED MCU driver for the ZTE ZXSLC SR7420.
endef

$(eval $(call KernelPackage,leds-zx279133-ledboard))
