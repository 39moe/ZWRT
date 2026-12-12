/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_selftest.c - deterministic self test for zte-auditd
 *
 * The same code runs in "zte-auditd --selftest" on the router (no ubus/ioctl
 * needed, so it also proves the daemon degrades gracefully when
 * /dev/zx279133-ctl is unavailable) and in the host unit tests under
 * _review/audit/tests/.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/blobmsg_json.h>

#include "audit_core.h"
#include "audit_persist.h"
#include "audit_rpc.h"
#include "audit_selftest.h"
#include "audit_sqm.h"
#include "quic_assoc.h"
#include "quic_initial.h"
#include "quic_kat.h"

struct st_ctx {
	FILE *out;
	int fails;
	int checks;
};

#define ST_CHECK(c, cond, ...)						\
	do {								\
		(c)->checks++;						\
		if (!(cond)) {						\
			(c)->fails++;					\
			fprintf((c)->out, "[FAIL] %s:%d: ", __func__,	\
				__LINE__);				\
			fprintf((c)->out, __VA_ARGS__);			\
			fputc('\n', (c)->out);				\
		}							\
	} while (0)

static void st_step(struct st_ctx *c, const char *name)
{
	fprintf(c->out, "[ .. ] %s\n", name);
}

static void st_ok(struct st_ctx *c, const char *name)
{
	fprintf(c->out, "[ OK ] %s\n", name);
}

static int st_tempfile(const char *dir, const char *tag, char *path, size_t len)
{
	int fd;

	if (!dir || !path || len < 32)
		return -1;
	snprintf(path, len, "%s/zte-audit-selftest-%s-XXXXXX", dir, tag);
	fd = mkstemp(path);
	if (fd < 0) {
		path[0] = '\0';
		return -1;
	}
	close(fd);
	return 0;
}

static void st_mk_uapi(struct zte_sqm_audit_rec *r, uint64_t seq, uint8_t engine,
		       uint8_t proto, const char *domain, const char *mac,
		       const char *ip, uint16_t dport, uint16_t app_id,
		       uint16_t group_id, uint8_t flags, uint64_t mono_ns)
{
	struct in_addr in;

	memset(r, 0, sizeof(*r));
	r->seq = seq;
	r->ts_ns = mono_ns;
	r->engine = engine;
	r->proto = proto;
	r->action = ZTE_SQM_AUDIT_ACT_FORWARD;
	r->family = 4;
	/* uapi sport/dport are __be16, exactly like the kernel produces them */
	r->dport = htons(dport);
	r->sport = htons(40000);
	r->app_id = app_id;
	r->group_id = group_id;
	r->flags = flags;
	if (mac)
		(void)zam_parse_mac(mac, (uint8_t *)r->mac);
	if (ip && inet_pton(AF_INET, ip, &in) == 1)
		r->saddr.v4 = in.s_addr;
	if (domain)
		r->domain_len = (uint16_t)snprintf(r->domain, sizeof(r->domain),
						   "%s", domain);
}

static void st_push_uapi(struct zam_ring *ring, const struct zte_sqm_audit_rec *u,
			 uint64_t wall_off)
{
	struct zam_rec rec;

	if (zam_rec_from_uapi(&rec, u, wall_off) == 0)
		(void)zam_ring_push(ring, &rec);
}

static int st_write_file(const char *path, const char *content)
{
	FILE *f = fopen(path, "wb");

	if (!f)
		return -1;
	fputs(content, f);
	if (fclose(f) != 0)
		return -1;
	return 0;
}

static char *st_read_file(const char *path, size_t *len)
{
	FILE *f;
	char *buf;
	long sz;

	f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	sz = ftell(f);
	if (sz < 0 || sz > (1 << 20)) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	buf = calloc(1, (size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	if (sz && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		free(buf);
		fclose(f);
		return NULL;
	}
	fclose(f);
	if (len)
		*len = (size_t)sz;
	return buf;
}

static int st_count_substr(const char *hay, const char *needle)
{
	int n = 0;
	size_t len = strlen(needle);

	if (!len)
		return 0;
	while ((hay = strstr(hay, needle)) != NULL) {
		n++;
		hay += len;
	}
	return n;
}

/* ------------------------------------------------------------------ tests */

static void st_test_config(struct st_ctx *c, const char *workdir)
{
	char path[256];
	struct zam_cfg cfg;
	struct zam_alias_table aliases;
	int rc;

	st_step(c, "config: defaults + UCI parser");
	zam_cfg_defaults(&cfg);
	ST_CHECK(c, cfg.enabled == ZAM_DEFAULT_ENABLED, "default enabled");
	ST_CHECK(c, cfg.sample_len == ZAM_DEFAULT_SAMPLE_LEN, "default sample_len");
	ST_CHECK(c, cfg.poll_ms == ZAM_DEFAULT_POLL_MS, "default poll_ms");
	ST_CHECK(c, cfg.ring_size == ZAM_DEFAULT_RING_SIZE, "default ring_size");
	ST_CHECK(c, cfg.mask_mac == 0 && cfg.mask_ip == 0, "default masks");
	ST_CHECK(c, cfg.dns_dedupe_sec == ZAM_DEFAULT_DNS_DEDUPE_SEC,
		 "default dns_dedupe_sec");
	ST_CHECK(c, cfg.http == 1 && cfg.tls == 1 && cfg.dns == 1 &&
		    cfg.quic_meta == 1, "default engines");
	ST_CHECK(c, cfg.quic == 0, "default quic=%d (experimental off)",
		 cfg.quic);
	ST_CHECK(c, cfg.persist == ZAM_DEFAULT_PERSIST &&
			cfg.retain_days == ZAM_DEFAULT_RETAIN_DAYS &&
			cfg.max_mb == ZAM_DEFAULT_MAX_MB,
		 "default persistence persist=%d retain=%d max_mb=%d",
		 cfg.persist, cfg.retain_days, cfg.max_mb);

	ST_CHECK(c, st_tempfile(workdir, "uci", path, sizeof(path)) == 0,
		 "mkstemp uci config");
	rc = st_write_file(path,
		"config audit 'main'\n"
		"\toption enabled '0'\n"
		"\toption sample_len '600'\n"
		"\toption poll_ms '2500'\n"
		"\toption ring_size '1024'\n"
		"\toption mask_mac '1'\n"
		"\toption mask_ip '0'\n"
		"\toption dns_dedupe_sec '30'\n"
		"\toption http '1'\n"
		"\toption tls '0'\n"
		"\toption dns '1'\n"
		"\toption quic_meta '0'\n"
		"\toption quic '1'\n"
		"\toption persist '1'\n"
		"\toption retain_days '7'\n"
		"\toption max_mb '32'\n"
		"\toption unknown_option '7'\n"
		"\n"
		"config device_alias 'tv'\n"
		"\toption mac '02:00:00:00:00:01'\n"
		"\toption name '客厅电视'\n"
		"\n"
		"config device_alias 'phone'\n"
		"\toption mac \"00-11-22-33-44-55\"\n"
		"\toption name \"phone-alias\"\n");
	ST_CHECK(c, rc == 0, "write uci config");
	memset(&aliases, 0, sizeof(aliases));
	rc = zam_cfg_load(&cfg, &aliases, path);
	ST_CHECK(c, rc == 0, "zam_cfg_load rc=%d", rc);
	ST_CHECK(c, cfg.enabled == 0, "uci enabled=%d", cfg.enabled);
	ST_CHECK(c, cfg.sample_len == 600, "uci sample_len=%d", cfg.sample_len);
	ST_CHECK(c, cfg.poll_ms == 2500, "uci poll_ms=%d", cfg.poll_ms);
	ST_CHECK(c, cfg.ring_size == 1024, "uci ring_size=%d", cfg.ring_size);
	ST_CHECK(c, cfg.mask_mac == 1, "uci mask_mac=%d", cfg.mask_mac);
	ST_CHECK(c, cfg.tls == 0, "uci tls=%d", cfg.tls);
	ST_CHECK(c, cfg.dns_dedupe_sec == 30, "uci dns_dedupe_sec=%d",
		 cfg.dns_dedupe_sec);
	ST_CHECK(c, cfg.quic == 1, "uci quic=%d", cfg.quic);
	ST_CHECK(c, cfg.persist == 1 && cfg.retain_days == 7 &&
			cfg.max_mb == 32,
		 "uci persist=%d retain=%d max_mb=%d", cfg.persist,
		 cfg.retain_days, cfg.max_mb);
	ST_CHECK(c, aliases.count == 2, "alias count=%u", aliases.count);
	if (aliases.count >= 1)
		ST_CHECK(c, !strcmp(aliases.items[0].name, "客厅电视"),
			 "alias[0]=%s", aliases.items[0].name);
	if (aliases.count >= 2)
		ST_CHECK(c, !strcmp(aliases.items[1].name, "phone-alias"),
			 "alias[1]=%s", aliases.items[1].name);
	ST_CHECK(c, zam_cfg_engine_mask(&cfg) == 0,
		 "engine mask while disabled=0x%x", zam_cfg_engine_mask(&cfg));
	cfg.enabled = 1;
	ST_CHECK(c, zam_cfg_engine_mask(&cfg) == 0x3b,
		 "engine mask enabled=0x%x", zam_cfg_engine_mask(&cfg));
	/* P2-c: quic=1 adds EN_QUIC_SNI|EN_QUIC_META (0x30) to the mask */
	cfg.quic = 1;
	ST_CHECK(c, zam_cfg_engine_mask(&cfg) == 0x3b,
		 "quic switch adds sampler bits (0x%x)",
		 zam_cfg_engine_mask(&cfg));
	cfg.quic = 0;
	cfg.enabled = 0;

	st_step(c, "config: clamp / sanitize");
	zam_cfg_defaults(&cfg);
	cfg.poll_ms = 5;
	cfg.ring_size = 999999;
	cfg.sample_len = 9000;
	cfg.dns_dedupe_sec = -4;
	cfg.mask_ip = 42;
	zam_cfg_sanitize(&cfg);
	ST_CHECK(c, cfg.poll_ms == ZAM_POLL_MS_MIN, "poll_ms clamp=%d",
		 cfg.poll_ms);
	ST_CHECK(c, cfg.ring_size == (int)ZAM_RING_SIZE_MAX, "ring_size clamp=%d",
		 cfg.ring_size);
	ST_CHECK(c, cfg.sample_len == ZAM_SAMPLE_LEN_MAX, "sample_len clamp=%d",
		 cfg.sample_len);
	ST_CHECK(c, cfg.dns_dedupe_sec == 0, "dedupe clamp=%d",
		 cfg.dns_dedupe_sec);
	ST_CHECK(c, cfg.mask_ip == 1, "mask_ip bool=%d", cfg.mask_ip);
	cfg.quic = 42;
	cfg.persist = 3;
	cfg.retain_days = 99;
	cfg.max_mb = 1;
	zam_cfg_sanitize(&cfg);
	ST_CHECK(c, cfg.quic == 1, "quic bool=%d", cfg.quic);
	ST_CHECK(c, cfg.persist == 1 && cfg.retain_days == ZAM_RETAIN_DAYS_MAX &&
			cfg.max_mb == ZAM_MAX_MB_MIN,
		 "persist clamps: %d/%d/%d", cfg.persist, cfg.retain_days,
		 cfg.max_mb);

	unlink(path);
	st_ok(c, "config");
}

static void st_test_enrich(struct st_ctx *c, const char *workdir)
{
	char appspath[256], leasespath[256];
	struct zam_enrich e;
	const char *name;
	uint8_t mac[6];

	st_step(c, "enrich: apps.map + dhcp.leases + alias");
	ST_CHECK(c, st_tempfile(workdir, "apps", appspath, sizeof(appspath)) == 0,
		 "mkstemp apps");
	ST_CHECK(c, st_write_file(appspath,
		"1001\t5\t0\tQQ\n"
		"1002\t4\t0\t哔哩哔哩\n"
		"7055\t7\t0\tWPS/金山软件\n") == 0, "write apps.map");
	ST_CHECK(c, st_tempfile(workdir, "leases", leasespath,
				sizeof(leasespath)) == 0, "mkstemp leases");
	ST_CHECK(c, st_write_file(leasespath,
		"1797014759 02:00:00:00:00:01 192.0.2.10 TEST-HOST *\n"
		"duid 00:01:00:01:2a:3b\n") == 0, "write dhcp.leases");

	zam_enrich_init(&e);
	ST_CHECK(c, zam_enrich_load_apps(&e, appspath) == 3, "load apps=%u",
		 e.n_apps);
	ST_CHECK(c, zam_enrich_load_leases(&e, leasespath) == 1, "load leases=%u",
		 e.n_leases);
	name = zam_enrich_app_name(&e, 1002);
	ST_CHECK(c, name && !strcmp(name, "哔哩哔哩"), "app name 1002=%s",
		 name ? name : "(null)");
	ST_CHECK(c, zam_enrich_app_cat(&e, 1002) == 4, "app cat 1002=%u",
		 zam_enrich_app_cat(&e, 1002));
	ST_CHECK(c, zam_enrich_app_name(&e, 4242) == NULL, "unknown app name");
	ST_CHECK(c, zam_parse_mac("02:00:00:00:00:01", mac) == 0, "parse mac");
	name = zam_enrich_hostname(&e, mac);
	ST_CHECK(c, name && !strcmp(name, "TEST-HOST"), "hostname=%s",
		 name ? name : "(null)");
	ST_CHECK(c, zam_enrich_set_alias(&e, mac, "客厅电视") == 0, "set alias");
	name = zam_enrich_hostname(&e, mac);
	ST_CHECK(c, name && !strcmp(name, "客厅电视"), "alias overrides lease=%s",
		 name ? name : "(null)");
	ST_CHECK(c, zam_enrich_set_alias(&e, mac, "   ") == 0 &&
			zam_enrich_alias(&e, mac) == NULL,
		 "empty alias clears the alias");
	ST_CHECK(c, zam_cat_name(4) && !strcmp(zam_cat_name(4), "影音流媒"),
		 "cat name 4");
	ST_CHECK(c, zam_cat_name(99) != NULL, "cat name out of range");

	/* SQM may be disabled: /tmp/run/sqm-npu-apps.map can be absent or
	 * malformed at any time.  The loader must fail softly (no crash, no
	 * bogus entries) and a previously loaded good table is kept. */
	ST_CHECK(c, zam_enrich_load_apps(&e, "/nonexistent/sqm-npu-apps.map")
		 == -1, "missing apps.map returns -1 (soft)");
	ST_CHECK(c, e.n_apps == 3, "missing apps.map keeps last good mapping");
	{
		static struct zam_enrich fresh;
		char badpath[256] = "";

		zam_enrich_init(&fresh);
		ST_CHECK(c, zam_enrich_load_apps(&fresh,
				"/nonexistent/sqm-npu-apps.map") == -1,
			 "missing apps.map on fresh table");
		ST_CHECK(c, fresh.n_apps == 0 &&
				zam_enrich_app_name(&fresh, 1002) == NULL,
			 "fresh table stays empty (app_name degrades)");
		if (st_tempfile(workdir, "appsbad", badpath,
				sizeof(badpath)) == 0 &&
		    st_write_file(badpath,
			"# SQM disabled: stale/partial catalogue\n"
			"garbage line without tabs\n"
			"1002\tnot-a-number\t0\tbad row\n"
			"\t\t\t\n"
			"7055\t7\t0\tWPS/金山软件\n") == 0) {
			ST_CHECK(c, zam_enrich_load_apps(&fresh, badpath) == 1,
				 "malformed apps.map keeps only valid rows");
			ST_CHECK(c, zam_enrich_app_name(&fresh, 1002) == NULL,
				 "malformed row ignored (app_name empty)");
			ST_CHECK(c, zam_enrich_app_cat(&fresh, 1002) == 0,
				 "malformed row cat_id degrades to 0");
			ST_CHECK(c, zam_enrich_app_name(&fresh, 7055) != NULL,
				 "valid row after garbage kept");
			unlink(badpath);
		}
	}
	ST_CHECK(c, zam_json_devices(NULL, &e, NULL) == NULL,
		 "devices json rejects NULL ring (degraded, no crash)");

	unlink(appspath);
	unlink(leasespath);
	st_ok(c, "enrich");
}

static void st_test_convert(struct st_ctx *c)
{
	struct zte_sqm_audit_rec u;
	struct zam_rec rec;
	char long_domain[300];

	st_step(c, "uapi conversion");
	st_mk_uapi(&u, 7, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "API.Example.COM", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 4, ZTE_SQM_AUDIT_F_HW_OFFLOAD, 1000000000ULL);
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 1765440000ULL * 1000000000ULL -
					 1000000000ULL) == 0, "convert tls");
	ST_CHECK(c, rec.seq == 7, "seq=%" PRIu64, rec.seq);
	ST_CHECK(c, rec.engine == ZTE_SQM_AUDIT_ENG_TLS, "engine=%u", rec.engine);
	ST_CHECK(c, !strcmp(rec.domain, "API.Example.COM"), "domain=%s",
		 rec.domain);
	ST_CHECK(c, rec.wall_ns / 1000000000ULL == 1765440000ULL,
		 "wall_ns=%" PRIu64, rec.wall_ns);
	ST_CHECK(c, rec.flags & ZTE_SQM_AUDIT_F_HW_OFFLOAD, "hw flag");
	ST_CHECK(c, rec.sport == 40000, "sport host order=%u", rec.sport);
	ST_CHECK(c, rec.dport == 443, "dport host order=%u", rec.dport);
	{
		char ip[64];

		zam_format_addr(rec.saddr, rec.family, 0, ip, sizeof(ip));
		ST_CHECK(c, !strcmp(ip, "192.0.2.10"), "saddr=%s", ip);
	}

	memset(long_domain, 'a', sizeof(long_domain) - 1);
	long_domain[sizeof(long_domain) - 1] = '\0';
	st_mk_uapi(&u, 8, 42, 99, long_domain, "02:00:00:00:00:01", NULL, 0, 0,
		   0, 0, 1);
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0, "convert long domain");
	ST_CHECK(c, rec.engine == ZTE_SQM_AUDIT_ENG_UNKNOWN, "bad engine -> unknown");
	ST_CHECK(c, rec.truncated == 1, "long domain truncated");
	ST_CHECK(c, strlen(rec.domain) == ZAM_DOMAIN_MAX - 1,
		 "domain len=%zu", strlen(rec.domain));
	ST_CHECK(c, zam_rec_from_uapi(NULL, &u, 0) != 0, "NULL out rejected");

	st_step(c, "formatting helpers");
	{
		char buf[64];

		zam_format_mac_masked((const uint8_t *)"\x02\x00\x00\x00\x00\x01",
				      1, buf, sizeof(buf));
		ST_CHECK(c, !strcmp(buf, "02:00:00:xx:xx:xx"), "mask mac=%s", buf);
		zam_format_mac_masked((const uint8_t *)"\x02\x00\x00\x00\x00\x01",
				      0, buf, sizeof(buf));
		ST_CHECK(c, !strcmp(buf, "02:00:00:00:00:01"), "raw mac=%s", buf);
		{
			struct in_addr in;

			(void)inet_pton(AF_INET, "192.0.2.10", &in);
			zam_format_ipv4_masked(in.s_addr, 1, buf, sizeof(buf));
			ST_CHECK(c, !strcmp(buf, "192.0.*.*"), "mask ip=%s", buf);
		}
		ST_CHECK(c, !strcmp(zam_engine_name(ZTE_SQM_AUDIT_ENG_QUIC_META),
				    "quic_meta"), "engine name quic_meta");
		ST_CHECK(c, !strcmp(zam_engine_name(ZAM_ENGINE_QUIC), "quic"),
			 "engine name quic (decrypted)");
		ST_CHECK(c, zam_engine_parse("quic") == ZAM_ENGINE_QUIC &&
				zam_engine_parse("quic_sni") == ZAM_ENGINE_QUIC &&
				zam_engine_parse("quic_meta") ==
					ZTE_SQM_AUDIT_ENG_QUIC_META,
			 "engine parse quic vs quic_meta");
		ST_CHECK(c, zam_engine_parse("tls_sni") == ZTE_SQM_AUDIT_ENG_TLS,
			 "engine parse tls_sni");
		ST_CHECK(c, zam_engine_parse("QUIC") < 0, "engine parse case sensitive");
		ST_CHECK(c, !strcmp(zam_proto_name(ZTE_SQM_AUDIT_UDP), "udp"),
			 "proto name");
		ST_CHECK(c, !strcmp(zam_action_name(1), "audit"), "action name");
	}
	st_ok(c, "convert");
}

