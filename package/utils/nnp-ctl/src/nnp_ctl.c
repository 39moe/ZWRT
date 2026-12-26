/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_ctl.c — Native NPU Programmable Microcode Offload CLI (`nnp-ctl`)
 *
 * Permanently replaces legacy `znp-native-ctl`. Zero `.znpb` / `.znp2` / `libm`
 * dependency. Strictly < 512B stack frame across ALL functions (-Wframe-larger-than=512).
 */
#define _POSIX_C_SOURCE 200809L
#include "nnp_ctl_api.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int nnp_write_all_fd(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0U;

	if (len == 0U)
		return 0;
	while (off < len) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (w == 0)
			return -EIO;
		off += (size_t)w;
	}
	return 0;
}

static int emit_stdout_checked(const char *s)
{
	return nnp_write_all_fd(STDOUT_FILENO, (const uint8_t *)s, strlen(s));
}

static uint8_t *read_entire_file(const char *path, size_t max_bytes,
				 size_t *out_len)
{
	int fd = open(path, O_RDONLY);
	uint8_t *buf;
	size_t cap = 4096U, used = 0U;

	if (fd < 0)
		return NULL;
	buf = malloc(cap);
	if (!buf) {
		close(fd);
		return NULL;
	}
	for (;;) {
		ssize_t r;
		if (used == cap) {
			size_t ncap = cap * 2U;
			uint8_t *nb;
			if (ncap > max_bytes) {
				free(buf);
				close(fd);
				return NULL;
			}
			nb = realloc(buf, ncap);
			if (!nb) {
				free(buf);
				close(fd);
				return NULL;
			}
			buf = nb;
			cap = ncap;
		}
		r = read(fd, buf + used, cap - used);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return NULL;
		}
		if (r == 0)
			break;
		used += (size_t)r;
	}
	close(fd);
	if (used + 1U <= cap) {
		buf[used] = '\0';
	} else {
		uint8_t *nb = realloc(buf, used + 1U);
		if (!nb) {
			free(buf);
			return NULL;
		}
		buf = nb;
		buf[used] = '\0';
	}
	*out_len = used;
	return buf;
}

static int write_debugfs_cmd(const char *dbg_dir, const char *node,
			     const char *cmd_text, bool dry_run)
{
	size_t plen;
	char *path;
	int fd, err;

	if (dry_run)
		return emit_stdout_checked(cmd_text);

	plen = strlen(dbg_dir) + strlen(node) + 2U;
	path = malloc(plen);
	if (!path)
		return -ENOMEM;
	snprintf(path, plen, "%s/%s", dbg_dir, node);
	fd = open(path, O_WRONLY | O_TRUNC);
	if (fd < 0)
		fd = open(path, O_WRONLY);
	free(path);
	if (fd < 0)
		return -errno;
	err = nnp_write_all_fd(fd, (const uint8_t *)cmd_text, strlen(cmd_text));
	close(fd);
	return err;
}

static int cat_debugfs_node(const char *dbg_dir, const char *node)
{
	size_t plen = strlen(dbg_dir) + strlen(node) + 2U;
	char *path = malloc(plen);
	size_t len = 0U;
	uint8_t *data;
	int err;

	if (!path)
		return 1;
	snprintf(path, plen, "%s/%s", dbg_dir, node);
	data = read_entire_file(path, 1024U * 1024U, &len);
	if (!data) {
		fprintf(stderr, "nnp-ctl: cannot read %s: %s\n",
			path, strerror(errno));
		free(path);
		return 1;
	}
	free(path);
	err = nnp_write_all_fd(STDOUT_FILENO, data, len);
	free(data);
	return (err == 0) ? 0 : 1;
}

