/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_ctl_api.c — Userspace Control Plane & Diagnostics Formatter/Parser
 *
 * Enforces FG-W3-004 & FG-W3-091..093:
 *  - Rejects path traversal (".."), absolute paths ("/"), control/newline injection,
 *    and banned extensions (.nnp, .znp2, .znp, fw-*.bin) before touching debugfs.
 *  - Strictly < 512B stack frame per function (-Wframe-larger-than=512).
 */
#include "nnp_ctl_api.h"
#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/string.h>
#else
#include <stdio.h>
#include <string.h>
#endif

static bool nnp_ends_with(const char *s, size_t slen, const char *suf)
{
	size_t suflen = strlen(suf);

	if (slen < suflen)
		return false;
	return memcmp(s + slen - suflen, suf, suflen) == 0;
}

int nnp_leg_validate_fw_relpath(const char *relpath, bool is_base_image)
{
	size_t len, i;
	const char *base;
	size_t blen;

	if (!relpath)
		return -EINVAL;
	len = strlen(relpath);
	if (len == 0U || len >= 128U)
		return -EINVAL;
	if (relpath[0] == '/' || relpath[0] == '.')
		return -EINVAL;

	for (i = 0U; i < len; i++) {
		unsigned char c = (unsigned char)relpath[i];
		/* Ban newline, whitespace, shell/debugfs metacharacters */
		if (c <= 0x20U || c >= 0x7fU || c == ';' || c == ':' || c == '\\')
			return -EINVAL;
		if (relpath[i] == '.' && i + 1U < len && relpath[i + 1U] == '.')
			return -EINVAL;
	}

	base = strrchr(relpath, '/');
	base = base ? (base + 1) : relpath;
	blen = strlen(base);
	if (blen == 0U)
		return -EINVAL;

	/* Hard reject legacy / foreign extensions */
	if (nnp_ends_with(base, blen, ".nnp") ||
	    nnp_ends_with(base, blen, ".znp2") ||
	    nnp_ends_with(base, blen, ".znp"))
		return -ENOEXEC;

	if (is_base_image) {
		if (strncmp(base, "fw-", 3U) == 0)
			return -ENOEXEC;
		if (strcmp(base, "nnp.bin") != 0 &&
		    !(blen > 8U && nnp_ends_with(base, blen, "-nnp.bin")))
			return -ENOEXEC;
	} else {
		if (blen <= 4U || !nnp_ends_with(base, blen, ".nnp"))
			return -ENOEXEC;
	}
	return 0;
}

int nnp_fmt_load_base_cmd(const char *base_relpath, bool force_unload_nnp,
			  char *out_buf, size_t out_cap)
{
	int err, n;

	if (!out_buf || out_cap < 16U)
		return -EINVAL;
	err = nnp_leg_validate_fw_relpath(base_relpath, true);
	if (err != 0)
		return err;

	n = snprintf(out_buf, out_cap, "load_base %s%s\n",
		     base_relpath, force_unload_nnp ? " force_unload" : "");
	if (n < 0 || (size_t)n >= out_cap)
		return -ENOSPC;
	return 0;
}

int nnp_fmt_load_nnp_cmd(const char *nnp_relpath,
			 char *out_buf, size_t out_cap)
{
	int err, n;

	if (!out_buf || out_cap < 16U)
		return -EINVAL;
	err = nnp_leg_validate_fw_relpath(nnp_relpath, false);
	if (err != 0)
		return err;

	n = snprintf(out_buf, out_cap, "load_nnp %s\n", nnp_relpath);
	if (n < 0 || (size_t)n >= out_cap)
		return -ENOSPC;
	return 0;
}

