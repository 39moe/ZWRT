// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops flow: NPU acceleration path diagnosis.
 *
 * Dumps the hardware flow table (ZCAM/DDR) and joins it with
 * /proc/net/nf_conntrack, so an operator can see:
 *   - how many live connections are hardware-offloaded vs software-only;
 *   - hardware flow table occupancy (zcam/ddr) and flag breakdown;
 *   - the busiest hardware flows with their real 5-tuple;
 *   - connections that the kernel keeps in the software path, with hints.
 */
#include "ops_common.h"

#define OPS_CT_MAX		1024U
#define OPS_FLOW_TOP_DEFAULT	10U

struct ct_ent {
	bool     v6;
	uint8_t  proto;
	char     sip[64];
	char     dip[64];
	uint16_t sport;
	uint16_t dport;
	bool     hw_flag;
	bool     sw_flag;
	uint64_t packets;
	uint64_t bytes;
	uint8_t  k_orig[16];
	uint8_t  k_repl[16];
	bool     matched;
};

struct flow_row {
	const struct zte_npu_flow_record *fr;
	int      ct_idx;
};

static uint32_t v6_nppt_crc32(uint32_t crc, const uint8_t *data, size_t len)
{
	while (len--) {
		crc ^= (uint32_t)(*data++) << 24;
		for (int bit = 0; bit < 8; bit++)
			crc = (crc & 0x80000000U) ?
			      ((crc << 1) ^ 0x04c11db7U) : (crc << 1);
	}
	return crc;
}

/* Same layout the ZX279133 fast-path uses (and sqm_ctl_conn.c matches). */
static void npu_tuple_key(bool is_v6, uint8_t proto,
			  const uint8_t src[16], const uint8_t dst[16],
			  uint16_t sport, uint16_t dport, uint8_t out[16])
{
	memset(out, 0, 16);
	out[3] = (uint8_t)(dport & 0xffU);
	out[4] = (uint8_t)((dport >> 8) & 0xffU);
	out[5] = (uint8_t)(sport & 0xffU);
	out[6] = (uint8_t)((sport >> 8) & 0xffU);
	if (!is_v6) {
		uint32_t dip = ((uint32_t)dst[0] << 24) | ((uint32_t)dst[1] << 16) |
			       ((uint32_t)dst[2] << 8) | (uint32_t)dst[3];
		uint32_t sip = ((uint32_t)src[0] << 24) | ((uint32_t)src[1] << 16) |
			       ((uint32_t)src[2] << 8) | (uint32_t)src[3];

		out[7]  = (uint8_t)(dip & 0xffU);
		out[8]  = (uint8_t)((dip >> 8) & 0xffU);
		out[9]  = (uint8_t)((dip >> 16) & 0xffU);
		out[10] = (uint8_t)((dip >> 24) & 0xffU);
		out[11] = (uint8_t)(sip & 0xffU);
		out[12] = (uint8_t)((sip >> 8) & 0xffU);
		out[13] = (uint8_t)((sip >> 16) & 0xffU);
		out[14] = (uint8_t)((sip >> 24) & 0xffU);
	} else {
		uint32_t dc = v6_nppt_crc32(0, dst, 16);
		uint32_t sc;

		dc = v6_nppt_crc32(dc, src, 16);
		sc = v6_nppt_crc32(0, src, 16);
		sc = v6_nppt_crc32(sc, dst, 16);
		out[7]  = (uint8_t)(dc & 0xffU);
		out[8]  = (uint8_t)((dc >> 8) & 0xffU);
		out[9]  = (uint8_t)((dc >> 16) & 0xffU);
		out[10] = (uint8_t)((dc >> 24) & 0xffU);
		out[11] = (uint8_t)(sc & 0xffU);
		out[12] = (uint8_t)((sc >> 8) & 0xffU);
		out[13] = (uint8_t)((sc >> 16) & 0xffU);
		out[14] = (uint8_t)((sc >> 24) & 0xffU);
	}
	out[15] = proto;
}

static bool parse_ip(const char *s, bool v6, uint8_t out[16])
{
	memset(out, 0, 16);
	if (v6)
		return inet_pton(AF_INET6, s, out) == 1;
	return inet_pton(AF_INET, s, out) == 1;
}

struct ct_parse {
	char sip[64], dip[64], r_sip[64], r_dip[64];
	unsigned int sport, dport, r_sport, r_dport;
	int nsrc, ndst, nsp, ndp;
	bool hw, sw;
	uint64_t packets, bytes;
};

