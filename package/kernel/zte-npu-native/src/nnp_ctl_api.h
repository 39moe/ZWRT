/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_ctl_api.h — Userspace Control Plane & Diagnostics Formatter/Parser API
 * Zero legacy znp-native-ctl / .znpb baggage. Strictly < 512B stack frames.
 */
#ifndef NNP_CTL_API_H
#define NNP_CTL_API_H

#include "nnp_core.h"
#include "nnp_flow_table.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NNP_DEFAULT_DEBUGFS_DIR "/sys/kernel/debug/zte-npu-native"
#define NNP_ROAM_KEEP_VID       0xffffU
#define NNP_TM_MIN_RATE_KBPS    64U
#define NNP_TM_MAX_RATE_KBPS    10000000U

int nnp_validate_fw_relpath(const char *relpath, bool is_base_image);

int nnp_fmt_load_base_cmd(const char *base_relpath, bool force_unload_nnp,
			  char *out_buf, size_t out_cap);

int nnp_fmt_load_nnp_cmd(const char *nnp_relpath,
			 char *out_buf, size_t out_cap);

int nnp_fmt_unload_nnp_cmd(const char *mod_id_or_name,
			   char *out_buf, size_t out_cap);

int nnp_format_caps_human(uint64_t caps_mask, char *out_buf, size_t out_cap);

int nnp_diff_hwdump_text(const char *json_a, const char *json_b,
			 char *out_buf, size_t out_cap);

/*
 * W3-G91 (`FG-W3-091a/b`): Phase-2 TM/SSCH Shaper, `SDT 26` PLCR Meter &
 * `O(1)` `SDT[4]` Roam-Redirect Command Formatters + Strict Boundary Gates.
 */
int nnp_parse_mac_colon(const char *mac_str, uint8_t out_mac[6]);
int nnp_parse_ipv4_host32(const char *ip_str, uint32_t *out_ip_host32);

int nnp_fmt_tm_port_shaper_cmd(uint8_t hw_port, uint32_t rate_kbps,
			       char *out_buf, size_t out_cap);
int nnp_fmt_tm_queue_shaper_cmd(uint8_t hw_port, uint8_t qid,
				uint32_t rate_kbps, uint16_t weight16,
				char *out_buf, size_t out_cap);
int nnp_fmt_tm_ssch_mode_cmd(uint8_t hw_port, uint8_t sp_mask8,
			     char *out_buf, size_t out_cap);
int nnp_fmt_plcr_meter_cmd(uint16_t meter_id, uint32_t cir_kbps,
			   uint32_t pir_kbps, uint32_t burst_ms,
			   char *out_buf, size_t out_cap);
int nnp_fmt_roam_redir_nh_cmd(uint16_t nh_idx, uint8_t dst_hw_port,
			      uint16_t opt_vid, char *out_buf, size_t out_cap);
int nnp_fmt_roam_redir_mac_cmd(const char *mac_str, uint8_t dst_hw_port,
			       uint16_t opt_vid, char *out_buf, size_t out_cap);

/*
 * W3-G92 (`FG-W3-092a/b`): ZFP4 `SDT 14` ACL (`acl_ctl`), `SDT 11` SQM (`sqm_ctl`)
 * & `SDT 12` WOE (`woe_ctl`) Pre-Validated Command Formatters.
 */
int nnp_fmt_acl_flush_cmd(char *out_buf, size_t out_cap);
int nnp_fmt_acl_del_v4_src_cmd(const char *sip_str, char *out_buf, size_t out_cap);
int nnp_fmt_acl_rule_cmd(const struct nnp_acl_rule_spec *spec,
			 char *out_buf, size_t out_cap);

int nnp_fmt_sqm_policy_cmd(const struct nnp_sqm_policy_spec *spec,
			   char *out_buf, size_t out_cap);

int nnp_fmt_woe_flush_cmd(char *out_buf, size_t out_cap);
int nnp_fmt_woe_sta_add_cmd(const struct nnp_woe_sta_spec *spec,
			    char *out_buf, size_t out_cap);
int nnp_fmt_woe_sta_ba_mask_cmd(const char *mac_str, uint16_t bss_vid12,
				uint8_t new_ba_mask8,
				char *out_buf, size_t out_cap);
int nnp_fmt_woe_sta_del_cmd(const char *mac_str, uint16_t bss_vid12,
			    char *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* NNP_CTL_API_H */