int nnp_fmt_unload_nnp_cmd(const char *mod_id_or_name,
			   char *out_buf, size_t out_cap)
{
	size_t len, i;
	int n;

	if (!mod_id_or_name || !out_buf || out_cap < 16U)
		return -EINVAL;
	len = strlen(mod_id_or_name);
	if (len == 0U || len >= 64U)
		return -EINVAL;
	if (strcmp(mod_id_or_name, "*") != 0) {
		for (i = 0U; i < len; i++) {
			unsigned char c = (unsigned char)mod_id_or_name[i];
			if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
			      (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
				return -EINVAL;
		}
	}
	if (nnp_ends_with(mod_id_or_name, len, ".nnp") ||
	    nnp_ends_with(mod_id_or_name, len, ".znp"))
		return -ENOEXEC;

	n = snprintf(out_buf, out_cap, "unload_nnp %s\n", mod_id_or_name);
	if (n < 0 || (size_t)n >= out_cap)
		return -ENOSPC;
	return 0;
}

int nnp_format_caps_human(uint64_t caps_mask, char *out_buf, size_t out_cap)
{
	static const struct {
		uint64_t bit;
		const char *name;
	} tbl[] = {
		{ NNP_CAP_IPV4_NAT,             "IPV4_NAT" },
		{ NNP_CAP_IPV6_FWD,             "IPV6_FWD" },
		{ NNP_CAP_PPPOE,                "PPPOE" },
		{ NNP_CAP_VLAN_QINQ,            "VLAN_QINQ" },
		{ NNP_CAP_VXLAN_TUN,            "VXLAN_TUN" },
		{ NNP_CAP_DDOS_SYN,             "DDOS_SYN" },
		{ NNP_CAP_WIRETAP,              "WIRETAP" },
		{ NNP_CAP_L2_BRIDGE,            "L2_BRIDGE" },
		{ NNP_CAP_SQM_PLCR,             "SQM_PLCR" },
		{ NNP_CAP_TUN_FAKEIP,           "TUN_FAKEIP" },
		{ NNP_CAP_WOE_WIFI,             "WOE_WIFI" },
		{ NNP_CAP_ANCHOR_INGRESS_RAW,   "ANCHOR_INGRESS_RAW" },
		{ NNP_CAP_ANCHOR_L3_PARSED,     "ANCHOR_L3_PARSED" },
		{ NNP_CAP_ANCHOR_POST_LOOKUP,   "ANCHOR_POST_LOOKUP" },
		{ NNP_CAP_ANCHOR_EGRESS_PRE,    "ANCHOR_EGRESS_PRE" },
		{ NNP_CAP_INFRA_CPU_PUNT_MULTI, "INFRA_CPU_PUNT_MULTI" }
	};
	size_t used = 0U, i;

	if (!out_buf || out_cap < 8U)
		return -EINVAL;
	out_buf[0] = '\0';

	if (caps_mask == 0ULL) {
		int n = snprintf(out_buf, out_cap, "NONE");
		return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
	}

	for (i = 0U; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
		if ((caps_mask & tbl[i].bit) != 0ULL) {
			int n = snprintf(out_buf + used, out_cap - used,
					 "%s%s", (used > 0U) ? "|" : "",
					 tbl[i].name);
			if (n < 0 || (size_t)n >= out_cap - used)
				return -ENOSPC;
			used += (size_t)n;
		}
	}
	if ((caps_mask & ~NNP_CAP_ALL_KNOWN_MASK) != 0ULL) {
		unsigned long long unk =
			(unsigned long long)(caps_mask & ~NNP_CAP_ALL_KNOWN_MASK);
		int n = snprintf(out_buf + used, out_cap - used,
				 "%sUNKNOWN(0x%llx)",
				 (used > 0U) ? "|" : "", unk);
		if (n < 0 || (size_t)n >= out_cap - used)
			return -ENOSPC;
	}
	return 0;
}

static int nnp_extract_json_field(const char *json, const char *key,
				  char *val_out, size_t val_cap)
{
	const char *search = json;
	size_t klen = strlen(key);

	if (!json || !key || !val_out || val_cap < 2U)
		return -ENOENT;

	while ((search = strstr(search, key)) != NULL) {
		const char *p = search + klen;
		size_t i = 0U;

		while (*p == ' ' || *p == '\t')
			p++;
		if (*p != ':') {
			search += klen;
			continue;
		}
		p++;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '"') {
			p++;
			while (*p != '\0' && *p != '"') {
				if (i + 1U >= val_cap)
					return -ENOSPC;
				val_out[i++] = *p++;
			}
		} else {
			while (*p != '\0' && *p != ',' && *p != '}' &&
			       *p != '\n' && *p != ' ' && *p != '\t') {
				if (i + 1U >= val_cap)
					return -ENOSPC;
				val_out[i++] = *p++;
			}
		}
		val_out[i] = '\0';
		return (i > 0U) ? 0 : -ENOENT;
	}
	return -ENOENT;
}