static __attribute__((noinline)) int cmd_verify_nnp(int argc, char **argv)
{
	const char *path;
	uint16_t chip = 0U;
	bool has_base_caps = false;
	uint64_t base_caps = 0ULL;
	size_t len = 0U;
	uint8_t *buf;
	struct nnp_parsed_pkg_view *view;
	char *scratch, *req_s, *conf_s;
	int i, err, rc;

	if (argc < 1)
		return 2;
	path = argv[0];
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--chip") == 0 && i + 1 < argc) {
			unsigned long v = strtoul(argv[++i], NULL, 16);
			chip = (v == 0x9132UL || v == 9132UL) ?
			       PPU_CHIP_ZX279132 : PPU_CHIP_ZX279133;
		} else if (strcmp(argv[i], "--base-caps") == 0 && i + 1 < argc) {
			base_caps = strtoull(argv[++i], NULL, 0);
			has_base_caps = true;
		}
	}

	buf = read_entire_file(path, 4U * 1024U * 1024U, &len);
	if (!buf) {
		fprintf(stderr, "nnp-ctl verify-nnp: cannot open %s\n", path);
		return 1;
	}
	view = calloc(1U, sizeof(*view));
	scratch = malloc(1024U);
	req_s = malloc(256U);
	conf_s = malloc(256U);
	if (!view || !scratch || !req_s || !conf_s) {
		free(buf);
		free(view);
		free(scratch);
		free(req_s);
		free(conf_s);
		return 1;
	}
	err = nnp_parse_and_verify_pkg(buf, len, chip, view);
	if (err == 0 && has_base_caps) {
		err = nnp_check_caps_collision(0ULL, base_caps,
					       view->hdr.requires_caps_mask,
					       view->hdr.conflicts_caps_mask);
	}
	free(buf);
	if (err != 0) {
		fprintf(stderr, "nnp-ctl verify-nnp FAILED: errno=%d (%s)\n",
			-err, strerror(-err));
		free(view);
		free(scratch);
		free(req_s);
		free(conf_s);
		return 1;
	}

	(void)nnp_format_caps_human(view->hdr.requires_caps_mask, req_s, 256U);
	(void)nnp_format_caps_human(view->hdr.conflicts_caps_mask, conf_s, 256U);
	snprintf(scratch, 1024U,
		 "OK magic=NNP\\0 ver=%u chip=0x%04x slots=%u tlvs=%u requires=0x%016" PRIx64 " (%s) conflicts=0x%016" PRIx64 " (%s)\n",
		 view->hdr.format_ver, view->hdr.chip_id, view->hdr.slot_count,
		 view->hdr.tlv_count, view->hdr.requires_caps_mask, req_s,
		 view->hdr.conflicts_caps_mask, conf_s);
	rc = (emit_stdout_checked(scratch) == 0) ? 0 : 1;
	free(view);
	free(scratch);
	free(req_s);
	free(conf_s);
	return rc;
}

static __attribute__((noinline)) int cmd_verify_base(int argc, char **argv)
{
	const char *path;
	uint16_t chip = PPU_CHIP_ZX279133;
	size_t len = 0U;
	uint8_t *buf;
	struct nnp_parsed_base_view *bview;
	char *scratch, *caps_s;
	int i, err, rc;

	if (argc < 1)
		return 2;
	path = argv[0];
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--chip") == 0 && i + 1 < argc) {
			unsigned long v = strtoul(argv[++i], NULL, 0);
			chip = (v == 0x9132UL || v == 9132UL) ?
			       PPU_CHIP_ZX279132 : PPU_CHIP_ZX279133;
		}
	}
	buf = read_entire_file(path, 4U * 1024U * 1024U, &len);
	if (!buf) {
		fprintf(stderr, "nnp-ctl verify-base: cannot open %s\n", path);
		return 1;
	}
	bview = calloc(1U, sizeof(*bview));
	scratch = malloc(1024U);
	caps_s = malloc(256U);
	if (!bview || !scratch || !caps_s) {
		free(buf);
		free(bview);
		free(scratch);
		free(caps_s);
		return 1;
	}
	err = nnp_parse_and_verify_base_image(buf, len, chip, bview);
	free(buf);
	if (err != 0) {
		fprintf(stderr, "nnp-ctl verify-base FAILED: errno=%d (%s)\n",
			-err, strerror(-err));
		free(bview);
		free(scratch);
		free(caps_s);
		return 1;
	}
	(void)nnp_format_caps_human(bview->manifest.builtin_caps_mask,
				    caps_s, 256U);
	snprintf(scratch, 1024U,
		 "OK magic=NNBM profile=%.23s chip=0x%04x first_pc=%u offload_pool=[%u..%u) builtin_caps=0x%016" PRIx64 " (%s)\n",
		 bview->manifest.profile_prefix, bview->manifest.chip_id,
		 bview->manifest.base_zone_end_pc,
		 bview->manifest.offload_pool_start,
		 bview->manifest.offload_pool_end,
		 bview->manifest.builtin_caps_mask, caps_s);
	rc = (emit_stdout_checked(scratch) == 0) ? 0 : 1;
	free(bview);
	free(scratch);
	free(caps_s);
	return rc;
}