static void ct_handle_line(char *line, struct ct_ent *ents, size_t cap,
			   size_t *n_out, size_t *total_out)
{
	struct ct_parse p;
	bool v6;
	uint8_t proto = 0;
	char *save = NULL, *tok;
	int idx = 0;

	memset(&p, 0, sizeof(p));
	if (!strncmp(line, "ipv4", 4))
		v6 = false;
	else if (!strncmp(line, "ipv6", 4))
		v6 = true;
	else
		return;

	for (tok = strtok_r(line, " \t\r\n", &save); tok;
	     tok = strtok_r(NULL, " \t\r\n", &save), idx++) {
		if (idx == 2) {
			if (!strcmp(tok, "tcp"))
				proto = IPPROTO_TCP;
			else if (!strcmp(tok, "udp"))
				proto = IPPROTO_UDP;
		} else if (!strncmp(tok, "src=", 4)) {
			if (p.nsrc == 0)
				snprintf(p.sip, sizeof(p.sip), "%s", tok + 4);
			else if (p.nsrc == 1)
				snprintf(p.r_sip, sizeof(p.r_sip), "%s", tok + 4);
			p.nsrc++;
		} else if (!strncmp(tok, "dst=", 4)) {
			if (p.ndst == 0)
				snprintf(p.dip, sizeof(p.dip), "%s", tok + 4);
			else if (p.ndst == 1)
				snprintf(p.r_dip, sizeof(p.r_dip), "%s", tok + 4);
			p.ndst++;
		} else if (!strncmp(tok, "sport=", 6)) {
			if (p.nsp == 0)
				p.sport = (unsigned int)strtoul(tok + 6, NULL, 10);
			else if (p.nsp == 1)
				p.r_sport = (unsigned int)strtoul(tok + 6, NULL, 10);
			p.nsp++;
		} else if (!strncmp(tok, "dport=", 6)) {
			if (p.ndp == 0)
				p.dport = (unsigned int)strtoul(tok + 6, NULL, 10);
			else if (p.ndp == 1)
				p.r_dport = (unsigned int)strtoul(tok + 6, NULL, 10);
			p.ndp++;
		} else if (!strcmp(tok, "[HW_OFFLOAD]")) {
			p.hw = true;
		} else if (!strcmp(tok, "[OFFLOAD]")) {
			p.sw = true;
		} else if (!strncmp(tok, "packets=", 8) && p.packets == 0ULL) {
			p.packets = strtoull(tok + 8, NULL, 10);
		} else if (!strncmp(tok, "bytes=", 6) && p.bytes == 0ULL) {
			p.bytes = strtoull(tok + 6, NULL, 10);
		}
	}

	(*total_out)++;
	if (!proto || !p.sip[0] || !p.dip[0] || *n_out >= cap)
		return;
	if (p.sport > 65535U || p.dport > 65535U ||
	    p.r_sport > 65535U || p.r_dport > 65535U)
		return;

	struct ct_ent *e = &ents[*n_out];
	uint8_t sb[16], db[16], rsb[16], rdb[16];

	memset(e, 0, sizeof(*e));
	if (!parse_ip(p.sip, v6, sb) || !parse_ip(p.dip, v6, db))
		return;
	if (!p.r_sip[0] || !parse_ip(p.r_sip, v6, rsb))
		memcpy(rsb, db, 16);
	if (!p.r_dip[0] || !parse_ip(p.r_dip, v6, rdb))
		memcpy(rdb, sb, 16);
	if (!p.r_sport)
		p.r_sport = p.dport;
	if (!p.r_dport)
		p.r_dport = p.sport;

	npu_tuple_key(v6, proto, sb, db, (uint16_t)p.sport,
		      (uint16_t)p.dport, e->k_orig);
	npu_tuple_key(v6, proto, rsb, rdb, (uint16_t)p.r_sport,
		      (uint16_t)p.r_dport, e->k_repl);

	e->v6 = v6;
	e->proto = proto;
	snprintf(e->sip, sizeof(e->sip), "%s", p.sip);
	snprintf(e->dip, sizeof(e->dip), "%s", p.dip);
	e->sport = (uint16_t)p.sport;
	e->dport = (uint16_t)p.dport;
	e->hw_flag = p.hw;
	e->sw_flag = p.sw;
	e->packets = p.packets;
	e->bytes = p.bytes;
	(*n_out)++;
}

static const char *proto_name(uint8_t p)
{
	switch (p) {
	case IPPROTO_TCP: return "tcp";
	case IPPROTO_UDP: return "udp";
	default: return "?";
	}
}