int nnp_diff_hwdump_text(const char *json_a, const char *json_b,
			 char *out_buf, size_t out_cap)
{
	static const char * const keys[] = {
		"\"iram_crc32\"",
		"\"tail80_crc32\"",
		"\"base_profile\"",
		"\"builtin_caps_mask\"",
		"\"active_caps_mask\"",
		"\"loaded_nnp_count\"",
		"\"active_flows\"",
		"\"rx_packets\"",
		"\"tx_packets\"",
		"\"rx_wiretap_frames\""
	};
	char va[48], vb[48];
	size_t used = 0U, i;
	unsigned int diffs = 0U;
	int n;

	if (!json_a || !json_b || !out_buf || out_cap < 64U)
		return -EINVAL;

	n = snprintf(out_buf, out_cap, "=== nnp-ctl diff-hwdump ===\n");
	if (n < 0 || (size_t)n >= out_cap)
		return -ENOSPC;
	used = (size_t)n;

	for (i = 0U; i < sizeof(keys) / sizeof(keys[0]); i++) {
		int ea = nnp_extract_json_field(json_a, keys[i], va, sizeof(va));
		int eb = nnp_extract_json_field(json_b, keys[i], vb, sizeof(vb));

		if (ea == -ENOSPC || eb == -ENOSPC)
			return -ENOSPC;
		if (ea == 0 && eb == 0 && strcmp(va, vb) != 0) {
			n = snprintf(out_buf + used, out_cap - used,
				     "DIFF %s: %s -> %s\n", keys[i], va, vb);
			if (n < 0 || (size_t)n >= out_cap - used)
				return -ENOSPC;
			used += (size_t)n;
			diffs++;
		}
	}
	n = snprintf(out_buf + used, out_cap - used, "total_diffs=%u\n", diffs);
	if (n < 0 || (size_t)n >= out_cap - used)
		return -ENOSPC;
	return (int)diffs;
}

static int nnp_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (int)(c - '0');
	if (c >= 'a' && c <= 'f')
		return 10 + (int)(c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (int)(c - 'A');
	return -1;
}

int nnp_parse_mac_colon(const char *mac_str, uint8_t out_mac[6])
{
	unsigned int i;

	if (!mac_str || !out_mac || strlen(mac_str) != 17U)
		return -EINVAL;
	for (i = 0U; i < 6U; ++i) {
		int hi = nnp_hex_nibble(mac_str[i * 3U]);
		int lo = nnp_hex_nibble(mac_str[i * 3U + 1U]);

		if (hi < 0 || lo < 0)
			return -EINVAL;
		if (i < 5U && mac_str[i * 3U + 2U] != ':')
			return -EINVAL;
		out_mac[i] = (uint8_t)((hi << 4) | lo);
	}
	return 0;
}

int nnp_parse_ipv4_host32(const char *ip_str, uint32_t *out_ip_host32)
{
	uint32_t acc = 0U;
	const char *p = ip_str;
	unsigned int oct;

	if (!ip_str || !out_ip_host32 || ip_str[0] == '\0')
		return -EINVAL;
	for (oct = 0U; oct < 4U; ++oct) {
		uint32_t val = 0U;
		unsigned int digits = 0U;

		if (*p < '0' || *p > '9')
			return -EINVAL;
		if (*p == '0' && p[1] >= '0' && p[1] <= '9')
			return -EINVAL;
		while (*p >= '0' && *p <= '9') {
			val = val * 10U + (uint32_t)(*p - '0');
			if (val > 255U || ++digits > 3U)
				return -EINVAL;
			p++;
		}
		if (oct < 3U) {
			if (*p != '.')
				return -EINVAL;
			p++;
		} else if (*p != '\0') {
			return -EINVAL;
		}
		acc = (acc << 8) | val;
	}
	*out_ip_host32 = acc;
	return 0;
}