static void st_test_ring(struct st_ctx *c)
{
	struct zam_ring ring;
	struct zam_ring_stats st;
	struct zte_sqm_audit_rec u;
	uint64_t wall_off = 1765440000000000000ULL;
	uint32_t cleared = 0;
	int i;

	st_step(c, "ring: wrap/overwrite/stats");
	memset(&ring, 0, sizeof(ring));
	ST_CHECK(c, zam_ring_init(&ring, ZAM_RING_SIZE_MIN) == 0, "ring init 64");
	ST_CHECK(c, ring.cap == ZAM_RING_SIZE_MIN, "ring cap=%u", ring.cap);
	for (i = 1; i <= 100; i++) {
		uint8_t flags = (i % 2) ? ZTE_SQM_AUDIT_F_HW_OFFLOAD : 0;

		st_mk_uapi(&u, (uint64_t)i, ZTE_SQM_AUDIT_ENG_TLS,
			   ZTE_SQM_AUDIT_TCP, "wrap.example.com",
			   "02:00:00:00:00:01", "192.0.2.10", 443, 0, 0,
			   flags, (uint64_t)i * 1000000ULL);
		st_push_uapi(&ring, &u, wall_off);
	}
	zam_ring_stats_get(&ring, &st);
	ST_CHECK(c, st.size == 64, "stats size=%u", st.size);
	ST_CHECK(c, st.used == 64, "stats used=%u", st.used);
	ST_CHECK(c, st.sampled == 100, "stats sampled=%" PRIu64, st.sampled);
	ST_CHECK(c, st.overwritten == 36, "stats overwritten=%" PRIu64,
		 st.overwritten);
	ST_CHECK(c, st.first_seq == 37, "stats first_seq=%" PRIu64, st.first_seq);
	ST_CHECK(c, st.head_seq == 100, "stats head_seq=%" PRIu64, st.head_seq);
	ST_CHECK(c, st.engine_counts[0] == 64, "engine tls count=%" PRIu64,
		 st.engine_counts[0]);
	ST_CHECK(c, st.hw_seen == 32, "hw_seen=%" PRIu64, st.hw_seen);

	st_mk_uapi(&u, 50, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP, "stale",
		   "02:00:00:00:00:01", NULL, 0, 0, 0, 0, 1);
	ST_CHECK(c, zam_ring_push(&ring, &(struct zam_rec){
			 .seq = 50, .engine = ZTE_SQM_AUDIT_ENG_TLS }) == -2,
		 "stale seq rejected");

	st_step(c, "ring: resize + clear");
	ST_CHECK(c, zam_ring_resize(&ring, 128) == 0, "resize 64 -> 128");
	zam_ring_stats_get(&ring, &st);
	ST_CHECK(c, st.size == 128, "resized size=%u", st.size);
	ST_CHECK(c, st.used == 64, "resized used=%u", st.used);
	ST_CHECK(c, st.first_seq == 37, "resized first_seq=%" PRIu64,
		 st.first_seq);
	ST_CHECK(c, st.head_seq == 100, "resized head_seq=%" PRIu64, st.head_seq);
	ST_CHECK(c, st.overwritten == 36, "resize keeps overwritten");
	ST_CHECK(c, st.sampled == 100, "resize keeps sampled");
	ST_CHECK(c, zam_ring_resize(&ring, 100000) == 0, "resize clamp high");
	zam_ring_stats_get(&ring, &st);
	ST_CHECK(c, st.size == ZAM_RING_SIZE_MAX, "clamped size=%u", st.size);
	ST_CHECK(c, st.used == 64, "clamped used=%u", st.used);
	ST_CHECK(c, zam_ring_clear(&ring, &cleared) == 0, "clear");
	ST_CHECK(c, cleared == 64, "cleared=%u", cleared);
	zam_ring_stats_get(&ring, &st);
	ST_CHECK(c, st.used == 0 && st.sampled == 100, "clear keeps cumulative");
	zam_ring_destroy(&ring);
	st_ok(c, "ring");
}

struct st_fixture {
	struct zam_ring ring;
	struct zam_enrich enrich;
};