static int cmp_row_desc(const void *a, const void *b)
{
	const struct flow_row *ra = a, *rb = b;

	if (ra->fr->bytes != rb->fr->bytes)
		return ra->fr->bytes < rb->fr->bytes ? 1 : -1;
	if (ra->fr->packets != rb->fr->packets)
		return ra->fr->packets < rb->fr->packets ? 1 : -1;
	return 0;
}

static void flow_flags_text(const struct zte_npu_flow_record *fr, char *out,
			    size_t sz)
{
	size_t o = 0;

	out[0] = '\0';
#define ADD(tag) do { \
		int w = snprintf(out + o, sz > o ? sz - o : 0, "%s%s", \
				 o ? "," : "", tag); \
		if (w > 0 && (size_t)w < sz - o) \
			o += (size_t)w; \
	} while (0)

	if (fr->flags & ZTE_NPU_FLOW_F_IN_DDR)
		ADD("ddr");
	else
		ADD("zcam");
	if (fr->flags & ZTE_NPU_FLOW_F_HAS_STAT)
		ADD((fr->flags & ZTE_NPU_FLOW_F_STAT_SHARED) ? "stat-shared" : "stat");
	if (fr->flags & ZTE_NPU_FLOW_F_POLICE_SET)
		ADD("police");
	if (fr->flags & ZTE_NPU_FLOW_F_UPSTREAM)
		ADD("upstream");
	if (fr->flags & ZTE_NPU_FLOW_F_LAN_ROUTED)
		ADD("lan-routed");
#undef ADD
}

