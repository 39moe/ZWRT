# SPDX-License-Identifier: GPL-2.0-only
#
# Native NPU Programmable Microcode Offload Control CLI (`nnp-ctl` v3.4.0)
# Pure C11 (zero libm, <512B stack frames) userspace control plane, A/B/Slot-A
# comparator, ABI 2.4 NAT46/NAT64 sync daemon (`nnp-xlated`), silicon probe runner
# & board debug harness for ZX279133 / ZX279132.

include $(TOPDIR)/rules.mk

PKG_NAME:=nnp-ctl
PKG_VERSION:=3.4.0
PKG_RELEASE:=1
PKG_LICENSE:=GPL-2.0-only

include $(INCLUDE_DIR)/package.mk

define Package/nnp-ctl
  SECTION:=utils
  CATEGORY:=Utilities
  DEPENDS:=@TARGET_zte
  TITLE:=ZTE ZX279133/132 Native NPU Control CLI, A/B Comparator & Silicon Probe Suite
endef

define Package/nnp-ctl/description
  Pure C11 (zero libm, <512B stack frames) userspace control-plane CLI, 7-gate
  A/B mathematical compression comparator, ABI 2.4 NAT46/NAT64 control-plane sync
  daemon (`nnp-xlated`), silicon probe runner, and 60s Dead-Man's Switch hardware
  debug harness for kmod-zte-npu-native: ships `nnp-ctl`, `nnp-ctl-v2`,
  `nnp-probe-runner`, `nnp-xlated`, `nnp-ab-compare.sh`, `nnp-xlate-ab-diag.sh`,
  `scapy_nat46_nat64_vectors.py`, `deploy_v2_safe.sh`, `run_silicon_probes.sh`,
  `verify_pon_pppoe_features.sh`, `nnp-debug-diag.sh`, and `nnp-selftest.sh`.
endef

define Package/nnp-ctl/conffiles
/etc/config/nnp-xlate
endef

NNP_V2_C11_DIR:=$(TOPDIR)/../../npu-sdk/nnp/c11/v2
NNP_V2_DBG_DIR:=$(TOPDIR)/../../npu-sdk/debug/nnp-v2
PKG_FILE_DEPENDS:=$(NNP_V2_C11_DIR) $(NNP_V2_DBG_DIR)

define Build/Prepare
	mkdir -p $(PKG_BUILD_DIR) $(PKG_BUILD_DIR)/v2 $(PKG_BUILD_DIR)/dbg
	$(CP) ./src/* $(PKG_BUILD_DIR)/
	$(CP) $(NNP_V2_C11_DIR)/generated/*.h $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_C11_DIR)/include/*.h $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_C11_DIR)/src/*.c $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_C11_DIR)/cli/nnp_v2_ctl_main.c $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_C11_DIR)/cli/nnp_v2_probe_runner.c $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_C11_DIR)/cli/nnp_v2_xlated_main.c $(PKG_BUILD_DIR)/v2/
	$(CP) $(NNP_V2_DBG_DIR)/*.sh $(PKG_BUILD_DIR)/dbg/
	$(CP) $(NNP_V2_DBG_DIR)/scapy_nat46_nat64_vectors.py $(PKG_BUILD_DIR)/dbg/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-I$(PKG_BUILD_DIR) \
		-o $(PKG_BUILD_DIR)/nnp-ctl \
		$(PKG_BUILD_DIR)/nnp_container.c \
		$(PKG_BUILD_DIR)/nnp_core.c \
		$(PKG_BUILD_DIR)/nnp_loader.c \
		$(PKG_BUILD_DIR)/nnp_flow_table.c \
		$(PKG_BUILD_DIR)/nnp_pon.c \
		$(PKG_BUILD_DIR)/nnp_ctl_api.c \
		$(PKG_BUILD_DIR)/nnp_ctl.c
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-I$(PKG_BUILD_DIR)/v2 \
		-o $(PKG_BUILD_DIR)/nnp-ctl-v2 \
		$(PKG_BUILD_DIR)/v2/nnp_v2_manifest.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_zcam5120.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_drv_core.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_ctl_main.c
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-I$(PKG_BUILD_DIR)/v2 \
		-o $(PKG_BUILD_DIR)/nnp-probe-runner \
		$(PKG_BUILD_DIR)/v2/nnp_v2_manifest.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_zcam5120.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_drv_core.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_probe.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_probe_fixture.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_probe_runner.c
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -Wall -Wextra -Werror -pedantic \
		-Wframe-larger-than=512 -fstack-usage \
		-D_POSIX_C_SOURCE=200809L \
		-I$(PKG_BUILD_DIR)/v2 \
		-o $(PKG_BUILD_DIR)/nnp-xlated \
		$(PKG_BUILD_DIR)/v2/nnp_v2_manifest.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_zcam5120.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_drv_core.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_xlate.c \
		$(PKG_BUILD_DIR)/v2/nnp_v2_xlated_main.c
endef

define Package/nnp-ctl/install
	$(INSTALL_DIR) $(1)/usr/sbin $(1)/usr/bin $(1)/etc/init.d $(1)/etc/config
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-ctl $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-ctl-v2 $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-probe-runner $(1)/usr/sbin/
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/nnp-xlated $(1)/usr/sbin/
	$(INSTALL_BIN) ./files/nnp-selftest.sh $(1)/usr/bin/nnp-selftest.sh
	$(INSTALL_BIN) ./files/nnp-xlated.init $(1)/etc/init.d/nnp-xlated
	$(INSTALL_CONF) ./files/nnp-xlate.config $(1)/etc/config/nnp-xlate
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/deploy_v2_safe.sh $(1)/usr/bin/deploy_v2_safe.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/run_silicon_probes.sh $(1)/usr/bin/run_silicon_probes.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/verify_pon_pppoe_features.sh $(1)/usr/bin/verify_pon_pppoe_features.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-debug-diag.sh $(1)/usr/bin/nnp-debug-diag.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-ab-compare.sh $(1)/usr/bin/nnp-ab-compare.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/nnp-xlate-ab-diag.sh $(1)/usr/bin/nnp-xlate-ab-diag.sh
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/dbg/scapy_nat46_nat64_vectors.py $(1)/usr/bin/scapy_nat46_nat64_vectors.py
endef

$(eval $(call BuildPackage,nnp-ctl))