static __attribute__((noinline)) int cmd_selftest(void)
{
	uint64_t *tail = calloc(NNP_TAIL80_SLOTS, sizeof(uint64_t));
	struct nnp_woe_sta_spec *ws = calloc(1U, sizeof(*ws));
	struct nnp_plcr_hw_cfg plcr;
	struct nnp_idm_rx_info rx;
	uint8_t k8[8], v16[16];
	uint32_t tcrc;
	bool ok = true;

	if (!tail || !ws) {
		free(tail);
		free(ws);
		return 1;
	}
	nnp_synthesize_tail80(tail);
	tcrc = nnp_crc32_be59_words(tail, NNP_TAIL80_SLOTS);
	free(tail);
	if (tcrc != PPU_TAIL80_BE59_CRC32)
		ok = false;
	if (nnp_plcr_compile_rate_kbps(100000U, 100000U, 10U, &plcr) != 0 ||
	    plcr.cir_tokens_per_tick != 2270U)
		ok = false;
	if (nnp_check_caps_collision(0ULL, NNP_BASE_MINIMAL_CAPS | NNP_CAP_PPPOE,
				     NNP_CAP_ANCHOR_L3_PARSED, NNP_CAP_PPPOE) != -EEXIST)
		ok = false;
	/* Phase-2 W3-G93 selftest checks: SDT 12 WOE 543-WCID + 0x574F4003 4-tag IDM demux */
	ws->sta_dmac[0] = 0x02U;
	ws->sta_dmac[5] = 0x01U;
	ws->woe_vport = NNP_WOE_BAND1_VPORT;
	ws->wcid12 = NNP_WOE_MAX_WCID;
	ws->sta_authorized_8021x = 1U;
	ws->ba_active_tids_mask8 = 0xffU;
	if (nnp_ft_compile_sdt12_woe_sta_rule(ws, k8, v16) != 0)
		ok = false;
	ws->wcid12 = NNP_WOE_MAX_WCID + 1U;
	if (nnp_ft_compile_sdt12_woe_sta_rule(ws, k8, v16) != -EINVAL)
		ok = false;
	free(ws);
	if (nnp_idm_classify_rx_desc(64U, 0x574F4003U, 6U, 2048U, &rx) != 0 ||
	    !rx.is_woe_ba_warmup || rx.is_wiretap_mirror || rx.woe_tid3 != 4U ||
	    rx.woe_wcid12 != 3U)
		ok = false;
	if (!ok)
		return 1;
	return (emit_stdout_checked(
		"nnp-ctl selftest: PASS (tail80=0xd93c938f, plcr_344m=2270, caps_gate=OK, woe_wcid543=OK, idm_4tag=OK)\n") == 0) ? 0 : 1;
}

static void print_usage(void)
{
	fprintf(stderr,
		"Usage: nnp-ctl <command> [args]\n"
		"  load-base   <nnp.bin|prefix-nnp.bin> [--force-unload-nnp] [--dry-run]\n"
		"  load-nnp    <module.nnp> [--dry-run]\n"
		"  unload-nnp  <slot_or_name> [--dry-run]\n"
		"  list-slots | caps | ft-stats | tm-stats | acl-stats | sqm-stats | woe-stats | pon-status [--debugfs-dir <dir>]\n"
		"  diff-hwdump <dump_a.json> <dump_b.json>\n"
		"  verify-nnp  <module.nnp> [--chip 9133|9132] [--base-caps <hex>]\n"
		"  verify-base <base.bin> [--chip 9133|9132]\n"
		"  tm-shape    port <port> <kbps> | queue <port> <qid> <kbps> <wt> | ssch <port> <sp_hex> [--dry-run]\n"
		"  plcr-meter  <meter_id> <cir_kbps> <pir_kbps> <burst_ms> [--dry-run]\n"
		"  roam-redir  nh <nh_idx> <dst_port> [vid] | mac <aa:bb:cc:dd:ee:ff> <dst_port> [vid] [--dry-run]\n"
		"  acl-rule    flush | del-v4-src <sip> | add-v4-src <sip> <act> [rmk dscp plcr mtr port qid tag] | add-v4-exact <sip> <dip> <sp> <dp> <proto> <in_port> <act> [rmk dscp plcr mtr port qid tag] [--dry-run]\n"
		"  sqm-policy  clear <dscp6> | set <dscp6> <port> <pon> <rmk> <new_dscp> <chain> <plcr> <qid9> <meter> <gem> <alt_port> <alt_pon> <alt_qid9> [--dry-run]\n"
		"  woe-sta     flush | del <mac> <vid> | ba-mask <mac> <vid> <mask_hex> | add <mac> <vid> <vport> <auth> <use_dscp> <def_tid> <wcid> <ba_hex> <bss> <plcr> <meter> [--dry-run]\n"
		"  plcr        <cir_kbps> <pir_kbps> <burst_ms>\n"
		"  selftest\n");
}