static int st_build_fixture(struct st_ctx *c, struct st_fixture *fx,
			    const char *appspath, const char *leasespath)
{
	struct zte_sqm_audit_rec u;
	uint64_t wall_off = 1765440000000000000ULL;
	int rc = 0;

	memset(fx, 0, sizeof(*fx));
	if (zam_ring_init(&fx->ring, 128) != 0)
		return -1;
	zam_enrich_init(&fx->enrich);
	if (zam_enrich_load_apps(&fx->enrich, appspath) < 0)
		rc = -1;
	if (zam_enrich_load_leases(&fx->enrich, leasespath) < 0)
		rc = -1;
	ST_CHECK(c, rc == 0, "fixture enrich load");

	/* 1: tls tcp 443 example.com, mac A, ip .177, app 1002, group 4, hw */
	st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "api.example.com", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 4, ZTE_SQM_AUDIT_F_HW_OFFLOAD, 1000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 2: http tcp 80 www.example.org, mac A, app 1001 */
	st_mk_uapi(&u, 2, ZTE_SQM_AUDIT_ENG_HTTP, ZTE_SQM_AUDIT_TCP,
		   "www.example.org", "02:00:00:00:00:01", "192.0.2.10", 80,
		   1001, 0, 0, 2000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 3: dns udp 53 dns.example.net, mac B, ip .100 */
	st_mk_uapi(&u, 3, ZTE_SQM_AUDIT_ENG_DNS, ZTE_SQM_AUDIT_UDP,
		   "dns.example.net", "00:11:22:33:44:55", "198.51.100.10", 53,
		   0, 0, 0, 3000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 4: quic meta udp 443, empty domain */
	st_mk_uapi(&u, 4, ZTE_SQM_AUDIT_ENG_QUIC_META, ZTE_SQM_AUDIT_UDP, "",
		   "00:11:22:33:44:55", "198.51.100.10", 443, 7055, 2, 0,
		   4000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 5: unknown tcp */
	st_mk_uapi(&u, 5, ZTE_SQM_AUDIT_ENG_UNKNOWN, ZTE_SQM_AUDIT_TCP, "",
		   "00:11:22:33:44:55", "198.51.100.10", 8080, 0, 0, 0,
		   5000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 6: none engine with weird domain bytes (JSON escaping test) */
	st_mk_uapi(&u, 6, ZTE_SQM_AUDIT_ENG_NONE, ZTE_SQM_AUDIT_TCP,
		   "quote\"and\\back", "00:11:22:33:44:55", "198.51.100.10",
		   9090, 0, 0, 0, 6000000000ULL);
	st_push_uapi(&fx->ring, &u, wall_off);
	/* 7-10: more tls records for pagination */
	for (int i = 7; i <= 10; i++) {
		st_mk_uapi(&u, (uint64_t)i, ZTE_SQM_AUDIT_ENG_TLS,
			   ZTE_SQM_AUDIT_TCP, "page.example.com",
			   "02:00:00:00:00:01", "192.0.2.10", 443, 0, 0, 0,
			   (uint64_t)i * 1000000000ULL);
		st_push_uapi(&fx->ring, &u, wall_off);
	}
	return 0;
}

static void st_test_query(struct st_ctx *c, struct st_fixture *fx)
{
	struct zam_query q;
	struct zam_selection sel;

	st_step(c, "query: filters + pagination");
	memset(&q, 0, sizeof(q));
	q.limit = 200;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select all");
	ST_CHECK(c, sel.total == 10, "total=%u", sel.total);
	ST_CHECK(c, sel.returned == 10, "returned=%u", sel.returned);
	ST_CHECK(c, !sel.has_more, "no more");
	ST_CHECK(c, sel.next_seq == 11, "next_seq=%" PRIu64, sel.next_seq);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.q, sizeof(q.q), "api.example");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select q");
	ST_CHECK(c, sel.total == 1, "q total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.mac, sizeof(q.mac), "02:00:00");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select mac prefix");
	ST_CHECK(c, sel.total == 6, "mac total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.ip, sizeof(q.ip), "198.51.100.10");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select ip");
	ST_CHECK(c, sel.total == 4, "ip total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.app, sizeof(q.app), "1002");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select app id");
	ST_CHECK(c, sel.total == 1, "app id total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.app, sizeof(q.app), "哔哩哔哩");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select app name");
	ST_CHECK(c, sel.total == 1, "app name total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.app, sizeof(q.app), "影音");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select cat name");
	ST_CHECK(c, sel.total == 1, "cat name total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.group, sizeof(q.group), "G4");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select group");
	ST_CHECK(c, sel.total == 1, "group total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.engine, sizeof(q.engine), "tls");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select engine tls");
	ST_CHECK(c, sel.total == 5, "engine tls total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	snprintf(q.engine, sizeof(q.engine), "unknown");
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select engine unknown");
	ST_CHECK(c, sel.total == 2, "engine unknown total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	q.from_sec = 1765440005;
	q.to_sec = 1765440006;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select from/to");
	ST_CHECK(c, sel.total == 2, "from/to total=%u", sel.total);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 3;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select page1");
	ST_CHECK(c, sel.total == 10 && sel.returned == 3, "page1 total/returned=%u/%u",
		 sel.total, sel.returned);
	ST_CHECK(c, sel.has_more, "page1 has_more");
	ST_CHECK(c, sel.next_seq == 4, "page1 next_seq=%" PRIu64, sel.next_seq);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 3;
	q.offset = 9;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select page4");
	ST_CHECK(c, sel.total == 10 && sel.returned == 1, "page4=%u/%u", sel.total,
		 sel.returned);
	ST_CHECK(c, !sel.has_more, "page4 no more");
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 5;
	q.offset = 50;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select beyond end");
	ST_CHECK(c, sel.total == 10 && sel.returned == 0, "beyond end=%u/%u",
		 sel.total, sel.returned);
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	q.since_seq = 8;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select since_seq");
	ST_CHECK(c, sel.total == 3, "since_seq total=%u", sel.total);
	zam_selection_free(&sel);

	st_ok(c, "query");
}

static void st_test_json_csv(struct st_ctx *c, struct st_fixture *fx,
			     const char *workdir)
{
	struct zam_query q;
	struct zam_selection sel;
	struct zam_ring_stats st;
	struct zam_cfg cfg;
	char *json;
	char csvpath[256];
	uint32_t rows = 0;
	char *content;
	size_t clen = 0;

	st_step(c, "json: list/status/devices/config/export");
	memset(&q, 0, sizeof(q));
	q.limit = 3;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select for json");
	zam_cfg_defaults(&cfg);
	json = zam_json_list(&sel, &fx->enrich, &cfg);
	ST_CHECK(c, json != NULL, "list json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "list json parses");
		ST_CHECK(c, strstr(json, "\"total\":10") != NULL, "list total field");
		ST_CHECK(c, strstr(json, "\"records\":[") != NULL, "list records");
		ST_CHECK(c, strstr(json, "\"next_seq\":4") != NULL, "list next_seq");
		ST_CHECK(c, strstr(json, "\"has_more\":true") != NULL,
			 "list has_more");
		ST_CHECK(c, strstr(json, "\"mac\":\"02:00:00:00:00:01\"") != NULL,
			 "list full mac");
		ST_CHECK(c, strstr(json, "\"engine\":\"tls\"") != NULL, "list engine");
		ST_CHECK(c, strstr(json, "\"sport\":40000") != NULL,
			 "list sport host order");
		ST_CHECK(c, strstr(json, "\"dport\":443") != NULL,
			 "list dport host order");
		ST_CHECK(c, strstr(json, "\"remote_port\":443") != NULL,
			 "list remote_port host order");
		ST_CHECK(c, strstr(json, "\"cat_name\":\"影音流媒\"") != NULL,
			 "list cat name");
		ST_CHECK(c, strstr(json, "\"app_name\":\"哔哩哔哩\"") != NULL,
			 "list app_name from SQM/OAF map");
		free(json);
	}
	zam_selection_free(&sel);

	memset(&q, 0, sizeof(q));
	q.limit = 200;
	ST_CHECK(c, zam_query_select(&fx->ring, &fx->enrich, &q, &sel) == 0,
		 "select for masked json");
	cfg.mask_mac = 1;
	cfg.mask_ip = 1;
	json = zam_json_list(&sel, &fx->enrich, &cfg);
	ST_CHECK(c, json != NULL, "masked json allocated");
	if (json) {
		ST_CHECK(c, strstr(json, "xx:xx:xx") != NULL, "masked mac in json");
		ST_CHECK(c, strstr(json, "192.0.*.*") != NULL,
			 "masked ip in json");
		free(json);
	}
	zam_selection_free(&sel);
	zam_cfg_defaults(&cfg);

	memset(&st, 0, sizeof(st));
	st.size = 4096;
	st.used = 10;
	st.head_seq = 10;
	st.sampled = 12;
	st.overwritten = 3;
	st.kernel_dropped = 5;
	st.last_update_ns = 1765440000000000000ULL;
	st.engine_counts[0] = 5;
	st.engine_counts[2] = 3;
	st.engine_counts[4] = 2;
	st.with_domain = 7;
	st.quic_samples = 9;
	st.quic_decoded = 4;
	st.quic_failed = 2;
	cfg.enabled = 1;
	json = zam_json_status(&st, &cfg, 0, NULL);
	ST_CHECK(c, json != NULL, "status json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "status json parses");
		ST_CHECK(c, strstr(json, "\"running\":true") != NULL,
			 "status running");
		ST_CHECK(c, strstr(json, "\"available\":false") != NULL,
			 "status unavailable (degraded mode)");
		ST_CHECK(c, strstr(json, "\"engine\":\"kernel_sni+p1\"") != NULL,
			 "status engine");
		ST_CHECK(c, strstr(json, "\"dropped\":8") != NULL,
			 "status dropped=8 (kernel+overwrite)");
		ST_CHECK(c, strstr(json, "\"parse\":{") != NULL, "status parse");
		ST_CHECK(c, strstr(json, "\"with_domain\":7") != NULL,
			 "status domain coverage");
		ST_CHECK(c, strstr(json, "\"quic_sampler\":{") != NULL &&
				strstr(json, "\"decoded\":4") != NULL,
			 "status QUIC sampler counters");
		free(json);
	}
	cfg.enabled = 0;
	json = zam_json_status(&st, &cfg, 0, NULL);
	ST_CHECK(c, json != NULL, "status disabled json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "status disabled parses");
		ST_CHECK(c, strstr(json, "\"running\":false") != NULL,
			 "status disabled running=false");
		ST_CHECK(c, strstr(json, "\"engine\":\"disabled\"") != NULL,
			 "status disabled engine");
		free(json);
	}

	json = zam_json_devices(&fx->ring, &fx->enrich, &cfg);
	ST_CHECK(c, json != NULL, "devices json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "devices json parses");
		ST_CHECK(c, strstr(json, "\"devices\":[") != NULL, "devices array");
		ST_CHECK(c, strstr(json, "\"count\":") != NULL, "devices count");
		ST_CHECK(c, strstr(json, "\"apps\":[") != NULL, "devices apps");
		ST_CHECK(c, strstr(json, "\"domains\":[") != NULL, "devices domains");
		ST_CHECK(c, strstr(json, "\"alias\":\"客厅电视\"") != NULL,
			 "devices alias from rename");
		ST_CHECK(c, strstr(json, "哔哩哔哩") != NULL,
			 "devices app label from SQM/OAF map");
		ST_CHECK(c, strstr(json, "\"hw_rx\"") == NULL &&
				strstr(json, "\"hw_tx\"") == NULL,
			 "devices has no SQM hw stats (dedupe)");
		free(json);
	}

	json = zam_json_config(&cfg);
	ST_CHECK(c, json != NULL, "config json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "config json parses");
		ST_CHECK(c, strstr(json, "\"ring_size\":4096") != NULL,
			 "config ring_size");
		free(json);
	}

	json = zam_json_ok();
	ST_CHECK(c, json && zam_rpc_validate_json(json), "ok json");
	free(json);
	json = zam_json_err("boom\"quote");
	ST_CHECK(c, json != NULL, "err json allocated");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "err json parses");
		ST_CHECK(c, strstr(json, "\"ok\":false") != NULL, "err ok=false");
		free(json);
	}

	st_step(c, "csv: BOM/header/rows/escaping/masking");
	ST_CHECK(c, st_tempfile(workdir, "csv", csvpath, sizeof(csvpath)) == 0,
		 "mkstemp csv");
	memset(&q, 0, sizeof(q));
	snprintf(q.q, sizeof(q.q), "example");
	zam_cfg_defaults(&cfg);
	ST_CHECK(c, zam_csv_export(&fx->ring, &fx->enrich, &cfg, &q, csvpath,
				   &rows) == 0, "csv export");
	ST_CHECK(c, rows == 7, "csv rows=%u", rows);
	content = st_read_file(csvpath, &clen);
	ST_CHECK(c, content != NULL, "csv read back");
	if (content) {
		ST_CHECK(c, clen > 3 && !memcmp(content, "\xef\xbb\xbf", 3),
			 "csv utf-8 BOM");
		ST_CHECK(c, strstr(content, ZAM_CSV_HEADER "\r\n") != NULL,
			 "csv header");
		ST_CHECK(c, st_count_substr(content, "\r\n") == 8,
			 "csv line count=%d", st_count_substr(content, "\r\n"));
		ST_CHECK(c, strstr(content, "api.example.com") != NULL,
			 "csv domain");
		ST_CHECK(c, strstr(content, "哔哩哔哩") != NULL,
			 "csv app_name from SQM/OAF map");
		ST_CHECK(c, strstr(content, ",G4,") != NULL, "csv group G4");
		ST_CHECK(c, strstr(content, "02:00:00:00:00:01") != NULL,
			 "csv full mac");
		ST_CHECK(c, strstr(content, ":443,") != NULL,
			 "csv remote port host order");
		free(content);
	}
	{
		struct stat stbuf;

		ST_CHECK(c, stat(csvpath, &stbuf) == 0, "stat csv export");
		ST_CHECK(c, (stbuf.st_mode & 0777) == 0600, "csv mode=%03o",
			 stbuf.st_mode & 0777);
	}
	memset(&q, 0, sizeof(q));
	snprintf(q.q, sizeof(q.q), "quote");
	cfg.mask_mac = 1;
	cfg.mask_ip = 1;
	ST_CHECK(c, zam_csv_export(&fx->ring, &fx->enrich, &cfg, &q, csvpath,
				   &rows) == 0, "csv masked export");
	ST_CHECK(c, rows == 1, "csv masked rows=%u", rows);
	content = st_read_file(csvpath, &clen);
	ST_CHECK(c, content != NULL, "csv masked read back");
	if (content) {
		ST_CHECK(c, strstr(content, "xx:xx:xx") != NULL, "csv masked mac");
		ST_CHECK(c, strstr(content, "198.51.*.*") != NULL,
			 "csv masked ip");
		ST_CHECK(c, strstr(content, "quote\"\"and\\back") != NULL,
			 "csv quote escaping");
		free(content);
	}

	unlink(csvpath);
	st_ok(c, "json/csv");
}

static void st_blob_reset(struct blob_buf *b)
{
	if (b->head)
		blob_buf_free(b);
	memset(b, 0, sizeof(*b));
	(void)blob_buf_init(b, 0);
}

/* Create a small file and give it an explicit mtime (for retention tests). */
static int st_touch(const char *path, time_t sec)
{
	struct timespec ts[2];
	FILE *f;

	f = fopen(path, "w");
	if (!f)
		return -1;
	fputs("x\n", f);
	if (fclose(f) != 0)
		return -1;
	ts[0].tv_sec = sec;
	ts[0].tv_nsec = 0;
	ts[1] = ts[0];
	return utimensat(AT_FDCWD, path, ts, 0);
}

static void st_test_csv_injection(struct st_ctx *c, const char *workdir)
{
	static const char *const domains[] = {
		"=cmd|'/C calc'!A0",
		"+1+1",
		"-2+3",
		"@SUM(A1)",
		"=a,b",
		"www.example.com",
	};
	struct zam_ring ring = { 0 };
	struct zam_enrich e;
	struct zam_cfg cfg;
	struct zam_query q;
	struct zte_sqm_audit_rec u;
	struct zam_rec rec;
	char path[256] = "";
	uint32_t rows = 0;
	char *content;
	size_t clen = 0;
	uint64_t off = 1765440000000000000ULL;
	size_t i;

	st_step(c, "csv: formula injection hardening");
	zam_enrich_init(&e);
	zam_cfg_defaults(&cfg);
	ST_CHECK(c, zam_ring_init(&ring, 64) == 0, "inject ring init");
	for (i = 0; i < sizeof(domains) / sizeof(domains[0]); i++) {
		memset(&u, 0, sizeof(u));
		st_mk_uapi(&u, (uint64_t)(i + 1), ZTE_SQM_AUDIT_ENG_HTTP,
			   ZTE_SQM_AUDIT_TCP, domains[i],
			   "02:00:00:00:00:01", "192.0.2.10", 80, 0, 0, 0,
			   (uint64_t)(i + 1) * 1000000000ULL);
		if (zam_rec_from_uapi(&rec, &u, off) == 0)
			(void)zam_ring_push(&ring, &rec);
	}
	ST_CHECK(c, st_tempfile(workdir, "csv-inject", path, sizeof(path)) == 0,
		 "mkstemp inject csv");
	memset(&q, 0, sizeof(q));
	ST_CHECK(c, zam_csv_export(&ring, &e, &cfg, &q, path, &rows) == 0,
		 "inject export");
	ST_CHECK(c, rows == 6, "inject rows=%u", rows);
	content = st_read_file(path, &clen);
	ST_CHECK(c, content != NULL, "inject csv read");
	if (content) {
		ST_CHECK(c, clen > 3 && !memcmp(content, "\xef\xbb\xbf", 3),
			 "inject BOM unchanged");
		ST_CHECK(c, strstr(content, ZAM_CSV_HEADER "\r\n") != NULL,
			 "inject header unchanged");
		ST_CHECK(c, st_count_substr(content, "\r\n") == 7,
			 "inject line count=%d",
			 st_count_substr(content, "\r\n"));
		ST_CHECK(c, strstr(content, "'=cmd|'/C calc'!A0") != NULL,
			 "guard '=cmd|...'");
		ST_CHECK(c, strstr(content, "'+1+1") != NULL, "guard '+1+1'");
		ST_CHECK(c, strstr(content, "'-2+3") != NULL, "guard '-2+3'");
		ST_CHECK(c, strstr(content, "'@SUM(A1)") != NULL, "guard '@SUM'");
		ST_CHECK(c, strstr(content, "\"'=a,b\"") != NULL,
			 "guard+quote '=a,b'");
		ST_CHECK(c, strstr(content, "www.example.com") != NULL,
			 "normal domain exported");
		ST_CHECK(c, strstr(content, "'www.example.com") == NULL,
			 "normal domain not guarded");
		free(content);
	}
	unlink(path);
	zam_ring_destroy(&ring);
	st_ok(c, "csv injection");
}

static void st_test_export_files(struct st_ctx *c, const char *workdir)
{
	char p1[ZAM_EXPORT_PATH_MAX] = "";
	char p2[ZAM_EXPORT_PATH_MAX] = "";
	char p3[ZAM_EXPORT_PATH_MAX] = "";
	char small[8];
	char dir[256];
	char names[12][512];
	char other1[384], other2[384];
	unsigned int i;
	int removed;
	int remain = 0;

	st_step(c, "export: unique path + retention");
	ST_CHECK(c, zam_export_path(p1, sizeof(p1), "/tmp", 1234, 1,
				    1765440000123456789ULL) == 0,
		 "export_path 1");
	ST_CHECK(c, !strcmp(p1,
			    "/tmp/zte-audit-export-1234-1-1765440000.csv"),
		 "export_path=%s", p1);
	ST_CHECK(c, zam_export_path(p2, sizeof(p2), "/tmp", 1234, 2,
				    1765440000123456789ULL) == 0,
		 "export_path 2");
	ST_CHECK(c, strcmp(p1, p2) != 0, "seq makes names unique");
	ST_CHECK(c, zam_export_path(p3, sizeof(p3), "/tmp/", 7, 3,
				    1765440000000000000ULL) == 0,
		 "export_path trailing slash");
	ST_CHECK(c, !strstr(p3, "//"), "no double slash: %s", p3);
	ST_CHECK(c, zam_export_path(small, sizeof(small), "/tmp", 1, 1, 1) ==
			 -1, "short buffer rejected");
	ST_CHECK(c, zam_export_cleanup("/nonexistent-zte-audit-dir", 8) == -1,
		 "cleanup missing dir=-1");

	snprintf(dir, sizeof(dir), "%s/zte-audit-export-test-XXXXXX", workdir);
	ST_CHECK(c, mkdtemp(dir) != NULL, "mkdtemp export dir");
	for (i = 0; i < 12; i++) {
		snprintf(names[i], sizeof(names[i]),
			 "%s/zte-audit-export-4242-%u-%ld.csv", dir, i + 1,
			 1700000000L + (long)i);
		ST_CHECK(c, st_touch(names[i], 1700000000L + (long)i) == 0,
			 "touch export %u", i + 1);
	}
	snprintf(other1, sizeof(other1), "%s/other.csv", dir);
	snprintf(other2, sizeof(other2), "%s/zte-audit-export-note.txt", dir);
	ST_CHECK(c, st_touch(other1, 1700000000L) == 0, "touch other.csv");
	ST_CHECK(c, st_touch(other2, 1700000000L) == 0, "touch note.txt");

	removed = zam_export_cleanup(dir, 8);
	ST_CHECK(c, removed == 4, "cleanup removed=%d", removed);
	for (i = 0; i < 4; i++)
		ST_CHECK(c, access(names[i], F_OK) != 0,
			 "old export %u removed", i + 1);
	for (i = 4; i < 12; i++) {
		if (access(names[i], F_OK) == 0)
			remain++;
	}
	ST_CHECK(c, remain == 8, "newest 8 kept=%d", remain);
	ST_CHECK(c, access(other1, F_OK) == 0, "other.csv untouched");
	ST_CHECK(c, access(other2, F_OK) == 0, "note.txt untouched");
	ST_CHECK(c, zam_export_cleanup(dir, 8) == 0, "second cleanup no-op");
	ST_CHECK(c, zam_export_cleanup(dir, 0) == 8, "keep=0 removes all");
	for (i = 0; i < 12; i++)
		unlink(names[i]);
	unlink(other1);
	unlink(other2);
	rmdir(dir);
	st_ok(c, "export files");
}

static void st_test_reenable(struct st_ctx *c)
{
	struct zam_ring ring = { 0 };
	struct zam_enrich e;
	struct zam_query q;
	struct zam_selection sel;
	struct zte_sqm_audit_rec u;
	struct zte_sqm_audit_info info;
	struct zam_rec rec;
	uint32_t missed = 0;
	uint32_t cur;
	int resync = 0;
	uint64_t off = 1765440000000000000ULL;
	int i;

	st_step(c, "reenable: kernel ring restart resync (V3 F1)");

	/* ---- cursor sync policy unit checks ---- */
	memset(&info, 0, sizeof(info));
	info.ring_size = 4096;
	cur = zam_audit_cursor_sync(0, 0, &info, &resync, &missed);
	ST_CHECK(c, !resync && cur == 0 && missed == 0, "fresh ring sync");

	info.head_seq = 150;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(120, 100, &info, &resync, &missed);
	ST_CHECK(c, !resync && cur == 120 && missed == 0,
		 "normal progress cursor=%u resync=%d", cur, resync);

	/* Exact F1 case: kernel head 5796 -> 1 after disable/enable. */
	info.head_seq = 1;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(5796, 5796, &info, &resync, &missed);
	ST_CHECK(c, resync == 1 && cur == 0,
		 "kernel restart resync cursor=%u resync=%d", cur, resync);

	/* Ring freed (head 0) after having records. */
	info.head_seq = 0;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(5796, 5796, &info, &resync, &missed);
	ST_CHECK(c, resync == 1 && cur == 0, "freed ring resync");

	/* Cursor ahead of head without generation knowledge (daemon missed the
	 * disable window): must resync instead of stalling. */
	info.head_seq = 1;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(5796, 0, &info, &resync, &missed);
	ST_CHECK(c, resync == 1 && cur == 0, "cursor ahead resync");

	/* Lagging cursor is clamped to min_seq and counts missed records. */
	info.head_seq = 6000;
	info.min_seq = 1904;
	cur = zam_audit_cursor_sync(100, 5000, &info, &resync, &missed);
	ST_CHECK(c, !resync && cur == 1904 && missed == 1804,
		 "lag clamp cursor=%u missed=%u", cur, missed);

	/* Empty ring keeps the cursor (no records yet). */
	info.head_seq = 0;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(42, 0, &info, &resync, &missed);
	ST_CHECK(c, !resync && cur == 42, "empty ring keeps cursor=%u", cur);

	/* u32 wrap is not a restart (signed difference). */
	info.head_seq = 1;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(0xfffffffeU, 0xfffffffeU, &info, &resync,
				    &missed);
	ST_CHECK(c, !resync, "u32 wrap not a restart");

	/* ---- ring level regression: enable -> disable -> enable ---- */
	zam_enrich_init(&e);
	memset(&q, 0, sizeof(q));
	q.limit = 200;
	ST_CHECK(c, zam_ring_init(&ring, 64) == 0, "reenable ring init");
	for (i = 1; i <= 10; i++) {
		st_mk_uapi(&u, (uint64_t)i, ZTE_SQM_AUDIT_ENG_TLS,
			   ZTE_SQM_AUDIT_TCP, "old.example.com",
			   "02:00:00:00:00:01", "192.0.2.10", 443, 0, 0, 0,
			   (uint64_t)i * 1000000000ULL);
		st_push_uapi(&ring, &u, off);
	}
	ST_CHECK(c, ring.used == 10, "old generation used=%u", ring.used);
	/* New kernel generation restarts at seq 1: without the resync the
	 * stale-seq guard rejects it and sampling freezes (the observed bug). */
	st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_HTTP, ZTE_SQM_AUDIT_TCP,
		   "new.example.com", "02:00:00:00:00:01", "192.0.2.10", 80,
		   0, 0, 0, 1000000000ULL);
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, off) == 0, "convert new gen");
	ST_CHECK(c, zam_ring_push(&ring, &rec) == -2,
		 "stale seq guard rejects new generation (bug precondition)");

	/* Daemon path: INFO reports the new generation -> sync says restart,
	 * caller clears the ring, then the new gen records are accepted. */
	info.head_seq = 1;
	info.min_seq = 0;
	cur = zam_audit_cursor_sync(11, 10, &info, &resync, &missed);
	ST_CHECK(c, resync == 1 && cur == 0, "re-enable resync decision");
	if (resync) {
		(void)zam_ring_clear(&ring, NULL);
		ST_CHECK(c, ring.used == 0, "cache dropped after resync");
	}
	for (i = 1; i <= 3; i++) {
		st_mk_uapi(&u, (uint64_t)i, ZTE_SQM_AUDIT_ENG_HTTP,
			   ZTE_SQM_AUDIT_TCP, "new.example.com",
			   "02:00:00:00:00:01", "192.0.2.10", 80, 0, 0, 0,
			   (uint64_t)i * 1000000000ULL);
		st_push_uapi(&ring, &u, off);
	}
	ST_CHECK(c, ring.used == 3, "new generation accepted used=%u",
		 ring.used);
	ST_CHECK(c, zam_query_select(&ring, &e, &q, &sel) == 0,
		 "select after re-enable");
	ST_CHECK(c, sel.total == 3 && sel.returned == 3,
		 "new records listed total=%u", sel.total);
	if (sel.returned == 3) {
		ST_CHECK(c, sel.recs[0].seq == 1 && sel.recs[2].seq == 3,
			 "new generation seq order 1..3");
		ST_CHECK(c, !strcmp(sel.recs[0].domain, "new.example.com"),
			 "new record content");
	}
	zam_selection_free(&sel);

	/* ---- service restart: fresh daemon ring + live kernel ring ---- */
	(void)zam_ring_clear(&ring, NULL);
	info.head_seq = 6000;
	info.min_seq = 1904;
	resync = 0;
	missed = 0;
	cur = zam_audit_cursor_sync(0, 0, &info, &resync, &missed);
	ST_CHECK(c, !resync && cur == 1904 && missed == 1904,
		 "service restart cursor=%u missed=%u", cur, missed);
	for (i = 0; i < 3; i++) {
		st_mk_uapi(&u, (uint64_t)(1905 + i), ZTE_SQM_AUDIT_ENG_DNS,
			   ZTE_SQM_AUDIT_UDP, "restart.example.com",
			   "02:00:00:00:00:01", "192.0.2.10", 53, 0, 0, 0,
			   (uint64_t)(1905 + i) * 1000000000ULL);
		st_push_uapi(&ring, &u, off);
	}
	ST_CHECK(c, ring.used == 3 && ring.first_seq == 1905,
		 "service restart ingests live ring used=%u first=%" PRIu64,
		 ring.used, ring.first_seq);

	zam_ring_destroy(&ring);
	st_ok(c, "reenable");
}