int nnp_fmt_tm_port_shaper_cmd(uint8_t hw_port, uint32_t rate_kbps,
			       char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 32U)
		return -EINVAL;
	if (hw_port < 1U || hw_port > 6U ||
	    rate_kbps < NNP_TM_MIN_RATE_KBPS ||
	    rate_kbps > NNP_TM_MAX_RATE_KBPS)
		return -EINVAL;
	n = snprintf(out_buf, out_cap, "port_shaper %u %u\n",
		     (unsigned int)hw_port, (unsigned int)rate_kbps);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_tm_queue_shaper_cmd(uint8_t hw_port, uint8_t qid,
				uint32_t rate_kbps, uint16_t weight16,
				char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 40U)
		return -EINVAL;
	if (hw_port < 1U || hw_port > 6U || qid >= 8U ||
	    rate_kbps < NNP_TM_MIN_RATE_KBPS ||
	    rate_kbps > NNP_TM_MAX_RATE_KBPS || weight16 == 0U)
		return -EINVAL;
	n = snprintf(out_buf, out_cap, "queue_shaper %u %u %u %u\n",
		     (unsigned int)hw_port, (unsigned int)qid,
		     (unsigned int)rate_kbps, (unsigned int)weight16);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_tm_ssch_mode_cmd(uint8_t hw_port, uint8_t sp_mask8,
			     char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 24U)
		return -EINVAL;
	if (hw_port < 1U || hw_port > 6U)
		return -EINVAL;
	/*
	 * FG-131 & FG-W3-091b: On ZX279133 SSCH (`q7` highest .. `q0` lowest),
	 * SP queues MUST form a contiguous high-priority upper prefix (`sp_mask8`
	 * of the form `0xff << k` or `0x00`, i.e., `((~sp_mask8) & ((~sp_mask8) + 1)) == 0`
	 * on 8-bit) so high-priority WRR queues are never starved behind lower-index SP!
	 */
	{
		uint8_t inv = (uint8_t)(~sp_mask8);
		if ((inv & (uint8_t)(inv + 1U)) != 0U)
			return -EINVAL;
	}
	n = snprintf(out_buf, out_cap, "ssch_mode %u 0x%02x\n",
		     (unsigned int)hw_port, (unsigned int)sp_mask8);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_plcr_meter_cmd(uint16_t meter_id, uint32_t cir_kbps,
			   uint32_t pir_kbps, uint32_t burst_ms,
			   char *out_buf, size_t out_cap)
{
	struct nnp_plcr_hw_cfg cfg;
	int err, n;

	if (!out_buf || out_cap < 40U || meter_id > 4095U)
		return -EINVAL;
	err = nnp_plcr_compile_rate_kbps(cir_kbps, pir_kbps, burst_ms, &cfg);
	if (err != 0)
		return err;
	n = snprintf(out_buf, out_cap, "plcr_meter %u %u %u %u\n",
		     (unsigned int)meter_id, (unsigned int)cir_kbps,
		     (unsigned int)pir_kbps, (unsigned int)burst_ms);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_roam_redir_nh_cmd(uint16_t nh_idx, uint8_t dst_hw_port,
			      uint16_t opt_vid, char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 24U)
		return -EINVAL;
	if (nh_idx == 0U || nh_idx >= 1024U ||
	    dst_hw_port < 1U || dst_hw_port > 6U)
		return -EINVAL;
	if (opt_vid != NNP_ROAM_KEEP_VID && opt_vid >= 0x0fffU)
		return -EINVAL;

	if (opt_vid == NNP_ROAM_KEEP_VID)
		n = snprintf(out_buf, out_cap, "nh %u %u\n",
			     (unsigned int)nh_idx, (unsigned int)dst_hw_port);
	else
		n = snprintf(out_buf, out_cap, "nh %u %u %u\n",
			     (unsigned int)nh_idx, (unsigned int)dst_hw_port,
			     (unsigned int)opt_vid);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_roam_redir_mac_cmd(const char *mac_str, uint8_t dst_hw_port,
			       uint16_t opt_vid, char *out_buf, size_t out_cap)
{
	uint8_t mac[6];
	uint8_t mac_or = 0U;
	unsigned int i;
	int err, n;

	if (!out_buf || out_cap < 36U)
		return -EINVAL;
	if (dst_hw_port < 1U || dst_hw_port > 6U)
		return -EINVAL;
	if (opt_vid != NNP_ROAM_KEEP_VID && opt_vid >= 0x0fffU)
		return -EINVAL;
	err = nnp_parse_mac_colon(mac_str, mac);
	if (err != 0)
		return err;
	if ((mac[0] & 0x01U) != 0U)
		return -EINVAL;
	for (i = 0U; i < 6U; ++i)
		mac_or |= mac[i];
	if (mac_or == 0U)
		return -EINVAL;

	if (opt_vid == NNP_ROAM_KEEP_VID)
		n = snprintf(out_buf, out_cap,
			     "mac %02x:%02x:%02x:%02x:%02x:%02x %u\n",
			     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
			     (unsigned int)dst_hw_port);
	else
		n = snprintf(out_buf, out_cap,
			     "mac %02x:%02x:%02x:%02x:%02x:%02x %u %u\n",
			     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
			     (unsigned int)dst_hw_port, (unsigned int)opt_vid);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_acl_flush_cmd(char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 8U)
		return -EINVAL;
	n = snprintf(out_buf, out_cap, "flush\n");
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_acl_del_v4_src_cmd(const char *sip_str, char *out_buf, size_t out_cap)
{
	uint32_t sip = 0U;
	int err, n;

	if (!out_buf || out_cap < 24U)
		return -EINVAL;
	err = nnp_parse_ipv4_host32(sip_str, &sip);
	if (err != 0)
		return err;
	n = snprintf(out_buf, out_cap, "del_v4_src %08x\n", (unsigned int)sip);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_acl_rule_cmd(const struct nnp_leg_acl_rule_spec *spec,
			 char *out_buf, size_t out_cap)
{
	uint8_t key_rw16[16], val_le16[16];
	int err, n;

	if (!spec || !out_buf || out_cap < 64U)
		return -EINVAL;
	/*
	 * FG-W3-092a: Prevent cross-subsystem IDM `metadata[3]` punt-tag spoofing!
	 * An ACL `PUNT_CPU` rule MUST carry `0x4143xxxx` (`NNP_IDM_ACL_TAG_HI16`),
	 * NEVER `0x46414B45` (Fake-IP), `0x574Fxxxx` (WOE), or `0x00004003` (Wiretap)!
	 */
	if (spec->action == NNP_LEG_ACL_ACT_PUNT_CPU) {
		if (((spec->acl_punt_tag32 >> 16) & 0xffffU) != NNP_IDM_ACL_TAG_HI16)
			return -EINVAL;
	}
	err = nnp_ft_compile_sdt14_acl_rule(spec, key_rw16, val_le16);
	if (err != 0)
		return err;

	if (spec->kind == NNP_ACL_KIND_IPV4_SRC_WILDCARD) {
		n = snprintf(out_buf, out_cap,
			     "v4_src %08x %u %u %u %u %u %u %u %08x\n",
			     (unsigned int)spec->v4_sip,
			     (unsigned int)spec->action,
			     (unsigned int)spec->remark_dscp,
			     (unsigned int)spec->new_dscp6,
			     (unsigned int)spec->plcr_enable,
			     (unsigned int)spec->plcr_meter_id,
			     (unsigned int)spec->dst_hw_port,
			     (unsigned int)spec->qid3,
			     (unsigned int)spec->acl_punt_tag32);
	} else if (spec->kind == NNP_ACL_KIND_IPV4_EXACT) {
		n = snprintf(out_buf, out_cap,
			     "v4_exact %08x %08x %u %u %u %u %u %u %u %u %u %u %u %08x\n",
			     (unsigned int)spec->v4_sip,
			     (unsigned int)spec->v4_dip,
			     (unsigned int)spec->sport,
			     (unsigned int)spec->dport,
			     (unsigned int)spec->proto,
			     (unsigned int)spec->src_hw_port,
			     (unsigned int)spec->action,
			     (unsigned int)spec->remark_dscp,
			     (unsigned int)spec->new_dscp6,
			     (unsigned int)spec->plcr_enable,
			     (unsigned int)spec->plcr_meter_id,
			     (unsigned int)spec->dst_hw_port,
			     (unsigned int)spec->qid3,
			     (unsigned int)spec->acl_punt_tag32);
	} else {
		return -EOPNOTSUPP;
	}
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_sqm_policy_cmd(const struct nnp_sqm_policy_spec *spec,
			   char *out_buf, size_t out_cap)
{
	uint8_t row16[16];
	int err, n;

	if (!spec || !out_buf || out_cap < 48U)
		return -EINVAL;
	err = nnp_ft_compile_sdt11_sqm_policy(spec, row16);
	if (err != 0)
		return err;

	if (!spec->valid) {
		n = snprintf(out_buf, out_cap, "clear %u\n",
			     (unsigned int)spec->dscp6);
	} else {
		n = snprintf(out_buf, out_cap,
			     "set %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
			     (unsigned int)spec->dscp6,
			     (unsigned int)spec->dst_hw_port,
			     (unsigned int)spec->pon_uplink,
			     (unsigned int)spec->remark_dscp,
			     (unsigned int)spec->new_dscp6,
			     (unsigned int)spec->chain_next_anchor,
			     (unsigned int)spec->plcr_enable,
			     (unsigned int)spec->qid9,
			     (unsigned int)spec->plcr_meter_id,
			     (unsigned int)spec->pon_gem_id,
			     (unsigned int)spec->alt_wan_hw_port,
			     (unsigned int)spec->alt_is_pon,
			     (unsigned int)spec->alt_pon_qid9);
	}
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

static void nnp_split_mac48_be(const uint8_t mac[6], uint32_t *out_hi32,
			       uint16_t *out_lo16)
{
	*out_hi32 = ((uint32_t)mac[0] << 24) |
		    ((uint32_t)mac[1] << 16) |
		    ((uint32_t)mac[2] << 8) |
		    (uint32_t)mac[3];
	*out_lo16 = (uint16_t)(((uint16_t)mac[4] << 8) | (uint16_t)mac[5]);
}

int nnp_fmt_woe_flush_cmd(char *out_buf, size_t out_cap)
{
	int n;

	if (!out_buf || out_cap < 8U)
		return -EINVAL;
	n = snprintf(out_buf, out_cap, "flush\n");
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_woe_sta_add_cmd(const struct nnp_leg_woe_sta_spec *spec,
			    char *out_buf, size_t out_cap)
{
	uint8_t k8[8], v16[16];
	uint32_t hi32;
	uint16_t lo16;
	int err, n;

	if (!spec || !out_buf || out_cap < 64U)
		return -EINVAL;
	err = nnp_ft_compile_sdt12_woe_sta_rule(spec, k8, v16);
	if (err != 0)
		return err;
	nnp_split_mac48_be(spec->sta_dmac, &hi32, &lo16);
	n = snprintf(out_buf, out_cap,
		     "add %08x %04x %u %u %u %u %u %u %02x %u %u %u\n",
		     (unsigned int)hi32, (unsigned int)lo16,
		     (unsigned int)spec->bss_vid12,
		     (unsigned int)spec->woe_vport,
		     (unsigned int)spec->sta_authorized_8021x,
		     (unsigned int)spec->use_dscp_wmm_tid,
		     (unsigned int)spec->default_tid3,
		     (unsigned int)spec->wcid12,
		     (unsigned int)spec->ba_active_tids_mask8,
		     (unsigned int)spec->bss_idx8,
		     (unsigned int)spec->plcr_enable,
		     (unsigned int)spec->plcr_meter_id12);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_woe_sta_ba_mask_cmd(const char *mac_str, uint16_t bss_vid12,
				uint8_t new_ba_mask8,
				char *out_buf, size_t out_cap)
{
	uint8_t mac[6], k8[8];
	uint32_t hi32;
	uint16_t lo16;
	int err, n;

	if (!out_buf || out_cap < 36U)
		return -EINVAL;
	err = nnp_parse_mac_colon(mac_str, mac);
	if (err != 0)
		return err;
	err = nnp_ft_compile_sdt12_woe_sta_key(mac, bss_vid12, k8);
	if (err != 0)
		return err;
	nnp_split_mac48_be(mac, &hi32, &lo16);
	n = snprintf(out_buf, out_cap, "ba_mask %08x %04x %u %02x\n",
		     (unsigned int)hi32, (unsigned int)lo16,
		     (unsigned int)bss_vid12, (unsigned int)new_ba_mask8);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}

int nnp_fmt_woe_sta_del_cmd(const char *mac_str, uint16_t bss_vid12,
			    char *out_buf, size_t out_cap)
{
	uint8_t mac[6], k8[8];
	uint32_t hi32;
	uint16_t lo16;
	int err, n;

	if (!out_buf || out_cap < 32U)
		return -EINVAL;
	err = nnp_parse_mac_colon(mac_str, mac);
	if (err != 0)
		return err;
	err = nnp_ft_compile_sdt12_woe_sta_key(mac, bss_vid12, k8);
	if (err != 0)
		return err;
	nnp_split_mac48_be(mac, &hi32, &lo16);
	n = snprintf(out_buf, out_cap, "del %08x %04x %u\n",
		     (unsigned int)hi32, (unsigned int)lo16,
		     (unsigned int)bss_vid12);
	return (n > 0 && (size_t)n < out_cap) ? 0 : -ENOSPC;
}