static int parse_acl_action_token(const char *tok, uint8_t *out_act)
{
	char *end = NULL;
	unsigned long v;

	if (!tok || tok[0] == '\0' || !out_act)
		return -EINVAL;
	if (strcmp(tok, "pass") == 0 || strcmp(tok, "pass-next") == 0) {
		*out_act = NNP_ACL_ACT_PASS_NEXT;
		return 0;
	}
	if (strcmp(tok, "drop") == 0) {
		*out_act = NNP_ACL_ACT_DROP;
		return 0;
	}
	if (strcmp(tok, "punt") == 0) {
		*out_act = NNP_ACL_ACT_PUNT_CPU;
		return 0;
	}
	if (strcmp(tok, "forward") == 0 || strcmp(tok, "redirect") == 0) {
		*out_act = NNP_ACL_ACT_FORWARD;
		return 0;
	}
	errno = 0;
	v = strtoul(tok, &end, 0);
	if (errno != 0 || end == tok || *end != '\0' || v > 3UL)
		return -EINVAL;
	*out_act = (uint8_t)v;
	return 0;
}

static __attribute__((noinline)) int
cmd_acl_rule(const char *dbg_dir, int argc, char **argv)
{
	struct nnp_acl_rule_spec *sp;
	char *cbuf;
	bool dry = false;
	int i, eff = 0, err, rc;
	char *args[20];

	for (i = 0; i < argc && eff < 20; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = true;
		else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
			dbg_dir = argv[++i];
		else
			args[eff++] = argv[i];
	}
	if (eff < 1) {
		print_usage();
		return 2;
	}
	sp = calloc(1U, sizeof(*sp));
	cbuf = malloc(160U);
	if (!sp || !cbuf) {
		free(sp);
		free(cbuf);
		return 1;
	}
	if (strcmp(args[0], "flush") == 0) {
		err = nnp_fmt_acl_flush_cmd(cbuf, 160U);
	} else if (strcmp(args[0], "del-v4-src") == 0 && eff >= 2) {
		err = nnp_fmt_acl_del_v4_src_cmd(args[1], cbuf, 160U);
	} else if (strcmp(args[0], "add-v4-src") == 0 && eff >= 3) {
		sp->kind = NNP_ACL_KIND_IPV4_SRC_WILDCARD;
		err = nnp_parse_ipv4_host32(args[1], &sp->v4_sip);
		if (err == 0)
			err = parse_acl_action_token(args[2], &sp->action);
		if (err == 0) {
			if (eff > 3) sp->remark_dscp = (uint8_t)strtoul(args[3], NULL, 0);
			if (eff > 4) sp->new_dscp6 = (uint8_t)strtoul(args[4], NULL, 0);
			if (eff > 5) sp->plcr_enable = (uint8_t)strtoul(args[5], NULL, 0);
			if (eff > 6) sp->plcr_meter_id = (uint16_t)strtoul(args[6], NULL, 0);
			if (eff > 7) sp->dst_hw_port = (uint8_t)strtoul(args[7], NULL, 0);
			if (eff > 8) sp->qid3 = (uint8_t)strtoul(args[8], NULL, 0);
			if (eff > 9) sp->acl_punt_tag32 = (uint32_t)strtoul(args[9], NULL, 0);
			err = nnp_fmt_acl_rule_cmd(sp, cbuf, 160U);
		}
	} else if (strcmp(args[0], "add-v4-exact") == 0 && eff >= 8) {
		sp->kind = NNP_ACL_KIND_IPV4_EXACT;
		err = nnp_parse_ipv4_host32(args[1], &sp->v4_sip);
		if (err == 0)
			err = nnp_parse_ipv4_host32(args[2], &sp->v4_dip);
		if (err == 0)
			err = parse_acl_action_token(args[7], &sp->action);
		if (err == 0) {
			sp->sport = (uint16_t)strtoul(args[3], NULL, 0);
			sp->dport = (uint16_t)strtoul(args[4], NULL, 0);
			sp->proto = (uint8_t)strtoul(args[5], NULL, 0);
			sp->src_hw_port = (uint8_t)strtoul(args[6], NULL, 0);
			if (eff > 8) sp->remark_dscp = (uint8_t)strtoul(args[8], NULL, 0);
			if (eff > 9) sp->new_dscp6 = (uint8_t)strtoul(args[9], NULL, 0);
			if (eff > 10) sp->plcr_enable = (uint8_t)strtoul(args[10], NULL, 0);
			if (eff > 11) sp->plcr_meter_id = (uint16_t)strtoul(args[11], NULL, 0);
			if (eff > 12) sp->dst_hw_port = (uint8_t)strtoul(args[12], NULL, 0);
			if (eff > 13) sp->qid3 = (uint8_t)strtoul(args[13], NULL, 0);
			if (eff > 14) sp->acl_punt_tag32 = (uint32_t)strtoul(args[14], NULL, 0);
			err = nnp_fmt_acl_rule_cmd(sp, cbuf, 160U);
		}
	} else {
		free(sp);
		free(cbuf);
		print_usage();
		return 2;
	}
	free(sp);
	if (err != 0) {
		fprintf(stderr, "nnp-ctl acl-rule rejected: %s\n", strerror(-err));
		free(cbuf);
		return 1;
	}
	rc = (write_debugfs_cmd(dbg_dir, "acl_ctl", cbuf, dry) == 0) ? 0 : 1;
	free(cbuf);
	return rc;
}