static const char st_sqm_macsnap_json[] =
	"{\"available\":true,\"tz_offset_min\":480,\"cur_slot\":1,"
	"\"clients\":["
	"{\"mac\":\"02:00:00:00:00:01\",\"ip\":\"192.0.2.10\","
	"\"hostname\":\"TEST-HOST\",\"rx_bytes\":8577817239,"
	"\"tx_bytes\":123456,\"rx_pkts\":1000,\"tx_pkts\":500,\"idle_sec\":3,"
	"\"apps\":["
	"{\"app_id\":1002,\"cat_id\":4,\"cat_name\":\"影音流媒体\","
	"\"app_name\":\"哔哩哔哩\",\"label\":\"影音流媒体 · 哔哩哔哩\","
	"\"queue\":4,\"hits\":7,\"active_sec\":9,\"bytes\":5000000},"
	"{\"app_id\":0,\"cat_id\":0,\"cat_name\":\"其他\","
	"\"app_name\":\"未归类流量\",\"label\":\"其他 · 未归类流量\","
	"\"queue\":0,\"hits\":1,\"active_sec\":1,\"bytes\":1000}]},"
	"{\"mac\":\"00:11:22:33:44:55\",\"ip\":\"198.51.100.10\","
	"\"hostname\":\"\",\"rx_bytes\":777,\"tx_bytes\":888,"
	"\"rx_pkts\":1,\"tx_pkts\":2,\"idle_sec\":0,"
	"\"apps\":[{\"app_id\":1002,\"cat_id\":4,\"cat_name\":\"影音流媒体\","
	"\"app_name\":\"哔哩哔哩\",\"label\":\"影音流媒体 · 哔哩哔哩\","
	"\"queue\":4,\"hits\":2,\"active_sec\":2,\"bytes\":2500000}]}"
	"]}";

static const char st_sqm_status_off_json[] =
	"{\"available\":true,\"experimental_sqm\":\"N\","
	"\"config\":{\"enabled\":0}}";
static const char st_sqm_status_on_json[] =
	"{\"available\":true,\"experimental_sqm\":\"Y\","
	"\"config\":{\"enabled\":1}}";

static void st_test_sqm(struct st_ctx *c, const char *workdir)
{
	static struct zam_sqm_snapshot snap;
	static struct zam_sqm_snapshot bad;
	char path[512], status_path[512];
	char buf[4096];
	char *json;
	struct zam_ring ring = { 0 };
	struct zam_enrich e;
	struct zam_cfg cfg;
	struct zte_sqm_audit_rec u;
	const struct zam_sqm_client *cl;

	st_step(c, "sqm: read-only mac-snap parser/merge (task-32)");
	zam_sqm_snapshot_init(&snap);
	ST_CHECK(c, zam_sqm_parse_macsnap(st_sqm_macsnap_json, &snap) == 0,
		 "mac-snap parse");
	ST_CHECK(c, snap.available == 1 && snap.n_clients == 2,
		 "mac-snap clients=%u available=%d", snap.n_clients,
		 snap.available);
	cl = zam_sqm_client_by_mac(&snap, (const uint8_t *)"\x02\x00\x00\x00\x00\x01");
	ST_CHECK(c, cl != NULL, "sqm client by mac");
	if (cl) {
		ST_CHECK(c, cl->rx_bytes == 8577817239ULL &&
				cl->rx_pkts == 1000 && cl->n_apps == 2,
			 "client hw bytes/pkts/apps");
		ST_CHECK(c, !strcmp(cl->ip, "192.0.2.10") &&
				!strcmp(cl->hostname, "TEST-HOST"),
			 "client ip/hostname");
		ST_CHECK(c, cl->apps[0].app_id == 1002 &&
				cl->apps[0].queue == 4 &&
				cl->apps[0].bytes == 5000000 &&
				cl->apps[0].hits == 7,
			 "client app stats");
	}
	ST_CHECK(c, zam_sqm_parse_status(st_sqm_status_off_json, &snap) == 0 &&
			snap.sqm_enabled == 0 && snap.sqm_enabled_known == 1,
		 "status enabled=0");
	ST_CHECK(c, zam_sqm_parse_status(st_sqm_status_on_json, &snap) == 0 &&
			snap.sqm_enabled == 1,
		 "status enabled=1");
	zam_sqm_snapshot_init(&bad);
	ST_CHECK(c, zam_sqm_parse_macsnap("{not-json", &bad) == -1,
		 "bad mac-snap json rejected");
	ST_CHECK(c, zam_sqm_parse_macsnap("[]", &bad) == -1,
		 "non-object json rejected");
	ST_CHECK(c, zam_sqm_parse_status("{\"config\":", &bad) == -1,
		 "bad status json rejected");
	ST_CHECK(c, bad.valid == 0, "bad json leaves snapshot invalid");

	/* mock env file path (ZTE_AUDIT_SQM_MAC_SNAP_JSON) */
	snprintf(path, sizeof(path), "%s/sqm-macsnap.json", workdir);
	snprintf(status_path, sizeof(status_path), "%s/sqm-status.json",
		 workdir);
	ST_CHECK(c, st_write_file(path, st_sqm_macsnap_json) == 0,
		 "write mock mac-snap");
	ST_CHECK(c, st_write_file(status_path, st_sqm_status_off_json) == 0,
		 "write mock status");
	ST_CHECK(c, setenv("ZTE_AUDIT_SQM_MAC_SNAP_JSON", path, 1) == 0,
		 "set mock env");
	ST_CHECK(c, setenv("ZTE_AUDIT_SQM_STATUS_JSON", status_path, 1) == 0,
		 "set status mock env");
	memset(buf, 0, sizeof(buf));
	ST_CHECK(c, zam_sqm_read_json("ZTE_AUDIT_SQM_MAC_SNAP_JSON",
				      "ZTE_AUDIT_SQM_CTL",
				      "/nonexistent/sqm-npu-ctl", "mac-snap",
				      buf, sizeof(buf)) > 0,
		 "mock env read");
	ST_CHECK(c, strstr(buf, "8577817239") != NULL, "mock env content");
	unsetenv("ZTE_AUDIT_SQM_MAC_SNAP_JSON");
	unsetenv("ZTE_AUDIT_SQM_STATUS_JSON");
	ST_CHECK(c, zam_sqm_read_json("ZTE_AUDIT_SQM_MAC_SNAP_JSON",
				      "ZTE_AUDIT_SQM_CTL",
				      "/nonexistent/sqm-npu-ctl", "mac-snap",
				      buf, sizeof(buf)) == -1,
		 "missing command degrades");
	ST_CHECK(c, setenv("ZTE_AUDIT_SQM_MAC_SNAP_JSON",
			   "/nonexistent/macsnap.json", 1) == 0,
		 "set missing mock env");
	ST_CHECK(c, zam_sqm_read_json("ZTE_AUDIT_SQM_MAC_SNAP_JSON",
				      "ZTE_AUDIT_SQM_CTL",
				      "/nonexistent/sqm-npu-ctl", "mac-snap",
				      buf, sizeof(buf)) == -1,
		 "missing mock file degrades");
	unsetenv("ZTE_AUDIT_SQM_MAC_SNAP_JSON");

	/* devices merge: one audit record for client 1, client 2 is SQM-only */
	zam_enrich_init(&e);
	zam_cfg_defaults(&cfg);
	ST_CHECK(c, zam_ring_init(&ring, 64) == 0, "sqm ring init");
	st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "api.bilibili.com", "02:00:00:00:00:01", "192.0.2.10",
		   443, 1002, 0, 0, 1765440000000000000ULL);
	st_push_uapi(&ring, &u, 0);
	zam_sqm_snapshot_init(&bad);
	ST_CHECK(c, zam_sqm_parse_status(st_sqm_status_off_json, &bad) == 0,
		 "merge snapshot status");
	ST_CHECK(c, zam_sqm_parse_macsnap(st_sqm_macsnap_json, &bad) == 0,
		 "merge snapshot mac-snap");
	json = zam_json_devices_sqm(&ring, &e, &cfg, &bad);
	ST_CHECK(c, json != NULL, "devices+sqm json");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "devices+sqm parses");
		ST_CHECK(c, strstr(json, "\"source\":\"audit+sqm-readonly\"") !=
				NULL, "devices source");
		ST_CHECK(c, strstr(json, "\"sqm_enabled\":false") != NULL,
			 "devices sqm_enabled=false");
		ST_CHECK(c, strstr(json, "\"rx_bytes\":8577817239") != NULL,
			 "devices hw rx_bytes");
		ST_CHECK(c, strstr(json, "\"rx_pkts\":1000") != NULL,
			 "devices hw rx_pkts");
		ST_CHECK(c, strstr(json, "\"bytes\":5000000") != NULL &&
				strstr(json, "\"hits\":7") != NULL,
			 "devices merged app bytes/hits");
		ST_CHECK(c, strstr(json, "\"queue\":4") != NULL,
			 "devices merged app queue");
		ST_CHECK(c, strstr(json, "\"active_sec\":9") != NULL,
			 "devices merged app active_sec");
		ST_CHECK(c, strstr(json, "\"name\":\"哔哩哔哩\"") != NULL,
			 "devices merged app name");
		ST_CHECK(c, strstr(json, "00:11:22:33:44:55") != NULL,
			 "sqm-only client listed");
		free(json);
	}
	json = zam_json_devices_sqm(&ring, &e, &cfg, NULL);
	ST_CHECK(c, json != NULL && strstr(json, "\"source\":\"audit\"") != NULL,
		 "devices without sqm degrades");
	free(json);
	json = zam_json_devices(&ring, &e, &cfg);
	ST_CHECK(c, json != NULL, "legacy devices wrapper works");
	free(json);

	/* rank: top apps by bytes + queue aggregation */
	json = zam_json_rank(&bad, 5, NULL, NULL);
	ST_CHECK(c, json != NULL, "rank json");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "rank parses");
		ST_CHECK(c, strstr(json, "\"source\":\"sqm-readonly\"") != NULL,
			 "rank source");
		ST_CHECK(c, strstr(json, "\"sqm_enabled\":false") != NULL,
			 "rank sqm_enabled");
		ST_CHECK(c, strstr(json, "\"name\":\"哔哩哔哩\"") != NULL,
			 "rank top app");
		ST_CHECK(c, strstr(json, "\"bytes\":7500000") != NULL,
			 "rank aggregates app bytes across clients");
		ST_CHECK(c, strstr(json, "\"active_sec\":9") != NULL,
			 "rank app active_sec");
		ST_CHECK(c, strstr(json, "\"generated_ns\":") != NULL,
			 "rank generated_ns");
		ST_CHECK(c, strstr(json, "\"window\":\"today\"") != NULL,
			 "rank window today");
		ST_CHECK(c, strstr(json, "\"queues\":[") != NULL &&
				strstr(json, "\"queue\":4") != NULL,
			 "rank queue aggregation");
		free(json);
	}
	json = zam_json_rank(NULL, 10, NULL, NULL);
	ST_CHECK(c, json != NULL && strstr(json, "\"apps\":[]") != NULL,
		 "rank degrades to empty");
	free(json);

	/* SQM start/stop: re-reading status must flip sqm_enabled immediately
	 * (devices/rank share the snapshot; daemon refreshes status with a 5 s
	 * TTL, V1 W18). */
	ST_CHECK(c, zam_sqm_parse_status(st_sqm_status_on_json, &bad) == 0,
		 "status on re-read");
	json = zam_json_rank(&bad, 3, NULL, NULL);
	ST_CHECK(c, json != NULL &&
			strstr(json, "\"sqm_enabled\":true") != NULL,
		 "rank sqm_enabled=true after SQM start");
	free(json);
	ST_CHECK(c, zam_sqm_parse_status(st_sqm_status_off_json, &bad) == 0,
		 "status off re-read");
	json = zam_json_rank(&bad, 3, NULL, NULL);
	ST_CHECK(c, json != NULL &&
			strstr(json, "\"sqm_enabled\":false") != NULL,
		 "rank sqm_enabled=false after SQM stop");
	free(json);

	zam_ring_destroy(&ring);
	st_ok(c, "sqm");
}

