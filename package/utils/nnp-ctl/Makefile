# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Control CLI (`nnp-ctl` v3.4.0)
# Pure C11 (zero libm, <512B stack frames) userspace control plane,
# ABI 2.4 NAT46/NAT64 sync daemon (`nnp-xlated`), silicon probe runner
# & board debug harness for ZX279133 / ZX279132.

include $(TOPDIR)/rules.mk

PKG_NAME:=nnp-ctl
PKG_VERSION:=3.4.0
PKG_RELEASE:=2
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/nnp-ctl
  SECTION:=utils
  CATEGORY:=Utilities
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 Native NNP Control CLI, XLATE Daemon & Silicon Probe Suite
endef

define Package/nnp-ctl/description
  Pure C11 (zero libm, <512B stack frames) userspace control-plane CLI (`nnp-ctl`),
  ABI 2.4 NAT46/NAT64 control-plane sync daemon (`nnp-xlated`), silicon probe
  runner (`nnp-probe-runner`), and board debug harness for kmod-nnp.
endef

define Package/nnp-ctl/conffiles
/etc/config/nnp-xlate
endef

NNP_C11_DIR:=$(TOPDIR)/../../npu-sdk/nnp/c11/nnp
NNP_DBG_DIR:=$(TOPDIR)/../../npu-sdk/debug/nnp
PKG_FILE_DEPENDS:=$(NNP_C11_DIR) $(NNP_DBG_DIR)

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR)/nnp $(PKG_BUILD_DIR)/dbg
	$(CP) $(NNP_C11_DIR)/generated/*.h $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_C11_DIR)/include/*.h $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_C11_DIR)/src/*.c $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_C11_DIR)/cli/nnp_ctl_main.c $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_C11_DIR)/cli/nnp_probe_runner.c $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_C11_DIR)/cli/nnp_xlated_main.c $(PKG_BUILD_DIR)/nnp/
	$(CP) $(NNP_DBG_DIR)/deploy_nnp_safe.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/run_silicon_probes.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/verify_pon_pppoe_features.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/nnp-debug-diag.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/nnp-ab-compare.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/nnp-xlate-ab-diag.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_DBG_DIR)/scapy_nat46_nat64_vectors.py $(PKG_BUILD_DIR)/dbg/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-I$(PKG_BUILD_DIR)/nnp \
		-o $(PKG_BUILD_DIR)/nnp-ctl \
		$(PKG_BUILD_DIR)/nnp/nnp_manifest.c \
		$(PKG_BUILD_DIR)/nnp/nnp_zcam5120.c \
		$(PKG_BUILD_DIR)/nnp/nnp_drv_core.c \
		$(PKG_BUILD_DIR)/nnp/nnp_ctl_main.c
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-I$(PKG_BUILD_DIR)/nnp \
		-o $(PKG_BUILD_DIR)/nnp-probe-runner \
		$(PKG_BUILD_DIR)/nnp/nnp_manifest.c \
		$(PKG_BUILD_DIR)/nnp/nnp_zcam5120.c \
		$(PKG_BUILD_DIR)/nnp/nnp_drv_core.c \
		$(PKG_BUILD_DIR)/nnp/nnp_probe.c \
		$(PKG_BUILD_DIR)/nnp/nnp_probe_fixture.c \
		$(PKG_BUILD_DIR)/nnp/nnp_probe_runner.c
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-D_POSIX_C_SOURCE=200809L \
		-I$(PKG_BUILD_DIR)/nnp \
		-o $(PKG_BUILD_DIR)/nnp-xlated \
		$(PKG_BUILD_DIR)/nnp/nnp_manifest.c \
		$(PKG_BUILD_DIR)/nnp/nnp_zcam5120.c \
		$(PKG_BUILD_DIR)/nnp/nnp_drv_core.c \
		$(PKG_BUILD_DIR)/nnp/nnp_xlate.c \
		$(PKG_BUILD_DIR)/nnp/nnp_xlated_main.c
endef

define Package/nnp-ctl/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/usr/bin $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-ctl $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-probe-runner $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-xlated $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/nnp-selftest.sh $(1)/usr/bin/nnp-selftest.sh
	$(INSTALL_BIN) ./files/nnp-xlated.init $(1)/etc/init.d/nnp-xlated
	$(INSTALL_CONF) ./files/nnp-xlate.config $(1)/etc/config/nnp-xlate
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/deploy_nnp_safe.sh $(1)/usr/bin/deploy_nnp_safe.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/run_silicon_probes.sh $(1)/usr/bin/run_silicon_probes.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/verify_pon_pppoe_features.sh $(1)/usr/bin/verify_pon_pppoe_features.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-debug-diag.sh $(1)/usr/bin/nnp-debug-diag.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-ab-compare.sh $(1)/usr/bin/nnp-ab-compare.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-xlate-ab-diag.sh $(1)/usr/bin/nnp-xlate-ab-diag.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/scapy_nat46_nat64_vectors.py $(1)/usr/bin/scapy_nat46_nat64_vectors.py
endef

$(eval $(call BuildPackage,nnp-ctl))