static __attribute__((noinline)) int
cmd_sqm_policy(const char *dbg_dir, int argc, char **argv)
{
	struct nnp_sqm_policy_spec *sp;
	char *cbuf;
	bool dry = false;
	int i, eff = 0, err, rc;
	char *args[20];

	for (i = 0; i < argc && eff < 20; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = true;
		else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
			dbg_dir = argv[++i];
		else
			args[eff++] = argv[i];
	}
	if (eff < 2) {
		print_usage();
		return 2;
	}
	sp = calloc(1U, sizeof(*sp));
	cbuf = malloc(160U);
	if (!sp || !cbuf) {
		free(sp);
		free(cbuf);
		return 1;
	}
	if (strcmp(args[0], "clear") == 0) {
		sp->dscp6 = (uint8_t)strtoul(args[1], NULL, 0);
		sp->valid = 0U;
		err = nnp_fmt_sqm_policy_cmd(sp, cbuf, 160U);
	} else if (strcmp(args[0], "set") == 0 && eff >= 14) {
		sp->dscp6 = (uint8_t)strtoul(args[1], NULL, 0);
		sp->valid = 1U;
		sp->dst_hw_port = (uint8_t)strtoul(args[2], NULL, 0);
		sp->pon_uplink = (uint8_t)strtoul(args[3], NULL, 0);
		sp->remark_dscp = (uint8_t)strtoul(args[4], NULL, 0);
		sp->new_dscp6 = (uint8_t)strtoul(args[5], NULL, 0);
		sp->chain_next_anchor = (uint8_t)strtoul(args[6], NULL, 0);
		sp->plcr_enable = (uint8_t)strtoul(args[7], NULL, 0);
		sp->qid9 = (uint16_t)strtoul(args[8], NULL, 0);
		sp->plcr_meter_id = (uint16_t)strtoul(args[9], NULL, 0);
		sp->pon_gem_id = (uint16_t)strtoul(args[10], NULL, 0);
		sp->alt_wan_hw_port = (uint8_t)strtoul(args[11], NULL, 0);
		sp->alt_is_pon = (uint8_t)strtoul(args[12], NULL, 0);
		sp->alt_pon_qid9 = (uint16_t)strtoul(args[13], NULL, 0);
		err = nnp_fmt_sqm_policy_cmd(sp, cbuf, 160U);
	} else {
		free(sp);
		free(cbuf);
		print_usage();
		return 2;
	}
	free(sp);
	if (err != 0) {
		fprintf(stderr, "nnp-ctl sqm-policy rejected: %s\n", strerror(-err));
		free(cbuf);
		return 1;
	}
	rc = (write_debugfs_cmd(dbg_dir, "sqm_ctl", cbuf, dry) == 0) ? 0 : 1;
	free(cbuf);
	return rc;
}