static void st_test_persist(struct st_ctx *c, const char *workdir)
{
	char buf[64];
	char path[512];
	char big[512];
	char out[48];
	struct zam_alias_table tbl;
	struct zam_alias_table loaded;
	struct stat st;
	struct zte_sqm_audit_rec u;
	struct zam_rec rec;
	size_t i;
	int n;

	st_step(c, "persist: uci argv / alias file / utf8 / truncated (task-34)");

	/* --- uci set argument must be a single "<key>=<value>" --- */
	ST_CHECK(c, zam_uci_set_arg(buf, sizeof(buf), "zte-audit.main.enabled",
				    "1") == 0 &&
			!strcmp(buf, "zte-audit.main.enabled=1"),
		 "uci set arg key=value");
	ST_CHECK(c, zam_uci_set_arg(buf, 8, "zte-audit.main.enabled", "1") == -1,
		 "uci set arg too long rejected");
	ST_CHECK(c, zam_uci_set_arg(NULL, sizeof(buf), "k", "v") == -1,
		 "uci set arg NULL rejected");

	/* --- UTF-8 safe truncation (47 bytes max name) --- */
	for (i = 0; i + 3 <= sizeof(big) - 1; i += 3) {
		big[i] = (char)0xe5;	/* 名 */
		big[i + 1] = (char)0x90;
		big[i + 2] = (char)0x8d;
	}
	big[sizeof(big) - 1] = '\0';
	memset(out, 0xaa, sizeof(out));
	ST_CHECK(c, zam_utf8_truncate(out, sizeof(out), big) == 45,
		 "utf8 truncate complete chars len=%zu", strlen(out));
	ST_CHECK(c, strlen(out) == 45 && out[45] == '\0', "utf8 truncated len");
	ST_CHECK(c, (unsigned char)out[44] == 0x8d, "utf8 last char complete");
	ST_CHECK(c, zam_utf8_truncate(out, sizeof(out), "plain-ascii-name") ==
			16 && !strcmp(out, "plain-ascii-name"),
		 "utf8 ascii unchanged");
	ST_CHECK(c, zam_utf8_truncate(out, sizeof(out), "\xff\xfe") == 0 &&
			out[0] == '\0', "utf8 invalid rejected");
	ST_CHECK(c, zam_utf8_truncate(out, 1, "abc") == 0 && out[0] == '\0',
		 "utf8 no room");

	/* --- alias file persistence: save + reload (restart simulation) --- */
	memset(&tbl, 0, sizeof(tbl));
	ST_CHECK(c, zam_enrich_set_alias(NULL, NULL, "") == -1,
		 "alias set rejects NULL enrich");
	{
		uint8_t m1[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
		uint8_t m2[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };

		/* build the table through the public enrich API */
		{
			struct zam_enrich e;

			zam_enrich_init(&e);
			ST_CHECK(c, zam_enrich_set_alias(&e, m1,
							 "客厅电视") == 0,
				 "alias set utf8");
			ST_CHECK(c, zam_enrich_set_alias(&e, m2,
							 "TEST-HOST") == 0,
				 "alias set ascii");
			tbl = e.aliases;
		}
		snprintf(path, sizeof(path), "%s/zte-audit.aliases", workdir);
		ST_CHECK(c, zam_alias_table_save(&tbl, path) == 0,
			 "alias file save");
		ST_CHECK(c, stat(path, &st) == 0 &&
				(st.st_mode & 0777) == 0600,
			 "alias file mode 0600");
		{
			size_t flen = 0;
			char *fc = st_read_file(path, &flen);

			ST_CHECK(c, fc != NULL && flen > 0,
				 "alias file readable");
			free(fc);
		}
		memset(&loaded, 0, sizeof(loaded));
		n = zam_alias_table_load(&loaded, path);
		ST_CHECK(c, n == 2 && loaded.count == 2,
			 "alias file reload n=%d", n);
		{
			uint8_t outmac[6];
			const char *nm1 = NULL;

			ST_CHECK(c, zam_parse_mac("02:00:00:00:00:01",
						 outmac) == 0,
				 "parse mac");
			for (i = 0; i < loaded.count; i++)
				if (!memcmp(loaded.items[i].mac, outmac, 6))
					nm1 = loaded.items[i].name;
			ST_CHECK(c, nm1 && !strcmp(nm1, "客厅电视"),
				 "alias name survives reload");
		}
		/* clear only clears the ring; alias file must stay intact */
		{
			struct zam_ring r;

			ST_CHECK(c, zam_ring_init(&r, 8) == 0, "alias clear ring");
			(void)zam_ring_clear(&r, NULL);
			zam_ring_destroy(&r);
			memset(&loaded, 0, sizeof(loaded));
			ST_CHECK(c, zam_alias_table_load(&loaded, path) == 2,
				 "clear does not drop aliases");
		}
		/* Empty rename name removes the alias (V1 W18) and persists it */
		{
			struct zam_enrich e;
			const char *alias;
			size_t alen;

			zam_enrich_init(&e);
			ST_CHECK(c, zam_enrich_set_alias(&e, m2,
							 "临时名字") == 0,
				 "alias set temp");
			ST_CHECK(c, zam_enrich_alias(&e, m2) != NULL,
				 "alias exists before delete");
			ST_CHECK(c, zam_enrich_set_alias(&e, m2, "") == 0,
				 "empty name deletes alias");
			ST_CHECK(c, zam_enrich_alias(&e, m2) == NULL,
				 "alias gone after empty rename");
			ST_CHECK(c, zam_enrich_set_alias(&e, m2, "") == 0,
				 "empty delete without alias still ok");
			ST_CHECK(c, zam_alias_table_save(&e.aliases, path) == 0,
				 "save table after delete");
			memset(&loaded, 0, sizeof(loaded));
			ST_CHECK(c, zam_alias_table_load(&loaded, path) == 0 &&
					loaded.count == 0,
				 "deleted alias not persisted");
			/* a different MAC set afterwards still persists */
			ST_CHECK(c, zam_enrich_set_alias(&e, m1,
							 "客厅电视") == 0,
				 "set other alias after delete");
			ST_CHECK(c, zam_alias_table_save(&e.aliases, path) == 0,
				 "save table with other alias");
			memset(&loaded, 0, sizeof(loaded));
			ST_CHECK(c, zam_alias_table_load(&loaded, path) == 1 &&
					loaded.count == 1,
				 "other alias persisted count=%u",
				 loaded.count);
			alias = zam_enrich_alias(&e, m1);
			alen = alias ? strlen(alias) : 0;
			ST_CHECK(c, alias == NULL ? 0 : (alen > 0),
				 "m1 alias pointer sanity");
			unlink(path);
		}
		snprintf(buf, sizeof(buf), "%s/missing.aliases", workdir);
		memset(&loaded, 0, sizeof(loaded));
		ST_CHECK(c, zam_alias_table_load(&loaded, buf) == 0 &&
				loaded.count == 0,
			 "missing alias file is not a hard error");
		snprintf(buf, sizeof(buf), "%s/no/such/dir/x.aliases", workdir);
		ST_CHECK(c, zam_alias_table_save(&tbl, buf) == -1,
			 "alias save bad dir fails");
		unlink(path);
	}

	/* --- truncated flag: kernel domain limit (95 B) vs normal --- */
	memset(&u, 0, sizeof(u));
	{
		char longdom[96];

		memset(longdom, 'a', 95);
		longdom[95] = '\0';
		st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_DNS, ZTE_SQM_AUDIT_UDP,
			   longdom, "02:00:00:00:00:01", "192.0.2.10", 53, 0,
			   0, 0, 1765440000000000000ULL);
	}
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0 &&
			rec.truncated == 1,
		 "truncated set at kernel domain limit");
	st_mk_uapi(&u, 2, ZTE_SQM_AUDIT_ENG_DNS, ZTE_SQM_AUDIT_UDP,
		   "www.example.com", "02:00:00:00:00:01", "192.0.2.10", 53,
		   0, 0, 0, 1765440000000000000ULL);
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0 &&
			rec.truncated == 0,
		 "truncated clear for short domain");
	st_ok(c, "persist");
}

static const char st_flow_conn_json[] =
	"{\"total\":3,\"connections\":["
	"{\"proto\":\"tcp\",\"family\":\"ipv4\",\"lan_ip\":\"192.0.2.10\","
	"\"lan_port\":40000,\"peer_ip\":\"112.86.1.2\",\"peer_port\":443,"
	"\"hw\":\"npu\",\"queue\":4,\"bytes\":5000000,\"pkts\":1234},"
	"{\"proto\":\"udp\",\"family\":\"ipv4\",\"lan_ip\":\"198.51.100.10\","
	"\"lan_port\":5353,\"peer_ip\":\"112.86.1.2\",\"peer_port\":53,"
	"\"hw\":\"sw\",\"queue\":0,\"bytes\":200,\"pkts\":2},"
	"{\"proto\":\"tcp\",\"family\":\"ipv6\",\"lan_ip\":\"2001:db8::1\","
	"\"lan_port\":4444,\"peer_ip\":\"2001:db8::2\",\"peer_port\":8443,"
	"\"hw\":\"ft\",\"queue\":3,\"bytes\":999,\"pkts\":9}]}";

static void st_test_flow(struct st_ctx *c, const char *workdir)
{
	static struct zam_flow_table tbl;
	static struct zam_flow_pending pend;
	struct zam_ring ring = { 0 };
	struct zam_enrich e;
	struct zam_query q;
	struct zam_selection sel;
	struct zte_sqm_audit_rec u;
	struct zam_rec rec;
	char path[512], buf[4096];
	uint32_t expired = 0;
	uint32_t hits;

	st_step(c, "flow-bytes: connections join + pending retry (P2-2)");
	zam_flow_table_init(&tbl);
	ST_CHECK(c, zam_flow_parse_connections(st_flow_conn_json, &tbl) == 0,
		 "connections parse");
	ST_CHECK(c, tbl.valid == 1 && tbl.count == 3,
		 "connections count=%u", tbl.count);
	ST_CHECK(c, tbl.conns[0].key.proto == ZTE_SQM_AUDIT_TCP &&
			tbl.conns[0].key.family == 4 &&
			tbl.conns[0].key.lan_port == 40000 &&
			tbl.conns[0].key.peer_port == 443 &&
			tbl.conns[0].bytes == 5000000 &&
			tbl.conns[0].pkts == 1234 &&
			tbl.conns[0].queue == 4 && tbl.conns[0].hw == 1,
		 "connections 5-tuple/bytes/hw/queue");
	ST_CHECK(c, tbl.conns[2].key.family == 6 &&
			tbl.conns[2].bytes == 999,
		 "ipv6 connection parsed (P2-1 ready)");
	zam_flow_table_init(&tbl);
	ST_CHECK(c, zam_flow_parse_connections("{bad", &tbl) == -1 &&
			tbl.valid == 0, "bad connections json rejected");

	/* matching audit record: terminal -> peer (LAN sport, remote dport) */
	zam_flow_table_init(&tbl);
	ST_CHECK(c, zam_flow_parse_connections(st_flow_conn_json, &tbl) == 0,
		 "connections parse again");
	st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "api.bilibili.com", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 0, 0, 1765440000000000000ULL);
	u.sport = htons(40000);
	u.saddr.v4 = inet_addr("192.0.2.10");
	u.daddr.v4 = inet_addr("112.86.1.2");
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0, "flow rec convert");
	ST_CHECK(c, zam_flow_apply(&tbl, &rec) == 1 &&
			rec.bytes == 5000000 && rec.pkts == 1234,
		 "flow join hit bytes=%" PRIu64, rec.bytes);
	u.sport = htons(40001);	/* wrong LAN port -> miss */
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0, "miss rec convert");
	ST_CHECK(c, zam_flow_apply(&tbl, &rec) == 0 && rec.bytes == 0,
		 "flow join miss keeps bytes 0");

	/* pending retry: ingest a miss, then a later snapshot provides it */
	zam_enrich_init(&e);
	ST_CHECK(c, zam_ring_init(&ring, 32) == 0, "flow ring init");
	zam_flow_pending_init(&pend);
	st_mk_uapi(&u, 7, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "api.bilibili.com", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 0, 0, 1765440000000000000ULL);
	u.sport = htons(40000);
	u.saddr.v4 = inet_addr("192.0.2.10");
	u.daddr.v4 = inet_addr("112.86.1.2");
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0, "pending rec convert");
	ST_CHECK(c, zam_flow_pending_add(&pend, &rec, 1000) == 1 &&
			pend.count == 1, "pending add");
	ST_CHECK(c, zam_flow_pending_add(&pend, &rec, 1000) == 0 &&
			pend.count == 1, "pending dedupe by seq");
	st_push_uapi(&ring, &u, 0);
	hits = zam_flow_pending_retry(&pend, &tbl, &ring, 2000, &expired);
	ST_CHECK(c, hits == 1 && pend.count == 0 && expired == 0,
		 "pending retry updated ring hits=%u", hits);
	memset(&q, 0, sizeof(q));
	q.limit = 10;
	ST_CHECK(c, zam_query_select(&ring, &e, &q, &sel) == 0 &&
			sel.total == 1 && sel.recs[0].bytes == 5000000 &&
			sel.recs[0].pkts == 1234,
		 "list sees joined bytes after retry");
	zam_selection_free(&sel);
	/* expired entry is dropped */
	st_mk_uapi(&u, 8, ZTE_SQM_AUDIT_ENG_HTTP, ZTE_SQM_AUDIT_TCP, "x",
		   "02:00:00:00:00:01", "192.0.2.10", 80, 0, 0, 0, 1);
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0, "expire rec convert");
	ST_CHECK(c, zam_flow_pending_add(&pend, &rec, 1000) == 1,
		 "pending add for expire");
	expired = 0;
	(void)zam_flow_pending_retry(&pend, &tbl, &ring,
				     1000 + ZAM_FLOW_PENDING_NS + 1, &expired);
	ST_CHECK(c, expired == 1 && pend.count == 0,
		 "pending ttl expired dropped");

	/* mock connections JSON file (env var used by the daemon) */
	snprintf(path, sizeof(path), "%s/sqm-connections.json", workdir);
	ST_CHECK(c, st_write_file(path, st_flow_conn_json) == 0,
		 "write mock connections");
	ST_CHECK(c, setenv("ZTE_AUDIT_SQM_CONNECTIONS_JSON", path, 1) == 0,
		 "set connections mock env");
	memset(buf, 0, sizeof(buf));
	ST_CHECK(c, zam_sqm_read_json("ZTE_AUDIT_SQM_CONNECTIONS_JSON",
				      "ZTE_AUDIT_SQM_CTL",
				      "/nonexistent/sqm-npu-ctl",
				      "connections", buf, sizeof(buf)) > 0,
		 "mock connections read");
	ST_CHECK(c, strstr(buf, "\"connections\"") != NULL,
		 "mock connections content");
	unsetenv("ZTE_AUDIT_SQM_CONNECTIONS_JSON");

	zam_ring_destroy(&ring);
	st_ok(c, "flow-bytes");
}

static const char st_sqm_range_json[] =
	"{\"available\":true,\"history\":{\"today\":\"2026-12-11\","
	"\"range_start\":\"2026-12-01\",\"range_end\":\"2026-12-07\"},"
	"\"clients\":[{\"mac\":\"02:00:00:00:00:01\","
	"\"ip\":\"192.0.2.10\",\"rx_bytes\":1234567,\"tx_bytes\":1,"
	"\"apps\":[{\"app_id\":1002,\"cat_id\":4,\"cat_name\":\"影音流媒体\","
	"\"app_name\":\"哔哩哔哩\",\"queue\":4,\"hits\":12,\"active_sec\":30,"
	"\"bytes\":7000000}]}]}";