int ops_cmd_flow(int argc, char **argv)
{
	bool json = false, want_unmatched = false;
	unsigned int top = OPS_FLOW_TOP_DEFAULT;
	const char *filter = NULL;
	struct ct_ent *cts;
	struct zte_npu_flow_record *frec;
	struct zte_npu_flows_req freq;
	struct zte_npu_qos_status *qs;
	struct flow_row *rows = NULL;
	size_t nct = 0, ct_total = 0;
	uint32_t ct_hw = 0, ct_sw = 0, ct_plain = 0, ct_matched = 0;
	uint32_t f_stat = 0, f_shared = 0, f_police = 0, f_ddr = 0, f_up = 0, f_lan = 0;
	uint32_t q_hist[8] = { 0 };
	int rc = 0, fd = -1;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json"))
			json = true;
		else if (!strcmp(argv[i], "--not-offloaded"))
			want_unmatched = true;
		else if (!strcmp(argv[i], "--top") && i + 1 < argc)
			top = (unsigned int)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--filter") && i + 1 < argc)
			filter = argv[++i];
		else
			return 2;
	}
	if (top == 0U || top > 4096U)
		top = OPS_FLOW_TOP_DEFAULT;

	cts = calloc(OPS_CT_MAX, sizeof(*cts));
	frec = calloc(ZTE_NPU_CTL_MAX_FLOWS_BATCH, sizeof(*frec));
	qs = calloc(1, sizeof(*qs));
	if (!cts || !frec || !qs) {
		free(cts); free(frec); free(qs);
		return 1;
	}

	/* 1. conntrack snapshot */
	{
		FILE *f = fopen("/proc/net/nf_conntrack", "r");
		char line[1024];

		if (f) {
			while (fgets(line, sizeof(line), f))
				ct_handle_line(line, cts, OPS_CT_MAX, &nct,
					       &ct_total);
			fclose(f);
		}
	}

	/* 2. hardware flow table */
	memset(&freq, 0, sizeof(freq));
	freq.version = ZTE_NPU_CTL_VERSION;
	freq.max_records = ZTE_NPU_CTL_MAX_FLOWS_BATCH;
	freq.records_ptr = (uint64_t)(uintptr_t)frec;
	fd = zc_npu_ctl_open(false);
	if (fd >= 0) {
		(void)zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_DUMP_FLOWS, &freq);
		zc_npu_ctl_close(fd);
	}
	qs->version = ZTE_NPU_CTL_VERSION;
	(void)zc_npu_ctl_call(ZTE_NPU_CTL_IOC_GET_QOS_STATUS, qs, false);

	if (freq.count > ZTE_NPU_CTL_MAX_FLOWS_BATCH)
		freq.count = ZTE_NPU_CTL_MAX_FLOWS_BATCH;
	rows = calloc(freq.count ? freq.count : 1U, sizeof(*rows));
	if (!rows) {
		free(cts); free(frec); free(qs);
		return 1;
	}

	for (uint32_t i = 0; i < freq.count; i++) {
		const struct zte_npu_flow_record *fr = &frec[i];
		int ci = -1;

		rows[i].fr = fr;
		for (size_t j = 0; j < nct; j++) {
			if (!memcmp(fr->key + 3, cts[j].k_orig + 3, 13) ||
			    !memcmp(fr->key + 3, cts[j].k_repl + 3, 13)) {
				ci = (int)j;
				cts[j].matched = true;
				break;
			}
		}
		rows[i].ct_idx = ci;

		if (fr->flags & ZTE_NPU_FLOW_F_HAS_STAT)
			f_stat++;
		if (fr->flags & ZTE_NPU_FLOW_F_STAT_SHARED)
			f_shared++;
		if (fr->flags & ZTE_NPU_FLOW_F_POLICE_SET)
			f_police++;
		if (fr->flags & ZTE_NPU_FLOW_F_IN_DDR)
			f_ddr++;
		if (fr->flags & ZTE_NPU_FLOW_F_UPSTREAM)
			f_up++;
		if (fr->flags & ZTE_NPU_FLOW_F_LAN_ROUTED)
			f_lan++;
		q_hist[fr->queue & 7U]++;
	}

	for (size_t j = 0; j < nct; j++) {
		if (cts[j].hw_flag)
			ct_hw++;
		else if (cts[j].sw_flag)
			ct_sw++;
		else
			ct_plain++;
		if (cts[j].matched)
			ct_matched++;
	}

	qsort(rows, freq.count, sizeof(*rows), cmp_row_desc);

	if (json) {
		struct zc_buf jb;

		zc_buf_init(&jb, 4096);
		zc_buf_puts(&jb, "{\"ok\":true,\"summary\":{");
		zc_buf_printf(&jb,
			      "\"conntrack_total\":%zu,\"conntrack_udp_tcp\":%zu,"
			      "\"ct_hw_flag\":%u,\"ct_sw_flag\":%u,\"ct_plain\":%u,"
			      "\"ct_matched\":%u,\"ct_software_only\":%u,",
			      ct_total, nct, ct_hw, ct_sw, ct_plain,
			      ct_matched, (unsigned int)(nct > ct_matched ?
					nct - ct_matched : 0));
		zc_buf_printf(&jb,
			      "\"flows\":%u,\"total_zcam\":%u,\"total_ddr\":%u,"
			      "\"f_stat\":%u,\"f_stat_shared\":%u,"
			      "\"f_police\":%u,\"f_ddr\":%u,\"f_upstream\":%u,"
			      "\"f_lan_routed\":%u,",
			      freq.count, freq.total_zcam, freq.total_ddr,
			      f_stat, f_shared, f_police, f_ddr, f_up, f_lan);
		zc_buf_puts(&jb, "\"queues\":[");
		for (int q = 0; q < 8; q++)
			zc_buf_printf(&jb, "%s%u", q ? "," : "", q_hist[q]);
		zc_buf_printf(&jb, "],\"qos_flags\":%u,\"qos_sqm\":%s,"
			      "\"qos_police\":%s,\"qos_mac_limit\":%s},"
			      "\"top\":[",
			      qs->flags,
			      (qs->flags & ZTE_NPU_QOS_F_SQM_ENABLED) ? "true" : "false",
			      (qs->flags & ZTE_NPU_QOS_F_POLICE_ENABLED) ? "true" : "false",
			      (qs->flags & ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED) ? "true" : "false");

		unsigned int emitted = 0;

		for (uint32_t i = 0; i < freq.count && emitted < top; i++) {
			const struct zte_npu_flow_record *fr = rows[i].fr;
			const struct ct_ent *ct = rows[i].ct_idx >= 0 ?
						  &cts[rows[i].ct_idx] : NULL;
			char fl[64], tup[192];

			flow_flags_text(fr, fl, sizeof(fl));
			if (ct)
				snprintf(tup, sizeof(tup), "%s %s:%u > %s:%u",
					 proto_name(ct->proto), ct->sip, ct->sport,
					 ct->dip, ct->dport);
			else
				snprintf(tup, sizeof(tup), "unmatched key3..15");

			if (filter && !strstr(tup, filter))
				continue;
			if (emitted)
				zc_buf_puts(&jb, ",");
			zc_buf_puts(&jb, "{\"tuple\":");
			zc_buf_json_str(&jb, tup);
			zc_buf_printf(&jb,
				      ",\"matched\":%s,\"family\":\"%s\","
				      "\"proto\":\"%s\",\"src\":\"%s\","
				      "\"sport\":%u,\"dst\":\"%s\",\"dport\":%u,"
				      "\"queue\":%u,\"meter\":%u,\"flags\":\"%s\","
				      "\"packets\":%llu,\"bytes\":%llu}",
				      ct ? "true" : "false",
				      ct ? (ct->v6 ? "ipv6" : "ipv4") : "unknown",
				      ct ? proto_name(ct->proto) : "?",
				      ct ? ct->sip : "", ct ? ct->sport : 0U,
				      ct ? ct->dip : "", ct ? ct->dport : 0U,
				      fr->queue & 7U, fr->meter_bucket, fl,
				      (unsigned long long)fr->packets,
				      (unsigned long long)fr->bytes);
			emitted++;
		}
		zc_buf_puts(&jb, "],\"not_offloaded\":[");

		emitted = 0;
		for (size_t j = 0; j < nct && emitted < top; j++) {
			const struct ct_ent *ct = &cts[j];

			if (ct->matched)
				continue;
			if (emitted)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb,
				      "{\"family\":\"%s\",\"proto\":\"%s\","
				      "\"src\":\"%s\",\"sport\":%u,"
				      "\"dst\":\"%s\",\"dport\":%u,"
				      "\"ct_hw_flag\":%s,\"ct_sw_flag\":%s,"
				      "\"packets\":%llu,\"bytes\":%llu}",
				      ct->v6 ? "ipv6" : "ipv4",
				      proto_name(ct->proto),
				      ct->sip, ct->sport, ct->dip, ct->dport,
				      ct->hw_flag ? "true" : "false",
				      ct->sw_flag ? "true" : "false",
				      (unsigned long long)ct->packets,
				      (unsigned long long)ct->bytes);
			emitted++;
		}
		zc_buf_puts(&jb, "]}\n");
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
	} else {
		printf("conntrack_total=%zu udp_tcp=%zu matched=%u software_only=%zu\n",
		       ct_total, nct, ct_matched,
		       nct > ct_matched ? nct - ct_matched : (size_t)0);
		printf("ct_hw_flag=%u ct_sw_flag=%u ct_plain=%u\n",
		       ct_hw, ct_sw, ct_plain);
		printf("flows=%u total_zcam=%u total_ddr=%u stat=%u stat_shared=%u "
		       "police=%u in_ddr=%u upstream=%u lan_routed=%u\n",
		       freq.count, freq.total_zcam, freq.total_ddr,
		       f_stat, f_shared, f_police, f_ddr, f_up, f_lan);
		printf("qos_flags=0x%x\n", qs->flags);
		if (freq.count == 0U)
			printf("hint: hardware flow table is empty; check that "
			       "offload is enabled and traffic is routed through the NPU\n");

		if (want_unmatched) {
			printf("\n-- software-only connections (top %u) --\n", top);
			unsigned int em = 0;

			for (size_t j = 0; j < nct && em < top; j++) {
				const struct ct_ent *ct = &cts[j];

				if (ct->matched)
					continue;
				printf("%s %s %s:%u -> %s:%u pkt=%llu bytes=%llu "
				       "hw_flag=%u sw_flag=%u\n",
				       ct->v6 ? "ipv6" : "ipv4",
				       proto_name(ct->proto), ct->sip, ct->sport,
				       ct->dip, ct->dport,
				       (unsigned long long)ct->packets,
				       (unsigned long long)ct->bytes,
				       ct->hw_flag ? 1U : 0U,
				       ct->sw_flag ? 1U : 0U);
				em++;
			}
		} else {
			printf("\n-- hardware flows (top %u) --\n", top);
			unsigned int em = 0;

			for (uint32_t i = 0; i < freq.count && em < top; i++) {
				const struct zte_npu_flow_record *fr = rows[i].fr;
				const struct ct_ent *ct = rows[i].ct_idx >= 0 ?
							  &cts[rows[i].ct_idx] : NULL;
				char fl[64], tup[192];

				flow_flags_text(fr, fl, sizeof(fl));
				if (ct)
					snprintf(tup, sizeof(tup), "%s %s:%u > %s:%u",
						 proto_name(ct->proto), ct->sip,
						 ct->sport, ct->dip, ct->dport);
				else
					snprintf(tup, sizeof(tup),
						 "unmatched key=%02x%02x%02x/%02x",
						 fr->key[3], fr->key[5], fr->key[15],
						 fr->key[7]);
				if (filter && !strstr(tup, filter))
					continue;
				printf("%-48s q%u m=%u %-24s pkt=%llu bytes=%llu\n",
				       tup, fr->queue & 7U, fr->meter_bucket, fl,
				       (unsigned long long)fr->packets,
				       (unsigned long long)fr->bytes);
				em++;
			}
		}
	}

	free(rows);
	free(cts);
	free(frec);
	free(qs);
	(void)rc;
	return 0;
}