static __attribute__((noinline)) int
cmd_woe_sta(const char *dbg_dir, int argc, char **argv)
{
	struct nnp_woe_sta_spec *sp;
	char *cbuf;
	bool dry = false;
	int i, eff = 0, err, rc;
	char *args[20];

	for (i = 0; i < argc && eff < 20; i++) {
		if (strcmp(argv[i], "--dry-run") == 0)
			dry = true;
		else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
			dbg_dir = argv[++i];
		else
			args[eff++] = argv[i];
	}
	if (eff < 1) {
		print_usage();
		return 2;
	}
	sp = calloc(1U, sizeof(*sp));
	cbuf = malloc(160U);
	if (!sp || !cbuf) {
		free(sp);
		free(cbuf);
		return 1;
	}
	if (strcmp(args[0], "flush") == 0) {
		err = nnp_fmt_woe_flush_cmd(cbuf, 160U);
	} else if (strcmp(args[0], "del") == 0 && eff >= 3) {
		err = nnp_fmt_woe_sta_del_cmd(args[1],
					      (uint16_t)strtoul(args[2], NULL, 0),
					      cbuf, 160U);
	} else if (strcmp(args[0], "ba-mask") == 0 && eff >= 4) {
		unsigned long m = strtoul(args[3], NULL, 0);
		err = (m > 0xffUL) ? -EINVAL :
		      nnp_fmt_woe_sta_ba_mask_cmd(args[1],
						  (uint16_t)strtoul(args[2], NULL, 0),
						  (uint8_t)m, cbuf, 160U);
	} else if (strcmp(args[0], "add") == 0 && eff >= 12) {
		err = nnp_parse_mac_colon(args[1], sp->sta_dmac);
		if (err == 0) {
			unsigned long bm = strtoul(args[8], NULL, 0);
			if (bm > 0xffUL) {
				err = -EINVAL;
			} else {
				sp->bss_vid12 = (uint16_t)strtoul(args[2], NULL, 0);
				sp->woe_vport = (uint8_t)strtoul(args[3], NULL, 0);
				sp->sta_authorized_8021x = (uint8_t)strtoul(args[4], NULL, 0);
				sp->use_dscp_wmm_tid = (uint8_t)strtoul(args[5], NULL, 0);
				sp->default_tid3 = (uint8_t)strtoul(args[6], NULL, 0);
				sp->wcid12 = (uint16_t)strtoul(args[7], NULL, 0);
				sp->ba_active_tids_mask8 = (uint8_t)bm;
				sp->bss_idx8 = (uint8_t)strtoul(args[9], NULL, 0);
				sp->plcr_enable = (uint8_t)strtoul(args[10], NULL, 0);
				sp->plcr_meter_id12 = (uint16_t)strtoul(args[11], NULL, 0);
				err = nnp_fmt_woe_sta_add_cmd(sp, cbuf, 160U);
			}
		}
	} else {
		free(sp);
		free(cbuf);
		print_usage();
		return 2;
	}
	free(sp);
	if (err != 0) {
		fprintf(stderr, "nnp-ctl woe-sta rejected: %s\n", strerror(-err));
		free(cbuf);
		return 1;
	}
	rc = (write_debugfs_cmd(dbg_dir, "woe_ctl", cbuf, dry) == 0) ? 0 : 1;
	free(cbuf);
	return rc;
}