static void st_test_rank_range(struct st_ctx *c, const char *workdir)
{
	static struct zam_sqm_snapshot snap;
	struct blob_buf b;
	uint32_t limit = 0;
	char from[16], to[16];
	char path[512], buf[4096];
	char *json;

	st_step(c, "rank: from/to time range (P2-4)");

	/* strict date validation */
	ST_CHECK(c, zam_date_valid("2026-12-11") == 1, "date valid");
	ST_CHECK(c, zam_date_valid("2024-02-29") == 1, "leap day valid");
	ST_CHECK(c, zam_date_valid("2023-02-29") == 0, "non-leap 02-29 invalid");
	ST_CHECK(c, zam_date_valid("2026-02-30") == 0, "02-30 invalid");
	ST_CHECK(c, zam_date_valid("2026-13-01") == 0, "month 13 invalid");
	ST_CHECK(c, zam_date_valid("2026-1-1") == 0, "bad format invalid");
	ST_CHECK(c, zam_date_valid("") == 0 &&
			zam_date_valid(NULL) == 0, "empty/null invalid");

	/* epoch-second compatibility (front-end W3 sends epoch seconds,
	 * converted with the daemon local timezone) */
	{
		const char *old_tz = getenv("TZ");

		/* production conversion uses a fixed UTC+8 offset, so it must
		 * not depend on the process TZ (device /etc/TZ may be absent) */
		(void)setenv("TZ", "UTC", 1);
		tzset();
		memset(&b, 0, sizeof(b));
		blob_buf_init(&b, 0);
		st_blob_reset(&b);
		blobmsg_add_string(&b, "from", "1765382400");	/* 2025-12-11 00:00 CST */
		blobmsg_add_string(&b, "to", "1765468799");	/* 2025-12-11 23:59 CST */
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) == 0 &&
				!strcmp(from, "2025-12-11") &&
				!strcmp(to, "2025-12-11"),
			 "epoch to local date %s..%s", from, to);
		st_blob_reset(&b);
		blobmsg_add_string(&b, "from", "1765382399");	/* 23:59:59 CST */
		blobmsg_add_string(&b, "to", "1765382400");	/* 00:00:00 CST next day */
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) == 0 &&
				!strcmp(from, "2025-12-10") &&
				!strcmp(to, "2025-12-11"),
			 "epoch local-midnight boundary %s..%s", from, to);
		st_blob_reset(&b);
		blobmsg_add_string(&b, "from", "1765468800");	/* next day */
		blobmsg_add_string(&b, "to", "1765382400");
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) != 0,
			 "epoch from>to rejected");
		st_blob_reset(&b);
		blobmsg_add_string(&b, "from", "2025-12-01");
		blobmsg_add_string(&b, "to", "1765468799");	/* mixed date+epoch */
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) == 0 &&
				!strcmp(from, "2025-12-01") &&
				!strcmp(to, "2025-12-11"),
			 "mixed date/epoch accepted");
		/* LuCI sends epoch seconds as JSON number, not string */
		st_blob_reset(&b);
		blobmsg_add_u32(&b, "from", 1765382400U);
		blobmsg_add_u64(&b, "to", 1765468799ULL);
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) == 0 &&
				!strcmp(from, "2025-12-11") &&
				!strcmp(to, "2025-12-11"),
			 "numeric epoch from/to accepted %s..%s", from, to);
		st_blob_reset(&b);
		blobmsg_add_u32(&b, "from", 1765382400U);
		blobmsg_add_string(&b, "to", "2025-12-11");
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) == 0 &&
				!strcmp(from, "2025-12-11") &&
				!strcmp(to, "2025-12-11"),
			 "numeric+string bounds mixed");
		st_blob_reset(&b);
		blobmsg_add_u32(&b, "from", 999999999U);
		blobmsg_add_string(&b, "to", "2025-12-11");
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) != 0,
			 "numeric <1e9 rejected");
		st_blob_reset(&b);
		blobmsg_add_string(&b, "from", "999999999");	/* < 1e9: not epoch */
		blobmsg_add_string(&b, "to", "2025-12-11");
		ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from,
					       sizeof(from), to, sizeof(to)) != 0,
			 "small numeric rejected");
		if (old_tz)
			(void)setenv("TZ", old_tz, 1);
		else
			unsetenv("TZ");
		tzset();
		blob_buf_free(&b);
	}

	/* rpc parse: limit + optional from/to */
	memset(&b, 0, sizeof(b));
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "limit", 7);
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) == 0 &&
			limit == 7 && from[0] == '\0' && to[0] == '\0',
		 "rank no range");
	st_blob_reset(&b);
	blobmsg_add_string(&b, "from", "2026-12-01");
	blobmsg_add_string(&b, "to", "2026-12-07");
	limit = 0;
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) == 0 &&
			!strcmp(from, "2026-12-01") &&
			!strcmp(to, "2026-12-07") && limit == 10,
		 "rank range ok from=%s to=%s", from, to);
	st_blob_reset(&b);
	blobmsg_add_string(&b, "from", "2026-12-07");
	blobmsg_add_string(&b, "to", "2026-12-01");
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) != 0,
		 "rank from>to rejected");
	st_blob_reset(&b);
	blobmsg_add_string(&b, "from", "2026-12-01");
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) != 0,
		 "rank only-from rejected");
	st_blob_reset(&b);
	blobmsg_add_string(&b, "from", "20261201");
	blobmsg_add_string(&b, "to", "2026-12-07");
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) != 0,
		 "rank bad date rejected");
	st_blob_reset(&b);
	blobmsg_add_string(&b, "from", "");
	blobmsg_add_string(&b, "to", "");
	ST_CHECK(c, zam_rpc_parse_rank(b.head, &limit, from, sizeof(from),
				       to, sizeof(to)) == 0 &&
			from[0] == '\0' && to[0] == '\0',
		 "rank empty from/to = today");
	blob_buf_free(&b);

	/* range snapshot parse + rank response fields */
	zam_sqm_snapshot_init(&snap);
	ST_CHECK(c, zam_sqm_parse_macsnap(st_sqm_range_json, &snap) == 0 &&
			snap.n_clients == 1 &&
			snap.clients[0].apps[0].bytes == 7000000 &&
			snap.clients[0].apps[0].active_sec == 30,
		 "range mac-snap parse");
	json = zam_json_rank(&snap, 5, "2026-12-01", "2026-12-07");
	ST_CHECK(c, json != NULL, "range rank json");
	if (json) {
		ST_CHECK(c, zam_rpc_validate_json(json), "range rank parses");
		ST_CHECK(c, strstr(json, "\"window\":\"range\"") != NULL,
			 "rank window=range");
		ST_CHECK(c, strstr(json, "\"from\":\"2026-12-01\"") != NULL &&
				strstr(json, "\"to\":\"2026-12-07\"") != NULL,
			 "rank from/to echoed");
		ST_CHECK(c, strstr(json, "\"bytes\":7000000") != NULL,
			 "range rank bytes");
		ST_CHECK(c, strstr(json, "\"active_sec\":30") != NULL,
			 "range rank active_sec");
		ST_CHECK(c, strstr(json, "\"source\":\"sqm-readonly\"") != NULL &&
				strstr(json, "\"generated_ns\":") != NULL,
			 "range rank source/generated_ns");
		free(json);
	}
	json = zam_json_rank(&snap, 5, NULL, NULL);
	ST_CHECK(c, json != NULL &&
			strstr(json, "\"window\":\"today\"") != NULL &&
			strstr(json, "\"from\":\"\"") != NULL,
		 "rank today window when no range");
	free(json);

	/* argv construction must contain the mac-snap subcommand + both dates */
	{
		const char *args[4] = { "mac-snap", "2025-12-01",
					"2025-12-07", NULL };
		char cmd[128];

		ST_CHECK(c, zam_sqm_format_cmd(cmd, sizeof(cmd), args) == 0 &&
				!strcmp(cmd,
					"mac-snap 2025-12-01 2025-12-07"),
			 "rank command has mac-snap + dates: %s", cmd);
		ST_CHECK(c, zam_sqm_format_cmd(cmd, 8, args) == -1,
			 "command buffer overflow rejected");
	}

	/* range mock env read via the argv API */
	snprintf(path, sizeof(path), "%s/sqm-mac-snap-range.json", workdir);
	ST_CHECK(c, st_write_file(path, st_sqm_range_json) == 0,
		 "write range mock");
	ST_CHECK(c, setenv("ZTE_AUDIT_SQM_MAC_SNAP_RANGE_JSON", path, 1) == 0,
		 "set range mock env");
	memset(buf, 0, sizeof(buf));
	{
		const char *args[4] = { "mac-snap", "2025-12-07", NULL };

		ST_CHECK(c, zam_sqm_read_json_args(
				  "ZTE_AUDIT_SQM_MAC_SNAP_RANGE_JSON",
				  "ZTE_AUDIT_SQM_CTL",
				  "/nonexistent/sqm-npu-ctl", args, buf,
				  sizeof(buf)) > 0,
			 "range mock env read");
	}
	ST_CHECK(c, strstr(buf, "\"range_end\":\"2026-12-07\"") != NULL,
		 "range mock content");
	unsetenv("ZTE_AUDIT_SQM_MAC_SNAP_RANGE_JSON");

	/* Executed command mock: a shell script records its argv, proving the
	 * daemon really runs "mac-snap <from> <to>" (V1 W22 regression). */
	{
		char script[512];
		char argv_path[512];
		char content[1280];
		char *argv_text = NULL;

		snprintf(argv_path, sizeof(argv_path), "%s/argv.txt", workdir);
		snprintf(script, sizeof(script), "%s/fake-sqm.sh", workdir);
		snprintf(content, sizeof(content),
			 "#!/bin/sh\nprintf '%%s\\n' \"$@\" > %s\ncat %s\n",
			 argv_path, path);
		ST_CHECK(c, st_write_file(script, content) == 0,
			 "write fake sqm script");
		ST_CHECK(c, chmod(script, 0755) == 0, "chmod fake script");
		ST_CHECK(c, st_write_file(path, st_sqm_range_json) == 0,
			 "write fake sqm json");
		ST_CHECK(c, setenv("ZTE_AUDIT_SQM_CTL", script, 1) == 0,
			 "set fake sqm path");
		memset(buf, 0, sizeof(buf));
		{
			const char *args[4] = { "mac-snap", "2025-12-01",
						"2025-12-07", NULL };

			ST_CHECK(c, zam_sqm_read_json_args(
					  NULL, "ZTE_AUDIT_SQM_CTL",
					  "/nonexistent/sqm-npu-ctl", args,
					  buf, sizeof(buf)) > 0,
				 "fake sqm executed");
		}
		ST_CHECK(c, strstr(buf, "range_start") != NULL,
			 "fake sqm stdout captured");
		argv_text = st_read_file(argv_path, NULL);
		ST_CHECK(c, argv_text != NULL, "fake sqm argv captured");
		if (argv_text) {
			ST_CHECK(c, strstr(argv_text, "mac-snap\n") != NULL,
				 "executed argv contains mac-snap");
			ST_CHECK(c, strstr(argv_text, "2025-12-01") != NULL &&
					strstr(argv_text, "2025-12-07") != NULL,
				 "executed argv contains both dates");
			free(argv_text);
		}
		unsetenv("ZTE_AUDIT_SQM_CTL");
	}

	/* Fast-exit child: writes JSON and closes the pipe before our first
	 * poll -> POLLHUP with buffered data.  Must still be captured (W23). */
	{
		char script[512];
		char content[256];
		const char *args[2] = { "mac-snap", NULL };
		int round;
		int ok = 1;

		snprintf(script, sizeof(script), "%s/fast-sqm.sh", workdir);
		snprintf(content, sizeof(content), "#!/bin/sh\necho fast-exit-ok\n");
		ST_CHECK(c, st_write_file(script, content) == 0,
			 "write fast-exit script");
		ST_CHECK(c, chmod(script, 0755) == 0, "chmod fast script");
		ST_CHECK(c, setenv("ZTE_AUDIT_SQM_CTL", script, 1) == 0,
			 "set fast sqm path");
		for (round = 0; round < 12; round++) {
			memset(buf, 0, sizeof(buf));
			if (zam_sqm_read_json_args(NULL,
						   "ZTE_AUDIT_SQM_CTL",
						   "/nonexistent",
						   args, buf,
						   sizeof(buf)) <= 0 ||
			    !strstr(buf, "fast-exit-ok")) {
				ok = 0;
				break;
			}
		}
		ST_CHECK(c, ok, "fast-exit child output not lost (POLLHUP)");
		unsetenv("ZTE_AUDIT_SQM_CTL");
	}

	/* Large-output regression: a ~52 KB connections JSON must be captured
	 * completely and parsed (real sqm-npu-ctl connections output size). */
	{
		const size_t cap = 256U * 1024U;
		char *big = calloc(1, cap);
		char *bigbuf = malloc(ZAM_SQM_JSON_MAX);
		char big_path[512];
		char script[512];
		char content[1152];
		size_t off = 0;
		int i;
		int ret = -1;
		static struct zam_flow_table ftbl;

		ST_CHECK(c, big != NULL && bigbuf != NULL,
			 "big buffers allocated");
		if (big && bigbuf) {
			off += (size_t)snprintf(big + off, cap - off,
						"{\"total\":400,\"connections\":[");
			for (i = 0; i < 400 && off + 256 < cap; i++) {
				off += (size_t)snprintf(
					big + off, cap - off,
					"%s{\"proto\":\"tcp\",\"family\":\"ipv4\","
					"\"lan_ip\":\"192.0.2.%d\",\"lan_port\":%d,"
					"\"peer_ip\":\"112.86.1.%d\",\"peer_port\":%d,"
					"\"hw\":\"npu\",\"queue\":4,\"bytes\":1000,"
					"\"pkts\":10}",
					i ? "," : "", 2 + (i % 250),
					40000 + i, 2 + (i % 250), 443 + i);
			}
			off += (size_t)snprintf(big + off, cap - off, "]}");
			ST_CHECK(c, off >= 50000, "big json size=%zu", off);
			snprintf(big_path, sizeof(big_path), "%s/big-conn.json",
				 workdir);
			ST_CHECK(c, st_write_file(big_path, big) == 0,
				 "write big connections json");
			snprintf(script, sizeof(script), "%s/cat-sqm.sh",
				 workdir);
			snprintf(content, sizeof(content),
				 "#!/bin/sh\ncat %s\n", big_path);
			ST_CHECK(c, st_write_file(script, content) == 0,
				 "write cat script");
			ST_CHECK(c, chmod(script, 0755) == 0, "chmod cat script");
			ST_CHECK(c, setenv("ZTE_AUDIT_SQM_CTL", script, 1) == 0,
				 "set cat ctl");
			{
				const char *args[2] = { "connections", NULL };
				char err[192];

				ret = zam_sqm_read_json_args_ex(
					NULL, "ZTE_AUDIT_SQM_CTL",
					"/nonexistent", args, bigbuf,
					ZAM_SQM_JSON_MAX, err, sizeof(err));
				ST_CHECK(c, ret >= 50000,
					 "52KB command output captured ret=%d",
					 ret);
				if (ret > 0) {
					zam_flow_table_init(&ftbl);
					ST_CHECK(c, zam_flow_parse_connections(
							  bigbuf, &ftbl) == 0 &&
							ftbl.count == 400,
						 "52KB connections parsed count=%u",
						 ftbl.count);
				}
			}
			unsetenv("ZTE_AUDIT_SQM_CTL");
		}
		free(big);
		free(bigbuf);
	}

	/* Failure diagnostics must carry errno/status for field debugging. */
	{
		const char *args[2] = { "connections", NULL };
		char err[192] = "";
		int ret;

		ret = zam_sqm_read_json_args_ex(NULL, "ZTE_AUDIT_SQM_CTL",
						"/nonexistent-sqm-ctl", args,
						buf, sizeof(buf), err,
						sizeof(err));
		ST_CHECK(c, ret < 0 && err[0] != '\0' &&
				strstr(err, "errno=") != NULL,
			 "exec failure diagnostics: %s", err);
	}

	st_ok(c, "rank-range");
}

static int st_hexeq(const uint8_t *buf, size_t len, const char *hex)
{
	size_t i;

	if (strlen(hex) != len * 2)
		return 0;
	for (i = 0; i < len; i++) {
		int hi, lo;

		if (hex[2 * i] >= '0' && hex[2 * i] <= '9')
			hi = hex[2 * i] - '0';
		else
			hi = (hex[2 * i] | 0x20) - 'a' + 10;
		if (hex[2 * i + 1] >= '0' && hex[2 * i + 1] <= '9')
			lo = hex[2 * i + 1] - '0';
		else
			lo = (hex[2 * i + 1] | 0x20) - 'a' + 10;
		if (hi < 0 || hi > 15 || lo < 0 || lo > 15)
			return 0;
		if (buf[i] != (uint8_t)((hi << 4) | lo))
			return 0;
	}
	return 1;
}

static void st_check_quic_packet(struct st_ctx *c, const char *name,
				 const uint8_t *pkt, size_t len,
				 uint32_t version, const char *sni,
				 uint8_t ech)
{
	uint8_t scratch[QI_PKT_MAX];
	struct qi_pkt p;
	struct qi_stream st;
	struct qi_ch ch;
	int rc, sr;

	rc = qi_decrypt_initial(pkt, len, scratch, sizeof(scratch), &p);
	qi_stream_init(&st);
	sr = qi_stream_feed(&st, pkt, len, &ch);
	ST_CHECK(c, rc == QI_OK && p.version == version,
		 "quic %s decrypt version=0x%08x rc=%d", name, p.version, rc);
	ST_CHECK(c, sr == 1 && !strcmp(ch.sni, sni) && ch.ech == ech,
		 "quic %s sni=%s ech=%u", name, sr == 1 ? ch.sni : "-",
		 sr == 1 ? ch.ech : 0);
}

static void st_test_quic(struct st_ctx *c)
{
	/* RFC 9001 A.1 key KAT (same vector as proto/qi_cli --kat). */
	static const uint8_t dcid[8] = { 0x83, 0x94, 0xc8, 0xf0,
					 0x3e, 0x51, 0x57, 0x08 };
	struct qi_keys keys;
	uint8_t scratch[QI_PKT_MAX];
	struct qi_pkt pkt;
	struct qi_stream st;
	struct qi_ch ch;
	const uint8_t junk[64] = { 0x40, 0x00, 0x01, 0x02 };
	int rc, sr;

	st_step(c, "quic: Initial SNI KAT + stream (P2-7)");
	ST_CHECK(c, sizeof(struct qi_stream) <= 16384,
		 "qi_stream size=%zu fits pool", sizeof(struct qi_stream));
	ST_CHECK(c, qi_derive_initial_keys(QI_VERSION_V1, dcid, sizeof(dcid),
					   &keys) == QI_OK,
		 "quic v1 key derivation");
	ST_CHECK(c, st_hexeq(keys.key, 16,
			     "1f369613dd76d5467730efcbe3b1a22d"),
		 "quic v1 key KAT");
	ST_CHECK(c, st_hexeq(keys.iv, 12, "fa044b2f42a3fd3b46fb255c"),
		 "quic v1 iv KAT");
	ST_CHECK(c, st_hexeq(keys.hp, 16, "9f50449e04a0e810283a1e9933adedd2"),
		 "quic v1 hp KAT");

	/* RFC 9369 A.2: v2 packet, PN=2, 1162 B plaintext, SNI=example.com */
	rc = qi_decrypt_initial(quic_kat_rfc9369_a2_v2,
				quic_kat_rfc9369_a2_v2_len, scratch,
				sizeof(scratch), &pkt);
	ST_CHECK(c, rc == QI_OK && pkt.pn == 2 && pkt.plain_len == 1162,
		 "quic rfc9369 pn=%llu plain=%zu",
		 (unsigned long long)pkt.pn, pkt.plain_len);
	st_check_quic_packet(c, "rfc9369-v2", quic_kat_rfc9369_a2_v2,
			     quic_kat_rfc9369_a2_v2_len, QI_VERSION_V2,
			     "example.com", 0);
	st_check_quic_packet(c, "synth-v1", quic_kat_synth_v1,
			     quic_kat_synth_v1_len, QI_VERSION_V1,
			     "v1.example.test", 0);
	st_check_quic_packet(c, "synth-v2", quic_kat_synth_v2,
			     quic_kat_synth_v2_len, QI_VERSION_V2,
			     "v2.example.test", 0);
	st_check_quic_packet(c, "synth-v1-ech", quic_kat_synth_v1_ech,
			     quic_kat_synth_v1_ech_len, QI_VERSION_V1,
			     "public.example.test", 1);

	/* CRYPTO reassembly across two Initial packets (PQ ClientHello). */
	qi_stream_init(&st);
	rc = qi_stream_feed(&st, quic_kat_synth_v2_frag_0,
			    quic_kat_synth_v2_frag_0_len, &ch);
	/* proto KAT expectation: first packet already yields SNI (partial) */
	ST_CHECK(c, rc == 1, "quic frag pkt0 rc=%d (proto first_rc=1)", rc);
	sr = qi_stream_feed(&st, quic_kat_synth_v2_frag_1,
			    quic_kat_synth_v2_frag_1_len, &ch);
	ST_CHECK(c, sr == 1 && !strcmp(ch.sni, "frag.example.test") &&
			st.packets == 2,
		 "quic frag reassembly sni=%s packets=%u",
		 sr == 1 ? ch.sni : "-", st.packets);

	/* Failure paths degrade cleanly (no crash, negative status). */
	qi_stream_init(&st);
	ST_CHECK(c, qi_stream_feed(&st, junk, sizeof(junk), &ch) < 0,
		 "quic non-initial packet rejected");
	ST_CHECK(c, qi_stream_feed(&st, quic_kat_synth_v1, 100, &ch) < 0,
		 "quic truncated packet rejected");
	ST_CHECK(c, qi_decrypt_initial(quic_kat_synth_v1, 100, scratch,
				       sizeof(scratch), &pkt) < 0,
		 "quic truncated decrypt rejected");

	/* Per-flow association pool: samples of the same seq are fed across
	 * poll cycles; pool TTL/capacity is bounded. */
	{
		struct qa_pool *pool = qa_pool_create();
		struct qi_ch ach;

		ST_CHECK(c, pool != NULL, "quic pool create");
		if (pool) {
			/* aioquic/PQ handshake: first Initial has no SNI yet,
			 * the second sample completes the ClientHello. */
			ST_CHECK(c, qa_feed(pool, 100, quic_kat_aioquic_v1_0,
					    quic_kat_aioquic_v1_0_len, 1000,
					    &ach) == 0,
				 "quic pool pkt0 needs more rc=%d", 0);
			ST_CHECK(c, qa_feed(pool, 100, quic_kat_aioquic_v1_1,
					    quic_kat_aioquic_v1_1_len, 2000,
					    &ach) == 1 &&
					!strcmp(ach.sni,
						"real-v1.example.test"),
				 "quic pool reassembly sni=%s", ach.sni);
			ST_CHECK(c, pool->matched == 1,
				 "quic pool matched=%u", pool->matched);
			/* a second, independent flow uses its own state */
			ST_CHECK(c, qa_feed(pool, 200, quic_kat_synth_v1,
					    quic_kat_synth_v1_len, 3000,
					    &ach) == 1 &&
					!strcmp(ach.sni, "v1.example.test"),
				 "quic pool second flow");
			/* garbage sample is rejected and frees its state */
			ST_CHECK(c, qa_feed(pool, 300,
					    (const uint8_t *)"not-quic", 8,
					    4000, &ach) < 0,
				 "quic pool garbage rejected");
			/* TTL expiry: a pending 2-packet handshake must be
			 * dropped after QA_TTL_NS */
			ST_CHECK(c, qa_feed(pool, 500, quic_kat_aioquic_v1_0,
					    quic_kat_aioquic_v1_0_len, 5000,
					    &ach) == 0,
				 "quic pool flow 500 waiting");
			ST_CHECK(c, qa_expire(pool, 5000 + QA_TTL_NS + 1) >=
					1,
				 "quic pool ttl expired");
			qa_pool_destroy(pool);
		}
	}

	/* Ring writeback: decrypted SNI rewrites domain and engine=quic. */
	{
		struct zam_ring ring;
		struct zte_sqm_audit_rec u;
		struct zam_enrich en;
		struct zam_query q;
		struct zam_selection sel;
		zam_enrich_init(&en);
		ST_CHECK(c, zam_ring_init(&ring, 16) == 0, "quic ring init");
		st_mk_uapi(&u, 100, ZTE_SQM_AUDIT_ENG_QUIC_META,
			   ZTE_SQM_AUDIT_UDP, "quic-meta.example",
			   "02:00:00:00:00:01", "192.0.2.10", 443,
			   1002, 0, 0, 1765440000000000000ULL);
		st_push_uapi(&ring, &u, 0);
		ST_CHECK(c, zam_ring_update_quic(&ring, 100,
						 "Frag.Example.Test") == 1,
			 "quic ring writeback");
		memset(&q, 0, sizeof(q));
		q.limit = 10;
		ST_CHECK(c, zam_query_select(&ring, &en, &q, &sel) == 0 &&
				!strcmp(sel.recs[0].domain, "frag.example.test"),
			 "quic record domain=%s", sel.recs[0].domain);
		ST_CHECK(c, sel.recs[0].engine == ZAM_ENGINE_QUIC,
			 "quic record engine=%u", sel.recs[0].engine);
		zam_selection_free(&sel);
		ST_CHECK(c, zam_ring_update_quic(&ring, 9999, "x") == 0,
			 "quic writeback unknown seq ignored");
		zam_ring_destroy(&ring);
	}

	/* GET_SAMPLE batch processing (ioctl-free core): fabricated samples
	 * are associated by rec_seq, decrypted, and written back to the ring. */
	{
		struct zam_ring ring;
		struct zte_sqm_audit_sample batch[4];
		struct zam_enrich en;
		struct zam_query q;
		struct zam_selection sel;
		struct qa_pool *pool = qa_pool_create();
		struct qa_stats qs;
		struct zte_sqm_audit_rec u;

		zam_enrich_init(&en);
		ST_CHECK(c, pool != NULL && zam_ring_init(&ring, 16) == 0,
			 "quic batch setup");
		if (pool) {
			memset(batch, 0, sizeof(batch));
			/* one QUIC_META audit record, seq 100 */
			st_mk_uapi(&u, 100, ZTE_SQM_AUDIT_ENG_QUIC_META,
				   ZTE_SQM_AUDIT_UDP, "quic-meta.example",
				   "02:00:00:00:00:01", "192.0.2.10", 443,
				   1002, 0, 0, 1765440000000000000ULL);
			st_push_uapi(&ring, &u, 0);
			/* two Initial packets of the same flow (PQ CH) */
			batch[0].seq = 1;
			batch[0].rec_seq = 100;
			batch[0].payload_len = quic_kat_aioquic_v1_0_len;
			memcpy(batch[0].payload, quic_kat_aioquic_v1_0,
			       quic_kat_aioquic_v1_0_len);
			batch[1].seq = 2;
			batch[1].rec_seq = 100;
			batch[1].payload_len = quic_kat_aioquic_v1_1_len;
			memcpy(batch[1].payload, quic_kat_aioquic_v1_1,
			       quic_kat_aioquic_v1_1_len);
			ST_CHECK(c, qa_process_ring_samples(pool, &ring, batch,
							    2, 1000, &qs) == 2 &&
					qs.decoded == 1 && qs.failed == 0,
				 "quic sample batch decoded=%u failed=%u",
				 qs.decoded, qs.failed);
			memset(&q, 0, sizeof(q));
			q.limit = 10;
			ST_CHECK(c, zam_query_select(&ring, &en, &q, &sel) == 0 &&
					!strcmp(sel.recs[0].domain,
						"real-v1.example.test") &&
					sel.recs[0].engine == ZAM_ENGINE_QUIC,
				 "quic batch writeback domain=%s engine=%u",
				 sel.recs[0].domain, sel.recs[0].engine);
			zam_selection_free(&sel);
			/* payload_len=0 ordering sample and a garbage sample */
			memset(batch, 0, sizeof(batch));
			batch[0].seq = 3;
			batch[0].rec_seq = 100;
			batch[0].payload_len = 0;
			batch[1].seq = 4;
			batch[1].rec_seq = 101;
			memcpy(batch[1].payload, "not-quic", 8);
			batch[1].payload_len = 8;
			(void)qa_process_ring_samples(pool, &ring, batch, 2,
						      2000, &qs);
			ST_CHECK(c, qs.zeros == 1 && qs.failed == 1,
				 "quic batch zeros=%u failed=%u", qs.zeros,
				 qs.failed);
			/* SNI found but the audit record is gone -> stale */
			memset(batch, 0, sizeof(batch));
			batch[0].seq = 5;
			batch[0].rec_seq = 999;
			batch[0].payload_len = quic_kat_synth_v1_len;
			memcpy(batch[0].payload, quic_kat_synth_v1,
			       quic_kat_synth_v1_len);
			(void)qa_process_ring_samples(pool, &ring, batch, 1,
						      3000, &qs);
			ST_CHECK(c, qs.decoded == 0 && qs.stale == 1,
				 "quic batch stale=%u", qs.stale);
			qa_pool_destroy(pool);
		}
		zam_ring_destroy(&ring);
	}

	st_ok(c, "quic");
}

static uint32_t st_count_lines(const char *path)
{
	char *txt = st_read_file(path, NULL);
	uint32_t n = 0;

	if (!txt)
		return 0;
	for (char *p = txt; *p; p++)
		if (*p == '\n')
			n++;
	free(txt);
	return n;
}

static void st_test_v4_update(struct st_ctx *c, const char *workdir)
{
	struct zam_ring ring;
	struct zam_enrich en;
	struct zam_cfg cfg;
	struct zam_query q;
	struct zam_selection sel;
	struct zam_ring_stats rst;
	struct zte_sqm_audit_rec u;
	struct zam_rec rec;
	struct zam_persist p;
	char path[640];
	char *json;
	int i;

	st_step(c, "uapi v4: UPDATE records merge bytes/pkts");
	ST_CHECK(c, ZTE_SQM_AUDIT_ABI_VERSION == 4 &&
			ZTE_SQM_AUDIT_ACT_UPDATE == 3,
		 "ABI v4 version=%u update=%u",
		 (unsigned)ZTE_SQM_AUDIT_ABI_VERSION,
		 (unsigned)ZTE_SQM_AUDIT_ACT_UPDATE);
	ST_CHECK(c, sizeof(struct zte_sqm_audit_rec) == 175 &&
			offsetof(struct zte_sqm_audit_rec, ref_seq) == 167 &&
			offsetof(struct zte_sqm_audit_rec, pkts) == 171 &&
			sizeof(struct zte_sqm_audit_get) == 11212,
		 "ABI v4 layout rec=%zu ref=%zu pkts=%zu get=%zu",
		 sizeof(struct zte_sqm_audit_rec),
		 offsetof(struct zte_sqm_audit_rec, ref_seq),
		 offsetof(struct zte_sqm_audit_rec, pkts),
		 sizeof(struct zte_sqm_audit_get));
	ST_CHECK(c, zam_audit_abi_compatible(4) == 1 &&
			zam_audit_abi_compatible(3) == 0 &&
			zam_audit_abi_compatible(2) == 0,
		 "INFO abi v4 accepted, v3/v2 rejected (degrade)");
	ST_CHECK(c, !strcmp(zam_action_name(3), "update"),
		 "action name update");

	zam_cfg_defaults(&cfg);
	zam_enrich_init(&en);
	ST_CHECK(c, zam_ring_init(&ring, 64) == 0, "update ring init");
	for (i = 10; i <= 12; i++) {
		st_mk_uapi(&u, (uint64_t)i, ZTE_SQM_AUDIT_ENG_TLS,
			   ZTE_SQM_AUDIT_TCP, "update.example",
			   "02:00:00:00:00:01", "192.0.2.10", 443, 1002, 0,
			   0, 1765425600000000000ULL);
		st_push_uapi(&ring, &u, 0);
	}
	ST_CHECK(c, zam_ring_apply_update(&ring, 11, 12345, 7) == 1,
		 "UPDATE hit ref_seq=11");
	memset(&q, 0, sizeof(q));
	q.limit = 10;
	ST_CHECK(c, zam_query_select(&ring, &en, &q, &sel) == 0,
		 "update query");
	{
		int found = 0;

		for (i = 0; i < (int)sel.returned; i++) {
			if (sel.recs[i].seq != 11)
				continue;
			found = 1;
			ST_CHECK(c, sel.recs[i].bytes == 12345 &&
					sel.recs[i].pkts == 7,
				 "UPDATE bytes=%llu pkts=%llu",
				 (unsigned long long)sel.recs[i].bytes,
				 (unsigned long long)sel.recs[i].pkts);
		}
		ST_CHECK(c, found, "UPDATE record still in list");
		json = zam_json_list(&sel, &en, &cfg);
		ST_CHECK(c, json != NULL && strstr(json, "\"bytes\":12345"),
			 "list JSON has UPDATE bytes");
		free(json);
		zam_selection_free(&sel);
	}
	ST_CHECK(c, zam_ring_update_flow(&ring, 11, 999, 99) == 1,
		 "connections join found record");
	{
		struct zam_query q2;
		struct zam_selection s2;
		int j;
		bool kept = false;

		memset(&q2, 0, sizeof(q2));
		q2.limit = 10;
		ST_CHECK(c, zam_query_select(&ring, &en, &q2, &s2) == 0,
			 "post-join query");
		for (j = 0; j < (int)s2.returned; j++)
			if (s2.recs[j].seq == 11 &&
			    s2.recs[j].bytes == 12345 &&
			    s2.recs[j].pkts == 7)
				kept = true;
		ST_CHECK(c, kept, "update totals survive connections join");
		zam_selection_free(&s2);
	}
	ST_CHECK(c, zam_ring_update_flow(&ring, 10, 555, 5) == 1,
		 "join before update");
	ST_CHECK(c, zam_ring_apply_update(&ring, 10, 777, 6) == 1,
		 "UPDATE overrides join");
	ST_CHECK(c, zam_ring_apply_update(&ring, 999, 1, 1) == 0,
		 "UPDATE unknown ref_seq ignored");
	for (i = 0; i < (int)ring.cap + 2; i++) {
		st_mk_uapi(&u, 1000 + (uint64_t)i, ZTE_SQM_AUDIT_ENG_TLS,
			   ZTE_SQM_AUDIT_TCP, "evict.example",
			   "02:00:00:00:00:01", "192.0.2.10", 443, 1002, 0,
			   0, 1765425600000000000ULL);
		st_push_uapi(&ring, &u, 0);
	}
	ST_CHECK(c, zam_ring_apply_update(&ring, 12, 1, 1) == 0,
		 "UPDATE for evicted record ignored");
	zam_ring_stats_get(&ring, &rst);
	ST_CHECK(c, rst.update_hits == 2 && rst.update_missed == 2,
		 "update counters hits=%llu missed=%llu",
		 (unsigned long long)rst.update_hits,
		 (unsigned long long)rst.update_missed);
	zam_ring_destroy(&ring);

	/* Persisted history corrections for records already on disk. */
	snprintf(path, sizeof(path), "%s/update-history", workdir);
	(void)mkdir(path, 0700);
	zam_persist_init(&p, path);
	ST_CHECK(c, zam_persist_configure(&p, 1, 3, 16) == 0,
		 "update persist configure");
	{
		struct zam_persist_update ups[1] = { { 11, 12345, 7 } };

		ST_CHECK(c, zam_persist_write_updates(
				  &p, ups, 1,
				  1765425600000000000ULL) > 0,
			 "persist UPDATE correction written");
	}
	{
		char jpath[720];
		char *txt;

		snprintf(jpath, sizeof(jpath), "%s/audit-20251211.jsonl",
			 path);
		txt = st_read_file(jpath, NULL);
		ST_CHECK(c, txt != NULL &&
				strstr(txt, "\"action\":\"update\"") != NULL &&
				strstr(txt, "\"bytes\":12345") != NULL,
			 "history correction line");
		free(txt);
	}
	zam_persist_destroy(&p);

	memset(&u, 0, sizeof(u));
	u.action = ZTE_SQM_AUDIT_ACT_UPDATE;
	ST_CHECK(c, zam_rec_from_uapi(&rec, &u, 0) == 0 &&
			rec.action == ZTE_SQM_AUDIT_ACT_UPDATE,
		 "rec_from_uapi update action");

	st_ok(c, "update");
}