int main(int argc, char **argv)
{
	const char *dbg_dir = getenv("NNP_DBG_DIR");
	char cmd_buf[160];
	int i, err;

	if (!dbg_dir || dbg_dir[0] == '\0')
		dbg_dir = NNP_DEFAULT_DEBUGFS_DIR;
	if (argc < 2) {
		print_usage();
		return 2;
	}

	if (strcmp(argv[1], "selftest") == 0)
		return cmd_selftest();
	if (strcmp(argv[1], "verify-nnp") == 0)
		return cmd_verify_nnp(argc - 2, argv + 2);
	if (strcmp(argv[1], "verify-base") == 0)
		return cmd_verify_base(argc - 2, argv + 2);
	if (strcmp(argv[1], "acl-rule") == 0)
		return cmd_acl_rule(dbg_dir, argc - 2, argv + 2);
	if (strcmp(argv[1], "sqm-policy") == 0)
		return cmd_sqm_policy(dbg_dir, argc - 2, argv + 2);
	if (strcmp(argv[1], "woe-sta") == 0)
		return cmd_woe_sta(dbg_dir, argc - 2, argv + 2);

	if (strcmp(argv[1], "load-base") == 0) {
		bool force_u = false, dry = false;
		if (argc < 3) {
			print_usage();
			return 2;
		}
		for (i = 3; i < argc; i++) {
			if (strcmp(argv[i], "--force-unload-nnp") == 0)
				force_u = true;
			else if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		err = nnp_fmt_load_base_cmd(argv[2], force_u,
					    cmd_buf, sizeof(cmd_buf));
		if (err != 0) {
			fprintf(stderr, "nnp-ctl load-base rejected '%s': %s\n",
				argv[2], strerror(-err));
			return 1;
		}
		err = write_debugfs_cmd(dbg_dir, "base_ctl", cmd_buf, dry);
		return (err == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "load-nnp") == 0) {
		bool dry = false;
		if (argc < 3) {
			print_usage();
			return 2;
		}
		for (i = 3; i < argc; i++) {
			if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		err = nnp_fmt_load_nnp_cmd(argv[2], cmd_buf, sizeof(cmd_buf));
		if (err != 0) {
			fprintf(stderr, "nnp-ctl load-nnp rejected '%s': %s\n",
				argv[2], strerror(-err));
			return 1;
		}
		err = write_debugfs_cmd(dbg_dir, "nnp_ctl", cmd_buf, dry);
		return (err == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "unload-nnp") == 0) {
		bool dry = false;
		if (argc < 3) {
			print_usage();
			return 2;
		}
		for (i = 3; i < argc; i++) {
			if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		err = nnp_fmt_unload_nnp_cmd(argv[2], cmd_buf, sizeof(cmd_buf));
		if (err != 0) {
			fprintf(stderr, "nnp-ctl unload-nnp rejected '%s': %s\n",
				argv[2], strerror(-err));
			return 1;
		}
		err = write_debugfs_cmd(dbg_dir, "nnp_ctl", cmd_buf, dry);
		return (err == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "list-slots") == 0 ||
	    strcmp(argv[1], "caps") == 0 ||
	    strcmp(argv[1], "ft-stats") == 0 ||
	    strcmp(argv[1], "tm-stats") == 0 ||
	    strcmp(argv[1], "acl-stats") == 0 ||
	    strcmp(argv[1], "sqm-stats") == 0 ||
	    strcmp(argv[1], "woe-stats") == 0 ||
	    strcmp(argv[1], "pon-status") == 0) {
		const char *node =
			(strcmp(argv[1], "list-slots") == 0) ? "nnp_slots" :
			(strcmp(argv[1], "caps") == 0) ? "nnp_caps" :
			(strcmp(argv[1], "tm-stats") == 0) ? "tm_ctl" :
			(strcmp(argv[1], "acl-stats") == 0) ? "acl_ctl" :
			(strcmp(argv[1], "sqm-stats") == 0) ? "sqm_ctl" :
			(strcmp(argv[1], "woe-stats") == 0) ? "woe_ctl" :
			(strcmp(argv[1], "pon-status") == 0) ? "hw-dump" : "ft_stats";
		for (i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		return cat_debugfs_node(dbg_dir, node);
	}

	if (strcmp(argv[1], "diff-hwdump") == 0) {
		size_t la = 0U, lb = 0U;
		uint8_t *ba, *bb;
		char *diff_out;
		int rc;
		if (argc < 4) {
			print_usage();
			return 2;
		}
		ba = read_entire_file(argv[2], 1024U * 1024U, &la);
		bb = read_entire_file(argv[3], 1024U * 1024U, &lb);
		diff_out = malloc(4096U);
		if (!ba || !bb || !diff_out) {
			free(ba);
			free(bb);
			free(diff_out);
			return 1;
		}
		rc = nnp_diff_hwdump_text((const char *)ba, (const char *)bb,
					  diff_out, 4096U);
		free(ba);
		free(bb);
		if (rc < 0) {
			free(diff_out);
			return 1;
		}
		(void)emit_stdout_checked(diff_out);
		free(diff_out);
		return 0;
	}

	if (strcmp(argv[1], "plcr") == 0 && argc >= 5) {
		struct nnp_plcr_hw_cfg cfg;
		uint32_t cir = (uint32_t)strtoul(argv[2], NULL, 10);
		uint32_t pir = (uint32_t)strtoul(argv[3], NULL, 10);
		uint32_t bms = (uint32_t)strtoul(argv[4], NULL, 10);
		if (nnp_plcr_compile_rate_kbps(cir, pir, bms, &cfg) != 0)
			return 1;
		snprintf(cmd_buf, sizeof(cmd_buf),
			 "cir_tok=%u pir_tok=%u cbs_B=%u pbs_B=%u tick_div=%u\n",
			 cfg.cir_tokens_per_tick, cfg.pir_tokens_per_tick,
			 cfg.cbs_bytes, cfg.pbs_bytes, cfg.tick_div);
		return (emit_stdout_checked(cmd_buf) == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "tm-shape") == 0 && argc >= 5) {
		bool dry = false;
		for (i = 2; i < argc; i++) {
			if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		if (strcmp(argv[2], "port") == 0) {
			err = nnp_fmt_tm_port_shaper_cmd(
				(uint8_t)strtoul(argv[3], NULL, 0),
				(uint32_t)strtoul(argv[4], NULL, 10),
				cmd_buf, sizeof(cmd_buf));
		} else if (strcmp(argv[2], "queue") == 0 && argc >= 7) {
			err = nnp_fmt_tm_queue_shaper_cmd(
				(uint8_t)strtoul(argv[3], NULL, 0),
				(uint8_t)strtoul(argv[4], NULL, 0),
				(uint32_t)strtoul(argv[5], NULL, 10),
				(uint16_t)strtoul(argv[6], NULL, 10),
				cmd_buf, sizeof(cmd_buf));
		} else if (strcmp(argv[2], "ssch") == 0) {
			unsigned long m = strtoul(argv[4], NULL, 0);
			err = (m > 0xffUL) ? -EINVAL :
			      nnp_fmt_tm_ssch_mode_cmd(
				      (uint8_t)strtoul(argv[3], NULL, 0),
				      (uint8_t)m, cmd_buf, sizeof(cmd_buf));
		} else {
			print_usage();
			return 2;
		}
		if (err != 0) {
			fprintf(stderr, "nnp-ctl tm-shape rejected: %s\n", strerror(-err));
			return 1;
		}
		return (write_debugfs_cmd(dbg_dir, "tm_ctl", cmd_buf, dry) == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "plcr-meter") == 0 && argc >= 6) {
		bool dry = false;
		unsigned long mid = strtoul(argv[2], NULL, 0);
		for (i = 6; i < argc; i++) {
			if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		err = (mid > 4095UL) ? -EINVAL :
		      nnp_fmt_plcr_meter_cmd(
			      (uint16_t)mid,
			      (uint32_t)strtoul(argv[3], NULL, 10),
			      (uint32_t)strtoul(argv[4], NULL, 10),
			      (uint32_t)strtoul(argv[5], NULL, 10),
			      cmd_buf, sizeof(cmd_buf));
		if (err != 0) {
			fprintf(stderr, "nnp-ctl plcr-meter rejected: %s\n", strerror(-err));
			return 1;
		}
		return (write_debugfs_cmd(dbg_dir, "tm_ctl", cmd_buf, dry) == 0) ? 0 : 1;
	}

	if (strcmp(argv[1], "roam-redir") == 0 && argc >= 5) {
		bool dry = false;
		uint16_t vid = NNP_ROAM_KEEP_VID;
		if (argc >= 6 && strncmp(argv[5], "--", 2U) != 0)
			vid = (uint16_t)strtoul(argv[5], NULL, 0);
		for (i = 5; i < argc; i++) {
			if (strcmp(argv[i], "--dry-run") == 0)
				dry = true;
			else if (strcmp(argv[i], "--debugfs-dir") == 0 && i + 1 < argc)
				dbg_dir = argv[++i];
		}
		if (strcmp(argv[2], "nh") == 0) {
			err = nnp_fmt_roam_redir_nh_cmd(
				(uint16_t)strtoul(argv[3], NULL, 0),
				(uint8_t)strtoul(argv[4], NULL, 0),
				vid, cmd_buf, sizeof(cmd_buf));
		} else if (strcmp(argv[2], "mac") == 0) {
			err = nnp_fmt_roam_redir_mac_cmd(
				argv[3],
				(uint8_t)strtoul(argv[4], NULL, 0),
				vid, cmd_buf, sizeof(cmd_buf));
		} else {
			print_usage();
			return 2;
		}
		if (err != 0) {
			fprintf(stderr, "nnp-ctl roam-redir rejected: %s\n", strerror(-err));
			return 1;
		}
		return (write_debugfs_cmd(dbg_dir, "nh_redir", cmd_buf, dry) == 0) ? 0 : 1;
	}

	print_usage();
	return 2;
}