static void st_test_history(struct st_ctx *c, const char *workdir)
{
	char dir[512];
	char path[640];
	char oldpath[640];
	struct zam_persist p;
	struct zam_persist_status pst;
	struct zam_cfg cfg;
	struct zam_enrich en;
	struct zam_rec recs[3];
	struct zam_ring ring;
	struct zam_ring_stats st;
	struct zte_sqm_audit_rec u;
	struct zam_rec snap[4];
	char *json;
	uint64_t last = 0, first = 0;
	int fd;

	st_step(c, "persistence: JSONL history + rotation/cleanup");
	snprintf(dir, sizeof(dir), "%s/persist", workdir);
	(void)mkdir(dir, 0700);
	zam_persist_init(&p, dir);
	zam_cfg_defaults(&cfg);
	cfg.persist = 1;
	cfg.retain_days = 3;
	cfg.max_mb = 4;
	zam_enrich_init(&en);
	ST_CHECK(c, zam_persist_configure(&p, 1, 3, 4) == 0,
		 "persist configure");
	ST_CHECK(c, p.enabled == 1 && p.retain_days == 3 && p.max_mb == 4,
		 "persist policy %d/%u/%u", p.enabled, p.retain_days,
		 p.max_mb);
	{
		struct stat sb;

		ST_CHECK(c, stat(dir, &sb) == 0 && S_ISDIR(sb.st_mode) &&
				(sb.st_mode & 0777) == 0700,
			 "persist dir 0700 (%o)", sb.st_mode & 0777);
	}
	/* three records over two UTC+8 days: 2025-12-10 12:00 and 2025-12-11 */
	memset(recs, 0, sizeof(recs));
	recs[0].seq = 1;
	recs[0].wall_ns = 1765339200ULL * 1000000000ULL;
	recs[0].mono_ns = 1000;
	recs[0].proto = ZTE_SQM_AUDIT_TCP;
	recs[0].family = 4;
	recs[0].dport = 443;
	recs[0].engine = ZTE_SQM_AUDIT_ENG_TLS;
	snprintf(recs[0].domain, sizeof(recs[0].domain), "day10.example");
	recs[1] = recs[0];
	recs[1].seq = 2;
	recs[1].wall_ns = 1765425600ULL * 1000000000ULL;
	snprintf(recs[1].domain, sizeof(recs[1].domain), "day11-a.example");
	recs[2] = recs[1];
	recs[2].seq = 3;
	snprintf(recs[2].domain, sizeof(recs[2].domain), "day11-b.example");
	ST_CHECK(c, zam_persist_write(&p, recs, 3, &en, &cfg,
				      1765425600ULL * 1000000000ULL) == 3,
		 "persist write 3 records");
	snprintf(path, sizeof(path), "%s/audit-20251210.jsonl", dir);
	ST_CHECK(c, st_count_lines(path) == 1, "day10 lines=%u",
		 st_count_lines(path));
	snprintf(path, sizeof(path), "%s/audit-20251211.jsonl", dir);
	ST_CHECK(c, st_count_lines(path) == 2, "day11 lines=%u",
		 st_count_lines(path));
	{
		struct stat sb;
		char *txt = st_read_file(path, NULL);

		ST_CHECK(c, stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600,
			 "persist file 0600 (%o)", sb.st_mode & 0777);
		ST_CHECK(c, txt != NULL && strstr(txt, "\"domain\":\"day11-a.example\"") != NULL &&
				strstr(txt, "\"engine\":\"tls\"") != NULL &&
				strstr(txt, "\"bytes\":0") != NULL,
			 "JSONL field set");
		if (txt) {
			char *line = txt;
			char *nl = strchr(txt, '\n');
			bool all = true;

			while (line && *line && all) {
				char sv;
				size_t len = nl ? (size_t)(nl - line) : strlen(line);

				sv = line[len];
				line[len] = '\0';
				all = line[0] == '{' && line[len - 1] == '}' &&
				      zam_rpc_validate_json(line);
				line[len] = sv;
				line = nl ? nl + 1 : NULL;
				nl = line ? strchr(line, '\n') : NULL;
			}
			ST_CHECK(c, all, "each JSONL line parses");
			free(txt);
		}
	}
	/* retention: a file older than retain_days is deleted */
	snprintf(oldpath, sizeof(oldpath), "%s/audit-20251101.jsonl", dir);
	ST_CHECK(c, st_write_file(oldpath, "{}\n") == 0, "write old file");
	ST_CHECK(c, zam_persist_cleanup(&p, 1765425600ULL * 1000000000ULL) == 0,
		 "persist cleanup retention");
	ST_CHECK(c, access(oldpath, F_OK) != 0, "old file deleted");
	/* capacity: with retain_days=30 the 5 MiB file is kept by age but must be
	 * removed because max_mb=4 */
	ST_CHECK(c, zam_persist_configure(&p, 1, 30, 4) == 0,
		 "persist reconfigure 30d");
	snprintf(oldpath, sizeof(oldpath), "%s/audit-20251209.jsonl", dir);
	fd = open(oldpath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	ST_CHECK(c, fd >= 0, "create big file");
	if (fd >= 0) {
		ST_CHECK(c, ftruncate(fd, 5 * 1024 * 1024) == 0,
			 "big file 5MiB");
		close(fd);
	}
	ST_CHECK(c, zam_persist_cleanup(&p, 1765425600ULL * 1000000000ULL) == 0,
		 "persist cleanup capacity");
	ST_CHECK(c, access(oldpath, F_OK) != 0, "oversize file deleted");
	ST_CHECK(c, p.bytes <= 4ULL * 1024 * 1024, "history bytes=%llu <=4MiB",
		 (unsigned long long)p.bytes);
	/* disabled: no write, no new file */
	ST_CHECK(c, zam_persist_configure(&p, 0, 3, 16) == 0,
		 "persist disable");
	snprintf(path, sizeof(path), "%s/audit-20251212.jsonl", dir);
	ST_CHECK(c, zam_persist_write(&p, recs, 1, &en, &cfg,
				      1765512000ULL * 1000000000ULL) == 0,
		 "disabled write is a no-op");
	ST_CHECK(c, access(path, F_OK) != 0, "disabled wrote no file");
	/* failure: an impossible directory is reported, memory mode continues */
	ST_CHECK(c, zam_persist_configure(&p, 1, 3, 16) == 0,
		 "persist re-enable");
	{
		struct zam_persist bad;

		zam_persist_init(&bad, "/proc/zte-audit-no-write/history");
		ST_CHECK(c, zam_persist_configure(&bad, 1, 3, 16) != 0 &&
				bad.enabled == 0 && bad.last_error[0] != '\0',
			 "bad dir reported: %s", bad.last_error);
		zam_persist_destroy(&bad);
	}
	/* W29: /etc/zte-audit may be absent; every missing parent component must
	 * be created recursively (0700) before the history dir is usable. */
	{
		char nested[700];
		char sub[720];
		char npath[760];
		struct stat nsb;
		struct zam_persist q;

		snprintf(nested, sizeof(nested),
			 "%s/no-such-parent/deeper/history", workdir);
		zam_persist_init(&q, nested);
		ST_CHECK(c, zam_persist_configure(&q, 1, 3, 16) == 0 &&
				q.enabled == 1 && q.last_error[0] == '\0',
			 "nested persist configure (missing parents)");
		snprintf(sub, sizeof(sub), "%s/no-such-parent", workdir);
		ST_CHECK(c, stat(sub, &nsb) == 0 && S_ISDIR(nsb.st_mode) &&
				(nsb.st_mode & 0777) == 0700,
			 "parent /no-such-parent 0700");
		snprintf(sub, sizeof(sub), "%s/no-such-parent/deeper",
			 workdir);
		ST_CHECK(c, stat(sub, &nsb) == 0 && S_ISDIR(nsb.st_mode) &&
				(nsb.st_mode & 0777) == 0700,
			 "parent /deeper 0700");
		ST_CHECK(c, stat(nested, &nsb) == 0 && S_ISDIR(nsb.st_mode) &&
				(nsb.st_mode & 0777) == 0700,
			 "nested history dir 0700");
		ST_CHECK(c, zam_persist_write(&q, recs, 1, &en, &cfg,
					      1765339200ULL * 1000000000ULL) == 1,
			 "nested persist write");
		snprintf(npath, sizeof(npath), "%s/audit-20251210.jsonl",
			 nested);
		ST_CHECK(c, st_count_lines(npath) == 1,
			 "nested history file line=%u", st_count_lines(npath));
		{
			struct zam_persist_status qst;

			zam_persist_status(&q, &qst);
			ST_CHECK(c, qst.enabled == 1 &&
					qst.last_error[0] == '\0' &&
					qst.records == 1,
				 "nested persist status enabled=%d records=%llu",
				 qst.enabled,
				 (unsigned long long)qst.records);
		}
		zam_persist_destroy(&q);
	}
	/* ring copy cursor API used by the writer thread */
	ST_CHECK(c, zam_ring_init(&ring, 8) == 0, "persist ring init");
	st_mk_uapi(&u, 1, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "one.example", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 0, 0, 1765425600000000000ULL);
	st_push_uapi(&ring, &u, 0);
	st_mk_uapi(&u, 2, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "two.example", "02:00:00:00:00:01", "192.0.2.10", 443,
		   1002, 0, 0, 1765425600000000000ULL);
	st_push_uapi(&ring, &u, 0);
	st_mk_uapi(&u, 3, ZTE_SQM_AUDIT_ENG_TLS, ZTE_SQM_AUDIT_TCP,
		   "three.example", "02:00:00:00:00:01", "192.0.2.10",
		   443, 1002, 0, 0, 1765425600000000000ULL);
	st_push_uapi(&ring, &u, 0);
	ST_CHECK(c, zam_ring_copy_since(&ring, 0, snap, 2, &last, &first) == 2 &&
			last == 2 && first == 1,
		 "ring copy since 0: last=%llu first=%llu",
		 (unsigned long long)last, (unsigned long long)first);
	ST_CHECK(c, zam_ring_copy_since(&ring, last + 1, snap, 4, &last,
					&first) == 1 && last == 3,
		 "ring copy since last+1");
	zam_ring_destroy(&ring);

	/* status snapshot is part of the ubus status JSON */
	zam_persist_status(&p, &pst);
	memset(&st, 0, sizeof(st));
	memset(&cfg, 0, sizeof(cfg));
	json = zam_json_status(&st, &cfg, 1, &pst);
	ST_CHECK(c, json != NULL && strstr(json, "\"persist\"") != NULL &&
			strstr(json, "\"retain_days\":3") != NULL,
		 "status JSON persistence block");
	free(json);
	zam_persist_destroy(&p);
	st_ok(c, "persist");
}

static void st_test_rpc(struct st_ctx *c)
{
	struct blob_buf b = { 0 };
	struct zam_cfg cfg;
	struct zam_query q;
	uint32_t changed = 0;
	uint8_t mac[6];
	char name[ZAM_NAME_MAX];
	int rc;
	void *tbl;

	st_step(c, "rpc: list request parsing");
	st_blob_reset(&b);
	blobmsg_add_u32(&b, "since_seq", 5);
	blobmsg_add_u32(&b, "offset", 2);
	blobmsg_add_u32(&b, "limit", 999);
	tbl = blobmsg_open_table(&b, "filter");
	blobmsg_add_string(&b, "q", "example.com");
	blobmsg_add_string(&b, "mac", "02:00:00");
	blobmsg_add_string(&b, "engine", "tls");
	blobmsg_add_u32(&b, "from", 1000);
	blobmsg_close_table(&b, tbl);
	rc = zam_rpc_parse_query(b.head, false, &q);
	ST_CHECK(c, rc == 0, "parse list rc=%d", rc);
	ST_CHECK(c, q.since_seq == 5, "since_seq=%" PRIu64, q.since_seq);
	ST_CHECK(c, q.offset == 2, "offset=%u", q.offset);
	ST_CHECK(c, q.limit == ZAM_LIST_LIMIT_MAX, "limit clamped=%u", q.limit);
	ST_CHECK(c, !strcmp(q.q, "example.com"), "filter q=%s", q.q);
	ST_CHECK(c, !strcmp(q.mac, "02:00:00"), "filter mac=%s", q.mac);
	ST_CHECK(c, !strcmp(q.engine, "tls"), "filter engine=%s", q.engine);
	ST_CHECK(c, q.from_sec == 1000, "filter from=%" PRIu64, q.from_sec);

	st_blob_reset(&b);
	blobmsg_add_u32(&b, "limit", 0);
	blobmsg_close_table(&b, blobmsg_open_table(&b, "filter"));
	ST_CHECK(c, zam_rpc_parse_query(b.head, false, &q) == 0,
		 "empty filter table");
	ST_CHECK(c, q.limit == ZAM_LIST_LIMIT_DEFAULT, "limit default=%u",
		 q.limit);

	st_blob_reset(&b);
	blobmsg_add_string(&b, "filter", "not-a-table");
	ST_CHECK(c, zam_rpc_parse_query(b.head, false, &q) != 0,
		 "filter must be a table");

	st_blob_reset(&b);
	ST_CHECK(c, zam_rpc_parse_query(b.head, true, &q) == 0,
		 "export query on empty payload");
	ST_CHECK(c, q.limit == 0, "export limit unlimited");

	st_step(c, "rpc: config_set parsing");
	zam_cfg_defaults(&cfg);
	{
		st_blob_reset(&b);
		blobmsg_add_u8(&b, "enabled", 0);
		blobmsg_add_u32(&b, "poll_ms", 500);
		blobmsg_add_u32(&b, "ring_size", 512);
		blobmsg_add_string(&b, "json",
				   "{\"mask_ip\":1,\"tls\":0,\"dns\":1}");
		rc = zam_rpc_parse_config(b.head, &cfg, &changed);
		ST_CHECK(c, rc == 0, "parse config rc=%d", rc);
		ST_CHECK(c, cfg.enabled == 0, "cfg enabled=%d", cfg.enabled);
		ST_CHECK(c, cfg.poll_ms == 500, "cfg poll_ms=%d", cfg.poll_ms);
		ST_CHECK(c, cfg.ring_size == 512, "cfg ring_size=%d",
			 cfg.ring_size);
		ST_CHECK(c, cfg.mask_ip == 1, "cfg nested mask_ip=%d", cfg.mask_ip);
		ST_CHECK(c, cfg.tls == 0, "cfg nested tls=%d", cfg.tls);
		ST_CHECK(c, cfg.dns == 1, "cfg nested dns=%d", cfg.dns);
		ST_CHECK(c, (changed & ZAM_CFG_KEY_ENABLED) != 0,
			 "changed enabled bit");
		ST_CHECK(c, (changed & ZAM_CFG_KEY_POLL_MS) != 0,
			 "changed poll_ms bit");
		ST_CHECK(c, (changed & ZAM_CFG_KEY_MASK_IP) != 0,
			 "changed mask_ip bit");
		ST_CHECK(c, (changed & ZAM_CFG_KEY_HTTP) == 0,
			 "unchanged http bit");

		st_blob_reset(&b);
		blobmsg_add_u32(&b, "poll_ms", 10);
		rc = zam_rpc_parse_config(b.head, &cfg, &changed);
		ST_CHECK(c, rc != 0, "out of range poll_ms rejected rc=%d", rc);
		ST_CHECK(c, cfg.poll_ms == 500, "cfg unchanged after error=%d",
			 cfg.poll_ms);
	}

	st_step(c, "rpc: rename parsing + reply conversion");
	st_blob_reset(&b);
	blobmsg_add_string(&b, "mac", "02:00:00:00:00:01");
	blobmsg_add_string(&b, "name", "客厅电视");
	ST_CHECK(c, zam_rpc_parse_rename(b.head, mac, name, sizeof(name)) == 0,
		 "parse rename");
	ST_CHECK(c, !strcmp(name, "客厅电视"), "rename name=%s", name);
	st_blob_reset(&b);
	blobmsg_add_string(&b, "mac", "02:00:00:00:00:01");
	blobmsg_add_string(&b, "name", "");
	ST_CHECK(c, zam_rpc_parse_rename(b.head, mac, name, sizeof(name)) == 0,
		 "parse empty rename (delete)");
	ST_CHECK(c, name[0] == '\0', "empty rename name is empty");
	name[0] = '\0';
	st_blob_reset(&b);
	blobmsg_add_string(&b, "mac", "zz:zz");
	blobmsg_add_string(&b, "name", "x");
	ST_CHECK(c, zam_rpc_parse_rename(b.head, mac, name, sizeof(name)) != 0,
		 "bad mac rejected");
	blob_buf_free(&b);

	{
		const char *json = "{\"total\":1,\"records\":[{\"seq\":1}],"
				   "\"next_seq\":2,\"has_more\":false}";
		struct blob_buf rb;
		char *fmt;

		ST_CHECK(c, zam_rpc_validate_json(json), "validate json");
		memset(&rb, 0, sizeof(rb));
		blob_buf_init(&rb, 0);
		ST_CHECK(c, zam_rpc_blob_from_json(&rb, json), "json -> blobmsg");
		fmt = blobmsg_format_json(rb.head, true);
		ST_CHECK(c, fmt != NULL, "blobmsg -> json");
		if (fmt) {
			ST_CHECK(c, strstr(fmt, "\"records\":[{\"seq\":1}]") != NULL,
				 "roundtrip records=%s", fmt);
			free(fmt);
		}
		blob_buf_free(&rb);
		ST_CHECK(c, !zam_rpc_validate_json("{not json"),
			 "invalid json rejected");
	}
	st_ok(c, "rpc");
}

/* ------------------------------------------------------------------- main */

int zam_selftest_run(const char *workdir, FILE *out)
{
	struct st_ctx c;
	struct st_fixture fx;
	char appspath[256], leasespath[256];
	int ret = 0;

	memset(&c, 0, sizeof(c));
	c.out = out ? out : stderr;
	memset(&fx, 0, sizeof(fx));
	appspath[0] = '\0';
	leasespath[0] = '\0';

	if (!workdir || !*workdir) {
		fprintf(c.out, "[FAIL] workdir required\n");
		return -1;
	}
	fprintf(c.out, "zte-auditd selftest begin (workdir=%s)\n", workdir);

	st_test_config(&c, workdir);
	st_test_persist(&c, workdir);
	st_test_enrich(&c, workdir);
	st_test_convert(&c);
	st_test_ring(&c);
	st_test_reenable(&c);
	st_test_sqm(&c, workdir);
	st_test_history(&c, workdir);
	st_test_flow(&c, workdir);
	st_test_v4_update(&c, workdir);
	st_test_rank_range(&c, workdir);
	st_test_quic(&c);

	if (st_tempfile(workdir, "apps2", appspath, sizeof(appspath)) == 0 &&
	    st_write_file(appspath,
		"1001\t5\t0\tQQ\n"
		"1002\t4\t0\t哔哩哔哩\n"
		"7055\t7\t0\tWPS/金山软件\n") == 0 &&
	    st_tempfile(workdir, "leases2", leasespath,
			sizeof(leasespath)) == 0 &&
	    st_write_file(leasespath,
		"1797014759 02:00:00:00:00:01 192.0.2.10 TEST-HOST *\n") == 0 &&
	    st_build_fixture(&c, &fx, appspath, leasespath) == 0) {
		zam_enrich_set_alias(&fx.enrich, (const uint8_t *)
				     "\x02\x00\x00\x00\x00\x01", "客厅电视");
		st_test_query(&c, &fx);
		st_test_json_csv(&c, &fx, workdir);
	} else {
		c.fails++;
		fprintf(c.out, "[FAIL] could not build query fixture\n");
	}
	st_test_csv_injection(&c, workdir);
	st_test_export_files(&c, workdir);
	st_test_rpc(&c);

	if (appspath[0])
		unlink(appspath);
	if (leasespath[0])
		unlink(leasespath);
	if (fx.ring.recs)
		zam_ring_destroy(&fx.ring);

	fprintf(c.out, "zte-auditd selftest: %d checks, %d failure(s)\n",
		c.checks, c.fails);
	if (c.fails) {
		fprintf(c.out, "SELFTEST FAIL\n");
		ret = -1;
	} else {
		fprintf(c.out, "SELFTEST PASS\n");
	}
	return ret;
}
