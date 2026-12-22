// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-auditd: ZWRT ZX279133/ZX279132 NPU-Coordinated Zero-Polling Audit Daemon
 *
 * Wakes strictly via poll(EPOLLIN) on /dev/zx279133-ctl (0% idle CPU),
 * aggregates 160-byte kernel L7 behavior records in bounded static memory,
 * streams <=96 KiB UBIFS power-cut-safe snapshots in <3 KiB stack chunks,
 * and serves ubus RPCs ("zte.audit") to LuCI without fork/openssl/sqlite/libm.
 */

#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include <linux/zte_npu_ctl.h>
#include <zte_core.h>

static_assert(sizeof(struct zte_npu_audit_rec) == 160,
	      "struct zte_npu_audit_rec must be 160 bytes");
static_assert(sizeof(struct zte_npu_audit_op_req) == 128,
	      "struct zte_npu_audit_op_req must be 128 bytes");

#define ZAUDIT_UCI_PATH		"/etc/config/zte_audit"
#define ZAUDIT_PERSIST_DIR	"/etc/zte-audit"
#define ZAUDIT_PERSIST_FILE	"/etc/zte-audit/audit.zba"
#define ZAUDIT_PERSIST_TMP	"/etc/zte-audit/.audit.zba.tmp"
#define ZAUDIT_RULE_STATS_FILE	"/etc/zte-audit/rules.zba"
#define ZAUDIT_RULE_STATS_TMP	"/etc/zte-audit/.rules.zba.tmp"
#define ZAUDIT_RULE_STATS_MAGIC	0x3152425aU /* "ZBR1" */
#define ZAUDIT_RULE_STATS_VERSION 1U
#define ZAUDIT_SUMMARY_BUCKETS	24U
#define ZAUDIT_TOP_N		8U
#define ZAUDIT_TOP_RULES_N	5U
#define ZAUDIT_DHCP_LEASES	"/tmp/dhcp.leases"
#define ZAUDIT_NPU_DEV		"/dev/zx279133-ctl"

#define ZAUDIT_MAX_HIST_CAP	4096U
#define ZAUDIT_MAX_CLIENTS	128U
#define ZAUDIT_MAX_DOMAINS	512U
#define ZAUDIT_MAX_LEASES	256U
#define ZAUDIT_MAX_RULES	24U
#define ZAUDIT_RULE_TEXT_LEN	32U
#define ZAUDIT_RULE_VAL_LEN	128U
#define ZAUDIT_MAX_LOGS		64U
#define ZAUDIT_LOG_MSG_LEN	112U
#define ZAUDIT_PERSIST_MAX_RECS	512U
#define ZAUDIT_PERSIST_CHUNK	16U     /* 16 * 168 B = 2.6 KiB micro-stack */
#define ZAUDIT_PERSIST_MAX_BYTES 98304U /* Hard <= 96 KiB cap (Issue #50) */
#define ZAUDIT_MAGIC		0x3141425aU /* "ZBA1" */
#define ZAUDIT_FMT_VERSION	1U

struct zaudit_entry {
	uint64_t first_ts;
	uint64_t last_ts;
	uint32_t hits;
	uint8_t  mac[6];
	uint8_t  family;
	uint8_t  l4proto;
	uint8_t  l7proto;
	uint8_t  action;
	uint8_t  flags;
	uint8_t  cat_id;
	uint16_t lan_port;
	uint16_t peer_port;
	uint16_t app_id;
	uint16_t aux_u16;
	uint8_t  lan_addr[16];
	uint8_t  peer_addr[16];
	char     host[ZTE_NPU_AUDIT_HOST_LEN];
	char     extra[ZTE_NPU_AUDIT_EXTRA_LEN];
};

struct zaudit_client {
	bool     used;
	uint8_t  mac[6];
	uint8_t  family;
	uint8_t  pad;
	uint8_t  last_ip[16];
	uint64_t last_ts;
	uint64_t total_hits;
	uint64_t dns_hits;
	uint64_t web_hits;
	uint64_t quic_hits;
	uint64_t block_hits;
	char     top_host[ZTE_NPU_AUDIT_HOST_LEN];
};

struct zaudit_domain {
	bool     used;
	char     host[ZTE_NPU_AUDIT_HOST_LEN];
	uint64_t last_ts;
	uint64_t hits;
	uint64_t dns_hits;
	uint64_t tls_hits;
	uint64_t quic_hits;
	uint64_t block_hits;
	uint8_t  last_mac[6];
};

struct zaudit_lease {
	uint8_t  mac[6];
	uint32_t ipv4_be;
	char     hostname[48];
};

struct zaudit_zba_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t count;
	uint32_t crc32;
	uint64_t saved_ts;
	uint64_t dedup_merged;
};

struct zaudit_rule_stat_disk {
	char     id[ZAUDIT_RULE_TEXT_LEN];
	uint64_t hits;
	uint64_t last_ts;
	uint8_t  last_mac[6];
	uint8_t  pad[2];
	char     last_target[ZTE_NPU_AUDIT_HOST_LEN];
};

struct zaudit_rule_stats_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t count;
	uint32_t crc32;
	uint64_t saved_ts;
};

static_assert(sizeof(struct zaudit_rule_stat_disk) == 128,
	      "rule stat disk record must be 128 bytes");

enum zaudit_rule_field {
	ZAUDIT_RF_HOST = 0,
	ZAUDIT_RF_EXTRA,
	ZAUDIT_RF_MAC,
	ZAUDIT_RF_IP,
	ZAUDIT_RF_PROTO,
	ZAUDIT_RF_ACTION,
	ZAUDIT_RF_L4,
	ZAUDIT_RF_PORT,
};

enum zaudit_rule_match {
	ZAUDIT_RM_CONTAINS = 0,
	ZAUDIT_RM_EXACT,
	ZAUDIT_RM_SUFFIX,
	ZAUDIT_RM_PREFIX,
};

enum zaudit_log_level {
	ZAUDIT_LOG_INFO = 0,
	ZAUDIT_LOG_NOTICE,
	ZAUDIT_LOG_WARN,
	ZAUDIT_LOG_ERROR,
};

struct zaudit_rule {
	char     id[ZAUDIT_RULE_TEXT_LEN];
	char     name[ZAUDIT_RULE_TEXT_LEN];
	char     value[ZAUDIT_RULE_VAL_LEN];
	uint8_t  field;
	uint8_t  match;
	uint8_t  severity;
	bool     enabled;
	bool     valid;
	uint8_t  mac_bin[6];
	bool     has_mac;
	uint8_t  ip_family;
	uint8_t  ip_bin[16];
	bool     has_ip;
	uint32_t port_num;
	uint64_t hits;
	uint64_t last_ts;
	uint64_t last_log_ts;
	uint8_t  last_mac[6];
	char     last_target[ZTE_NPU_AUDIT_HOST_LEN];
	char     error[48];
};

struct zaudit_log_entry {
	uint64_t ts;
	uint64_t seq;
	uint8_t  level;
	char     msg[ZAUDIT_LOG_MSG_LEN];
};

struct zaudit_kbase {
	uint64_t total_events;
	uint64_t dns_hits;
	uint64_t http_hits;
	uint64_t tls_hits;
	uint64_t quic_hits;
	uint64_t quic_budget_skips;
	uint64_t sqm_block_hits;
};

struct zaudit_cfg {
	bool     enabled;
	bool     log_dns;
	bool     log_l4;
	bool     quic_decrypt;
	bool     persist;
	uint32_t quic_budget_pps;
	uint32_t dedup_window_sec;
	uint32_t max_records;
	uint32_t persist_interval_sec;
};

static struct zaudit_cfg g_cfg;
static struct zaudit_entry g_hist[ZAUDIT_MAX_HIST_CAP];
static uint32_t g_hist_head;
static uint32_t g_hist_count;
static uint64_t g_dedup_merged;
static uint64_t g_persisted_events;
static uint64_t g_ech_hits;
static uint64_t g_pq_2pkt_hits;
static uint64_t g_cursor_seq;
static bool g_dirty;
static bool g_loading_persist;
static bool g_persist_loaded;
static struct zaudit_kbase g_kbase;
static uint64_t g_persist_errors;
static uint64_t g_drain_errors;
static uint64_t g_persist_saved_ts;
static uint64_t g_last_drain_ts;
static uint64_t g_last_reload_ts;
static uint64_t g_start_ts;

static struct zaudit_rule g_rules[ZAUDIT_MAX_RULES];
static uint32_t g_rule_count;
static uint32_t g_rule_invalid;
static uint64_t g_rule_hits;
static struct zaudit_log_entry g_logs[ZAUDIT_MAX_LOGS];
static uint32_t g_log_head;
static uint32_t g_log_count;
static uint64_t g_log_seq;

static struct zaudit_client g_clients[ZAUDIT_MAX_CLIENTS];
static struct zaudit_domain g_domains[ZAUDIT_MAX_DOMAINS];
static struct zaudit_lease g_leases[ZAUDIT_MAX_LEASES];
static uint32_t g_lease_count;
static time_t g_lease_mtime;
static off_t g_lease_size;
static bool g_lease_loaded;

static struct uloop_fd g_ctl_ufd;
static struct uloop_timeout g_persist_timer;
static struct ubus_auto_conn g_ubus_conn;
static struct blob_buf g_bb;

static uint32_t zaudit_crc32_update(uint32_t state, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = state;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xedb88320U & (-(crc & 1U)));
	}
	return crc;
}

static bool zaudit_write_full(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = write(fd, p, left);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		p += (size_t)n;
		left -= (size_t)n;
	}
	return true;
}

static bool zaudit_read_full(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t left = len;

	while (left > 0) {
		ssize_t n = read(fd, p, left);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		if (n == 0)
			return false;
		p += (size_t)n;
		left -= (size_t)n;
	}
	return true;
}

static bool zaudit_mac_is_zero(const uint8_t mac[6])
{
	return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static void zaudit_fmt_mac(const uint8_t mac[6], char out[18])
{
	snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void zaudit_fmt_ip(uint8_t family, const uint8_t addr[16],
			  char *out, size_t out_sz)
{
	out[0] = '\0';
	if (family == AF_INET)
		inet_ntop(AF_INET, addr, out, (socklen_t)out_sz);
	else if (family == AF_INET6)
		inet_ntop(AF_INET6, addr, out, (socklen_t)out_sz);
	if (!out[0])
		snprintf(out, out_sz, "-");
}

static const char *zaudit_l7_name(uint8_t l7, uint8_t flags)
{
	switch (l7) {
	case ZTE_NPU_AUDIT_L7_DNS:
		return "DNS";
	case ZTE_NPU_AUDIT_L7_HTTP:
		return "HTTP";
	case ZTE_NPU_AUDIT_L7_TLS:
		return "TLS";
	case ZTE_NPU_AUDIT_L7_QUIC:
		return (flags & ZTE_NPU_AUDIT_F_QUIC_V2) ? "QUICv2" : "QUIC";
	default:
		return "L4";
	}
}

static const char *zaudit_l4_name(uint8_t l4)
{
	if (l4 == IPPROTO_TCP)
		return "TCP";
	if (l4 == IPPROTO_UDP)
		return "UDP";
	return "IP";
}

static const char *zaudit_action_name(uint8_t act)
{
	return (act == ZTE_NPU_AUDIT_ACT_SQM_BLOCK) ? "SQM_BLOCK" : "ALLOW";
}

static const char *zaudit_log_level_name(uint8_t level)
{
	switch (level) {
	case ZAUDIT_LOG_NOTICE:
		return "notice";
	case ZAUDIT_LOG_WARN:
		return "warn";
	case ZAUDIT_LOG_ERROR:
		return "error";
	default:
		return "info";
	}
}

static void zaudit_log(uint8_t level, const char *fmt, ...)
{
	char buf[ZAUDIT_LOG_MSG_LEN];
	struct zaudit_log_entry *ent;
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	buf[sizeof(buf) - 1] = '\0';

	ent = &g_logs[g_log_head];
	ent->ts = (uint64_t)time(NULL);
	ent->seq = ++g_log_seq;
	ent->level = level;
	memcpy(ent->msg, buf, sizeof(ent->msg));
	g_log_head = (g_log_head + 1U) % ZAUDIT_MAX_LOGS;
	if (g_log_count < ZAUDIT_MAX_LOGS)
		g_log_count++;

	/* Bounded one-line trace for logread / procd stderr capture */
	fprintf(stderr, "zte-auditd: [%s] %s\n", zaudit_log_level_name(level), buf);
}

static const char *zaudit_rule_field_name(uint8_t field)
{
	switch (field) {
	case ZAUDIT_RF_EXTRA:
		return "extra";
	case ZAUDIT_RF_MAC:
		return "mac";
	case ZAUDIT_RF_IP:
		return "ip";
	case ZAUDIT_RF_PROTO:
		return "proto";
	case ZAUDIT_RF_ACTION:
		return "action";
	case ZAUDIT_RF_L4:
		return "l4";
	case ZAUDIT_RF_PORT:
		return "port";
	default:
		return "host";
	}
}

static const char *zaudit_rule_match_name(uint8_t match)
{
	switch (match) {
	case ZAUDIT_RM_EXACT:
		return "exact";
	case ZAUDIT_RM_SUFFIX:
		return "suffix";
	case ZAUDIT_RM_PREFIX:
		return "prefix";
	default:
		return "contains";
	}
}

static const char *zaudit_rule_severity_name(uint8_t sev)
{
	if (sev == 2U)
		return "alert";
	if (sev == 1U)
		return "warn";
	return "info";
}

static bool zaudit_parse_rule_field(const char *s, uint8_t *out)
{
	static const struct {
		const char *name;
		uint8_t id;
	} map[] = {
		{ "host", ZAUDIT_RF_HOST },
		{ "domain", ZAUDIT_RF_HOST },
		{ "sni", ZAUDIT_RF_HOST },
		{ "extra", ZAUDIT_RF_EXTRA },
		{ "mac", ZAUDIT_RF_MAC },
		{ "ip", ZAUDIT_RF_IP },
		{ "proto", ZAUDIT_RF_PROTO },
		{ "l7", ZAUDIT_RF_PROTO },
		{ "action", ZAUDIT_RF_ACTION },
		{ "l4", ZAUDIT_RF_L4 },
		{ "port", ZAUDIT_RF_PORT },
	};

	if (!s || !*s)
		return false;
	for (size_t i = 0; i < ARRAY_SIZE(map); i++) {
		if (!strcasecmp(s, map[i].name)) {
			*out = map[i].id;
			return true;
		}
	}
	return false;
}

static bool zaudit_parse_rule_match(const char *s, uint8_t *out)
{
	if (!s || !*s || !strcasecmp(s, "contains") ||
	    !strcasecmp(s, "substr") || !strcasecmp(s, "substring")) {
		*out = ZAUDIT_RM_CONTAINS;
		return true;
	}
	if (!strcasecmp(s, "exact") || !strcasecmp(s, "eq")) {
		*out = ZAUDIT_RM_EXACT;
		return true;
	}
	if (!strcasecmp(s, "suffix") || !strcasecmp(s, "endswith")) {
		*out = ZAUDIT_RM_SUFFIX;
		return true;
	}
	if (!strcasecmp(s, "prefix") || !strcasecmp(s, "startswith")) {
		*out = ZAUDIT_RM_PREFIX;
		return true;
	}
	return false;
}

static uint8_t zaudit_parse_rule_severity(const char *s)
{
	if (!s || !*s)
		return 1U;
	if (!strcasecmp(s, "info"))
		return 0U;
	if (!strcasecmp(s, "alert") || !strcasecmp(s, "critical"))
		return 2U;
	return 1U;
}

static bool zaudit_str_match(const char *hay, const char *needle, uint8_t mode)
{
	size_t hlen, nlen;

	if (!needle || !needle[0])
		return true;
	if (!hay || !hay[0])
		return false;
	hlen = strlen(hay);
	nlen = strlen(needle);
	if (mode == ZAUDIT_RM_EXACT)
		return hlen == nlen && !strncasecmp(hay, needle, nlen);
	if (mode == ZAUDIT_RM_PREFIX)
		return hlen >= nlen && !strncasecmp(hay, needle, nlen);
	if (mode == ZAUDIT_RM_SUFFIX)
		return hlen >= nlen &&
		       !strncasecmp(hay + (hlen - nlen), needle, nlen);
	for (size_t i = 0; i + nlen <= hlen; i++) {
		if (!strncasecmp(hay + i, needle, nlen))
			return true;
	}
	return false;
}

static bool zaudit_parse_mac_text(const char *s, uint8_t out[6])
{
	unsigned int m[6];

	if (!s || sscanf(s, "%x:%x:%x:%x:%x:%x",
			 &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
		if (!s || sscanf(s, "%x-%x-%x-%x-%x-%x",
				 &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
			return false;
	}
	for (int i = 0; i < 6; i++) {
		if (m[i] > 0xffU)
			return false;
		out[i] = (uint8_t)m[i];
	}
	return true;
}

static void zaudit_rule_compile(struct zaudit_rule *r)
{
	size_t len;

	r->valid = false;
	r->error[0] = '\0';
	len = strlen(r->value);
	while (len > 0 && isspace((unsigned char)r->value[len - 1]))
		r->value[--len] = '\0';
	if (r->value[0] && isspace((unsigned char)r->value[0])) {
		size_t i = 0;

		while (r->value[i] && isspace((unsigned char)r->value[i]))
			i++;
		memmove(r->value, r->value + i, len - i + 1);
		len -= i;
	}
	if (!r->value[0]) {
		snprintf(r->error, sizeof(r->error), "value 不能为空");
		return;
	}
	if (!r->name[0])
		snprintf(r->name, sizeof(r->name), "规则");
	if (len >= ZAUDIT_RULE_VAL_LEN) {
		snprintf(r->error, sizeof(r->error), "value 过长");
		return;
	}
	if (r->field == ZAUDIT_RF_PORT) {
		char *end = NULL;
		unsigned long pn;

		errno = 0;
		pn = strtoul(r->value, &end, 10);
		if (errno || !end || *end || pn < 1UL || pn > 65535UL) {
			snprintf(r->error, sizeof(r->error),
				 "port 必须是 1-65535");
			return;
		}
		r->port_num = (uint32_t)pn;
		r->match = ZAUDIT_RM_EXACT;
		r->valid = true;
		return;
	}
	if (r->field == ZAUDIT_RF_MAC && r->match == ZAUDIT_RM_EXACT) {
		if (!zaudit_parse_mac_text(r->value, r->mac_bin)) {
			snprintf(r->error, sizeof(r->error),
				 "mac exact 需为 AA:BB:CC:DD:EE:FF");
			return;
		}
		r->has_mac = true;
	}
	if (r->field == ZAUDIT_RF_IP && r->match == ZAUDIT_RM_EXACT) {
		if (inet_pton(AF_INET, r->value, r->ip_bin) == 1) {
			r->has_ip = true;
			r->ip_family = AF_INET;
		} else if (inet_pton(AF_INET6, r->value, r->ip_bin) == 1) {
			r->has_ip = true;
			r->ip_family = AF_INET6;
		} else {
			snprintf(r->error, sizeof(r->error),
				 "ip exact 需为合法 IPv4/IPv6 地址");
			return;
		}
	}
	if (r->field == ZAUDIT_RF_PROTO) {
		if (strcasecmp(r->value, "DNS") && strcasecmp(r->value, "HTTP") &&
		    strcasecmp(r->value, "TLS") && strcasecmp(r->value, "QUIC") &&
		    strcasecmp(r->value, "QUICv2") && strcasecmp(r->value, "L4")) {
			snprintf(r->error, sizeof(r->error),
				 "proto 需为 DNS/HTTP/TLS/QUIC/QUICv2/L4");
			return;
		}
	}
	if (r->field == ZAUDIT_RF_ACTION) {
		if (strcasecmp(r->value, "ALLOW") &&
		    strcasecmp(r->value, "SQM_BLOCK") &&
		    strcasecmp(r->value, "BLOCK")) {
			snprintf(r->error, sizeof(r->error),
				 "action 需为 ALLOW 或 SQM_BLOCK");
			return;
		}
	}
	if (r->field == ZAUDIT_RF_L4) {
		if (strcasecmp(r->value, "TCP") && strcasecmp(r->value, "UDP") &&
		    strcasecmp(r->value, "IP")) {
			snprintf(r->error, sizeof(r->error),
				 "l4 需为 TCP/UDP/IP");
			return;
		}
	}
	r->valid = true;
}

static bool zaudit_rule_match_entry(const struct zaudit_rule *r,
				    const struct zaudit_entry *e,
				    char *target, size_t target_sz)
{
	char mac_s[18], lip_s[64], pip_s[64];
	const char *host = e->host[0] ? e->host : "";

	target[0] = '\0';
	switch (r->field) {
	case ZAUDIT_RF_HOST:
		if (!zaudit_str_match(host, r->value, r->match))
			return false;
		snprintf(target, target_sz, "%s", host);
		return true;
	case ZAUDIT_RF_EXTRA:
		if (!zaudit_str_match(e->extra, r->value, r->match))
			return false;
		snprintf(target, target_sz, "%s", e->extra);
		return true;
	case ZAUDIT_RF_MAC:
		if (r->has_mac) {
			if (memcmp(r->mac_bin, e->mac, 6))
				return false;
			zaudit_fmt_mac(e->mac, mac_s);
			snprintf(target, target_sz, "%s", mac_s);
			return true;
		}
		zaudit_fmt_mac(e->mac, mac_s);
		if (!zaudit_str_match(mac_s, r->value, r->match))
			return false;
		snprintf(target, target_sz, "%s", mac_s);
		return true;
	case ZAUDIT_RF_IP:
		if (r->has_ip) {
			if (e->family == r->ip_family &&
			    !memcmp(e->peer_addr, r->ip_bin,
				    r->ip_family == AF_INET ? 4U : 16U)) {
				zaudit_fmt_ip(e->family, e->peer_addr, pip_s,
					      sizeof(pip_s));
				snprintf(target, target_sz, "%s", pip_s);
				return true;
			}
			if (e->family == r->ip_family &&
			    !memcmp(e->lan_addr, r->ip_bin,
				    r->ip_family == AF_INET ? 4U : 16U)) {
				zaudit_fmt_ip(e->family, e->lan_addr, lip_s,
					      sizeof(lip_s));
				snprintf(target, target_sz, "%s", lip_s);
				return true;
			}
			return false;
		}
		zaudit_fmt_ip(e->family, e->peer_addr, pip_s, sizeof(pip_s));
		zaudit_fmt_ip(e->family, e->lan_addr, lip_s, sizeof(lip_s));
		if (zaudit_str_match(pip_s, r->value, r->match)) {
			snprintf(target, target_sz, "%s", pip_s);
			return true;
		}
		if (zaudit_str_match(lip_s, r->value, r->match)) {
			snprintf(target, target_sz, "%s", lip_s);
			return true;
		}
		return false;
	case ZAUDIT_RF_PROTO: {
		const char *pname = zaudit_l7_name(e->l7proto, e->flags);

		if (!strcasecmp(r->value, "QUIC")) {
			if (e->l7proto != ZTE_NPU_AUDIT_L7_QUIC)
				return false;
		} else if (strcasecmp(pname, r->value)) {
			return false;
		}
		snprintf(target, target_sz, "%s", pname);
		return true;
	}
	case ZAUDIT_RF_ACTION: {
		const char *aname = zaudit_action_name(e->action);

		if (!strcasecmp(r->value, "BLOCK")) {
			if (e->action != ZTE_NPU_AUDIT_ACT_SQM_BLOCK)
				return false;
		} else if (strcasecmp(aname, r->value)) {
			return false;
		}
		snprintf(target, target_sz, "%s", aname);
		return true;
	}
	case ZAUDIT_RF_L4:
		if (strcasecmp(zaudit_l4_name(e->l4proto), r->value))
			return false;
		snprintf(target, target_sz, "%s",
			 zaudit_l4_name(e->l4proto));
		return true;
	case ZAUDIT_RF_PORT:
		if (e->peer_port != r->port_num && e->lan_port != r->port_num)
			return false;
		snprintf(target, target_sz, "port %u",
			 (e->peer_port == r->port_num) ?
			 e->peer_port : e->lan_port);
		return true;
	default:
		return false;
	}
}

static void zaudit_eval_rules(const struct zaudit_entry *e, uint32_t add_hits)
{
	char target[ZTE_NPU_AUDIT_HOST_LEN];
	uint64_t now = (uint64_t)time(NULL);

	if (g_loading_persist || add_hits == 0U)
		return;
	for (uint32_t i = 0; i < g_rule_count; i++) {
		struct zaudit_rule *r = &g_rules[i];
		uint64_t prev_hits;

		if (!r->valid || !r->enabled)
			continue;
		if (!zaudit_rule_match_entry(r, e, target, sizeof(target)))
			continue;
		prev_hits = r->hits;
		r->hits = (UINT64_MAX - r->hits < add_hits) ?
			  UINT64_MAX : (r->hits + add_hits);
		if (e->last_ts >= r->last_ts)
			r->last_ts = e->last_ts;
		memcpy(r->last_mac, e->mac, 6);
		if (target[0])
			snprintf(r->last_target, sizeof(r->last_target),
				 "%s", target);
		else if (e->host[0])
			snprintf(r->last_target, sizeof(r->last_target),
				 "%s", e->host);
		g_rule_hits = (UINT64_MAX - g_rule_hits < add_hits) ?
			      UINT64_MAX : (g_rule_hits + add_hits);
		if (prev_hits == 0U || now >= r->last_log_ts + 60U) {
			char mac_s[18];
			uint8_t lv = (r->severity >= 2U) ? ZAUDIT_LOG_ERROR :
				     (r->severity == 1U ? ZAUDIT_LOG_WARN :
							  ZAUDIT_LOG_INFO);

			zaudit_fmt_mac(e->mac, mac_s);
			zaudit_log(lv,
				   "规则命中 [%s] %s=%s%s%s: %s (%s, ×%u)",
				   r->name, zaudit_rule_field_name(r->field),
				   r->value, target[0] ? " -> " : "",
				   target[0] ? target : (e->host[0] ? e->host : "-"),
				   zaudit_l7_name(e->l7proto, e->flags),
				   mac_s, (unsigned int)add_hits);
			r->last_log_ts = now;
		}
	}
}

/* Incremental /tmp/dhcp.leases (loaded, mtime, size) cache (zero fork) */
static void zaudit_refresh_leases(void)
{
	struct stat st;
	FILE *fp;
	char line[256];

	if (stat(ZAUDIT_DHCP_LEASES, &st) != 0) {
		g_lease_count = 0;
		g_lease_loaded = false;
		return;
	}
	if (g_lease_loaded &&
	    st.st_mtime == g_lease_mtime &&
	    st.st_size == g_lease_size)
		return;

	fp = fopen(ZAUDIT_DHCP_LEASES, "r");
	if (!fp)
		return;

	g_lease_count = 0;
	while (fgets(line, sizeof(line), fp) &&
	       g_lease_count < ZAUDIT_MAX_LEASES) {
		char exp_s[32], mac_s[32], ip_s[64], host_s[64];
		unsigned int m[6];

		if (sscanf(line, "%31s %31s %63s %63s",
			   exp_s, mac_s, ip_s, host_s) != 4)
			continue;
		if (sscanf(mac_s, "%x:%x:%x:%x:%x:%x",
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
			continue;

		struct zaudit_lease *ls = &g_leases[g_lease_count++];

		for (int i = 0; i < 6; i++)
			ls->mac[i] = (uint8_t)m[i];
		ls->ipv4_be = 0;
		inet_pton(AF_INET, ip_s, &ls->ipv4_be);
		if (!strcmp(host_s, "*"))
			ls->hostname[0] = '\0';
		else {
			strncpy(ls->hostname, host_s, sizeof(ls->hostname) - 1);
			ls->hostname[sizeof(ls->hostname) - 1] = '\0';
		}
	}
	fclose(fp);
	g_lease_mtime = st.st_mtime;
	g_lease_size = st.st_size;
	g_lease_loaded = true;
}

static const char *zaudit_lookup_hostname(const uint8_t mac[6],
					  uint8_t family,
					  const uint8_t lan_addr[16],
					  uint8_t mac_backfill[6])
{
	uint32_t ip4 = 0;

	if (family == AF_INET)
		memcpy(&ip4, lan_addr, 4);

	if (!zaudit_mac_is_zero(mac)) {
		for (uint32_t i = 0; i < g_lease_count; i++) {
			if (!memcmp(g_leases[i].mac, mac, 6))
				return g_leases[i].hostname;
		}
	}
	if (ip4 != 0) {
		for (uint32_t i = 0; i < g_lease_count; i++) {
			if (g_leases[i].ipv4_be == ip4) {
				if (mac_backfill && zaudit_mac_is_zero(mac_backfill))
					memcpy(mac_backfill, g_leases[i].mac, 6);
				return g_leases[i].hostname;
			}
		}
	}
	return "";
}

static void zaudit_cfg_defaults(struct zaudit_cfg *c)
{
	memset(c, 0, sizeof(*c));
	c->enabled = false;
	c->log_dns = true;
	c->log_l4 = false;
	c->quic_decrypt = true;
	c->persist = false;
	c->quic_budget_pps = 2000U;
	c->dedup_window_sec = 10U;
	c->max_records = 2048U;
	c->persist_interval_sec = 300U;
}

static void zaudit_load_rule_sec(const struct zc_uci_sec *s, struct zaudit_rule *r)
{
	const char *name, *field, *match, *value, *sev;
	bool bad = false;

	memset(r, 0, sizeof(*r));
	snprintf(r->id, sizeof(r->id), "%s", (s->name && s->name[0]) ? s->name : "rule");
	name = zc_uci_get(s, "name", NULL);
	snprintf(r->name, sizeof(r->name), "%s",
		 (name && name[0]) ? name : r->id);
	r->enabled = zc_uci_get_bool(s, "enabled", true);
	field = zc_uci_get(s, "field", "host");
	if (!zaudit_parse_rule_field(field, &r->field)) {
		r->field = ZAUDIT_RF_HOST;
		snprintf(r->error, sizeof(r->error), "field 无效: %.24s", field ? field : "");
		bad = true;
	}
	match = zc_uci_get(s, "match", "contains");
	if (!zaudit_parse_rule_match(match, &r->match)) {
		r->match = ZAUDIT_RM_CONTAINS;
		if (!bad)
			snprintf(r->error, sizeof(r->error),
				 "match 无效: %.24s", match ? match : "");
		bad = true;
	}
	value = zc_uci_get(s, "value", "");
	snprintf(r->value, sizeof(r->value), "%s", value ? value : "");
	sev = zc_uci_get(s, "severity", "warn");
	r->severity = zaudit_parse_rule_severity(sev);
	if (bad) {
		r->valid = false;
		return;
	}
	zaudit_rule_compile(r);
}

/*
 * Load /etc/config/zte_audit into a temporary snapshot and commit atomically.
 * When keep_on_fail is true (runtime reload), a missing/unparseable file keeps
 * the previous configuration instead of silently disabling the engine.
 */
static bool zaudit_load_uci(bool keep_on_fail)
{
	static struct zaudit_cfg tmp_cfg;
	static struct zaudit_rule tmp_rules[ZAUDIT_MAX_RULES];
	struct zc_uci_doc doc = { 0 };
	const struct zc_uci_sec *sec = NULL;
	uint32_t tmp_count = 0, tmp_invalid = 0;
	bool overflow = false;

	zaudit_cfg_defaults(&tmp_cfg);
	memset(tmp_rules, 0, sizeof(tmp_rules));

	if (zc_uci_load(ZAUDIT_UCI_PATH, &doc) != 0) {
		if (keep_on_fail)
			return false;
		g_cfg = tmp_cfg;
		memset(g_rules, 0, sizeof(g_rules));
		g_rule_count = 0;
		g_rule_invalid = 0;
		g_rule_hits = 0;
		return false;
	}

	sec = zc_uci_find_named(&doc, "audit", "global");
	if (!sec) {
		for (const struct zc_uci_sec *s = doc.secs; s; s = s->next) {
			if (s->type && !strcmp(s->type, "audit")) {
				sec = s;
				break;
			}
		}
	}
	if (sec) {
		tmp_cfg.enabled = zc_uci_get_bool(sec, "enabled", false);
		tmp_cfg.log_dns = zc_uci_get_bool(sec, "log_dns", true);
		tmp_cfg.log_l4 = zc_uci_get_bool(sec, "log_l4", false);
		tmp_cfg.quic_decrypt = zc_uci_get_bool(sec, "quic_decrypt", true);
		tmp_cfg.persist = zc_uci_get_bool(sec, "persist", false);
		tmp_cfg.quic_budget_pps =
			zc_uci_get_u32(sec, "quic_budget_pps", 2000U);
		tmp_cfg.dedup_window_sec =
			zc_uci_get_u32(sec, "dedup_window_sec", 10U);
		tmp_cfg.max_records = zc_uci_get_u32(sec, "max_records", 2048U);
		tmp_cfg.persist_interval_sec =
			zc_uci_get_u32(sec, "persist_interval_sec", 300U);
	}

	for (const struct zc_uci_sec *s = doc.secs; s; s = s->next) {
		if (!s->type || strcmp(s->type, "rule"))
			continue;
		if (tmp_count >= ZAUDIT_MAX_RULES) {
			overflow = true;
			continue;
		}
		zaudit_load_rule_sec(s, &tmp_rules[tmp_count]);
		if (!tmp_rules[tmp_count].valid)
			tmp_invalid++;
		tmp_count++;
	}
	zc_uci_free(&doc);

	/* Preserve hit statistics for rules whose id and match definition did not change */
	for (uint32_t i = 0; i < tmp_count; i++) {
		struct zaudit_rule *nr = &tmp_rules[i];

		if (!nr->valid)
			continue;
		for (uint32_t j = 0; j < g_rule_count; j++) {
			const struct zaudit_rule *old = &g_rules[j];

			if (!old->valid || strcmp(old->id, nr->id) ||
			    old->field != nr->field || old->match != nr->match ||
			    strcmp(old->value, nr->value))
				continue;
			nr->hits = old->hits;
			nr->last_ts = old->last_ts;
			nr->last_log_ts = old->last_log_ts;
			memcpy(nr->last_mac, old->last_mac, sizeof(nr->last_mac));
			memcpy(nr->last_target, old->last_target,
			       sizeof(nr->last_target));
			break;
		}
	}

	if (tmp_cfg.quic_budget_pps == 0U)
		tmp_cfg.quic_budget_pps = 2000U;
	if (tmp_cfg.quic_budget_pps < 100U)
		tmp_cfg.quic_budget_pps = 100U;
	if (tmp_cfg.quic_budget_pps > 20000U)
		tmp_cfg.quic_budget_pps = 20000U;
	if (tmp_cfg.max_records < 128U)
		tmp_cfg.max_records = 128U;
	if (tmp_cfg.max_records > ZAUDIT_MAX_HIST_CAP)
		tmp_cfg.max_records = ZAUDIT_MAX_HIST_CAP;
	if (tmp_cfg.dedup_window_sec > 120U)
		tmp_cfg.dedup_window_sec = 120U;
	if (tmp_cfg.persist_interval_sec < 60U)
		tmp_cfg.persist_interval_sec = 60U;
	if (tmp_cfg.persist_interval_sec > 86400U)
		tmp_cfg.persist_interval_sec = 86400U;

	g_cfg = tmp_cfg;
	memcpy(g_rules, tmp_rules, sizeof(g_rules));
	g_rule_count = tmp_count;
	g_rule_invalid = tmp_invalid;
	g_rule_hits = 0;
	for (uint32_t i = 0; i < g_rule_count; i++) {
		uint64_t h = g_rules[i].hits;

		g_rule_hits = (UINT64_MAX - g_rule_hits < h) ? UINT64_MAX :
			      (g_rule_hits + h);
	}
	if (g_hist_count > g_cfg.max_records)
		g_hist_count = g_cfg.max_records;
	if (overflow)
		zaudit_log(ZAUDIT_LOG_WARN,
			   "规则数量超过上限 %u，多余规则已忽略",
			   (unsigned int)ZAUDIT_MAX_RULES);
	return true;
}

static uint32_t zaudit_build_kflags(const struct zaudit_cfg *cfg)
{
	uint32_t f = 0U;

	if (!cfg->enabled)
		return 0U;
	f |= ZTE_NPU_AUDIT_CFG_F_ENABLED;
	if (cfg->log_dns)
		f |= ZTE_NPU_AUDIT_CFG_F_LOG_DNS;
	if (cfg->log_l4)
		f |= ZTE_NPU_AUDIT_CFG_F_LOG_L4;
	if (cfg->quic_decrypt)
		f |= ZTE_NPU_AUDIT_CFG_F_QUIC_DECRYPT;
	return f;
}

static int zaudit_apply_kernel_cfg(int fd, bool force_disable)
{
	struct zte_npu_audit_op_req req;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_AUDIT_VERSION;
	req.op = ZTE_NPU_AUDIT_OP_SET_CFG;
	req.cfg_flags = force_disable ? 0U : zaudit_build_kflags(&g_cfg);
	req.quic_budget_pps = g_cfg.quic_budget_pps;
	return ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req);
}

static void zaudit_update_client(const struct zaudit_entry *e, uint32_t add_hits)
{
	uint32_t empty_idx = ZAUDIT_MAX_CLIENTS, oldest_idx = 0;
	uint64_t oldest_ts = UINT64_MAX;
	struct zaudit_client *c = NULL;

	if (zaudit_mac_is_zero(e->mac))
		return;

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++) {
		if (g_clients[i].used && !memcmp(g_clients[i].mac, e->mac, 6)) {
			c = &g_clients[i];
			break;
		}
		if (!g_clients[i].used && empty_idx == ZAUDIT_MAX_CLIENTS)
			empty_idx = i;
		if (g_clients[i].used && g_clients[i].last_ts < oldest_ts) {
			oldest_ts = g_clients[i].last_ts;
			oldest_idx = i;
		}
	}
	if (!c) {
		uint32_t idx = (empty_idx < ZAUDIT_MAX_CLIENTS) ? empty_idx : oldest_idx;

		c = &g_clients[idx];
		memset(c, 0, sizeof(*c));
		c->used = true;
		memcpy(c->mac, e->mac, 6);
	}

	c->family = e->family;
	memcpy(c->last_ip, e->lan_addr, 16);
	if (e->last_ts >= c->last_ts)
		c->last_ts = e->last_ts;
	c->total_hits += add_hits;
	if (e->l7proto == ZTE_NPU_AUDIT_L7_DNS)
		c->dns_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_HTTP ||
		 e->l7proto == ZTE_NPU_AUDIT_L7_TLS)
		c->web_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_QUIC)
		c->quic_hits += add_hits;
	if (e->action == ZTE_NPU_AUDIT_ACT_SQM_BLOCK)
		c->block_hits += add_hits;
	if (e->host[0] && e->l7proto != ZTE_NPU_AUDIT_L7_DNS) {
		strncpy(c->top_host, e->host, sizeof(c->top_host) - 1);
		c->top_host[sizeof(c->top_host) - 1] = '\0';
	} else if (e->host[0] && !c->top_host[0]) {
		strncpy(c->top_host, e->host, sizeof(c->top_host) - 1);
		c->top_host[sizeof(c->top_host) - 1] = '\0';
	}
}

static void zaudit_update_domain(const struct zaudit_entry *e, uint32_t add_hits)
{
	uint32_t empty_idx = ZAUDIT_MAX_DOMAINS, lowest_idx = 0;
	uint64_t lowest_score = UINT64_MAX, lowest_ts = UINT64_MAX;
	struct zaudit_domain *d = NULL;

	if (!e->host[0])
		return;

	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++) {
		if (g_domains[i].used && !strcmp(g_domains[i].host, e->host)) {
			d = &g_domains[i];
			break;
		}
		if (!g_domains[i].used && empty_idx == ZAUDIT_MAX_DOMAINS)
			empty_idx = i;
		if (g_domains[i].used &&
		    (g_domains[i].hits < lowest_score ||
		     (g_domains[i].hits == lowest_score &&
		      g_domains[i].last_ts < lowest_ts))) {
			lowest_score = g_domains[i].hits;
			lowest_ts = g_domains[i].last_ts;
			lowest_idx = i;
		}
	}
	if (!d) {
		uint32_t idx = (empty_idx < ZAUDIT_MAX_DOMAINS) ? empty_idx : lowest_idx;

		d = &g_domains[idx];
		memset(d, 0, sizeof(*d));
		d->used = true;
		strncpy(d->host, e->host, sizeof(d->host) - 1);
		d->host[sizeof(d->host) - 1] = '\0';
	}

	d->hits += add_hits;
	if (e->last_ts >= d->last_ts)
		d->last_ts = e->last_ts;
	memcpy(d->last_mac, e->mac, 6);
	if (e->l7proto == ZTE_NPU_AUDIT_L7_DNS)
		d->dns_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_TLS ||
		 e->l7proto == ZTE_NPU_AUDIT_L7_HTTP)
		d->tls_hits += add_hits;
	else if (e->l7proto == ZTE_NPU_AUDIT_L7_QUIC)
		d->quic_hits += add_hits;
	if (e->action == ZTE_NPU_AUDIT_ACT_SQM_BLOCK)
		d->block_hits += add_hits;
}

static void zaudit_ingest_entry(const struct zaudit_entry *in)
{
	uint32_t cap = g_cfg.max_records ?: 2048U;
	uint32_t scan_lim = g_hist_count < 48U ? g_hist_count : 48U;

	if (in->flags & ZTE_NPU_AUDIT_F_ECH)
		g_ech_hits += in->hits;
	if (in->flags & ZTE_NPU_AUDIT_F_PQ_2PKT)
		g_pq_2pkt_hits += in->hits;

	zaudit_eval_rules(in, in->hits);
	zaudit_update_client(in, in->hits);
	zaudit_update_domain(in, in->hits);
	g_dirty = true;

	/* Sliding-window session deduplication (recent 48 records, NTP-jump safe) */
	if (g_cfg.dedup_window_sec > 0U) {
		for (uint32_t s = 0; s < scan_lim; s++) {
			uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
				       ZAUDIT_MAX_HIST_CAP;
			struct zaudit_entry *cur = &g_hist[idx];
			uint64_t dt = (in->last_ts >= cur->last_ts) ?
				      (in->last_ts - cur->last_ts) :
				      (cur->last_ts - in->last_ts);

			if (dt > g_cfg.dedup_window_sec)
				break;
			if (cur->l7proto == in->l7proto &&
			    cur->action == in->action &&
			    cur->peer_port == in->peer_port &&
			    !memcmp(cur->mac, in->mac, 6) &&
			    ((in->host[0] && !strcmp(cur->host, in->host)) ||
			     (!in->host[0] && !cur->host[0] &&
			      cur->family == in->family &&
			      !memcmp(cur->peer_addr, in->peer_addr, 16)))) {
				cur->hits = (UINT32_MAX - cur->hits < in->hits) ?
					    UINT32_MAX : (cur->hits + in->hits);
				if (in->last_ts > cur->last_ts)
					cur->last_ts = in->last_ts;
				cur->flags |= in->flags;
				if (!cur->app_id && in->app_id) {
					cur->app_id = in->app_id;
					cur->cat_id = in->cat_id;
				}
				g_dedup_merged += in->hits;
				return;
			}
		}
	}

	g_hist[g_hist_head] = *in;
	g_hist_head = (g_hist_head + 1U) % ZAUDIT_MAX_HIST_CAP;
	if (g_hist_count < cap)
		g_hist_count++;
}

static void zaudit_ingest_krec(const struct zte_npu_audit_rec *kr)
{
	struct zaudit_entry e;

	memset(&e, 0, sizeof(e));
	e.first_ts = kr->ts_sec ? kr->ts_sec : (uint64_t)time(NULL);
	e.last_ts = e.first_ts;
	e.hits = 1U;
	memcpy(e.mac, kr->mac, 6);
	e.family = kr->family;
	e.l4proto = kr->l4proto;
	e.l7proto = kr->l7proto;
	e.action = kr->action;
	e.flags = kr->flags;
	e.cat_id = kr->sqm_cat_id;
	e.lan_port = kr->lan_port;
	e.peer_port = kr->peer_port;
	e.app_id = kr->sqm_app_id;
	e.aux_u16 = kr->aux_u16;
	memcpy(e.lan_addr, kr->lan_addr, 16);
	memcpy(e.peer_addr, kr->peer_addr, 16);
	memcpy(e.host, kr->host, sizeof(e.host) - 1);
	e.host[sizeof(e.host) - 1] = '\0';
	memcpy(e.extra, kr->extra, sizeof(e.extra) - 1);
	e.extra[sizeof(e.extra) - 1] = '\0';

	if (zaudit_mac_is_zero(e.mac)) {
		zaudit_refresh_leases();
		zaudit_lookup_hostname(e.mac, e.family, e.lan_addr, e.mac);
	}
	zaudit_ingest_entry(&e);
}

static void zaudit_drain_kernel(int fd)
{
	struct zte_npu_audit_rec batch[ZTE_NPU_AUDIT_MAX_DRAIN];
	struct zte_npu_audit_op_req req;
	static uint64_t last_err_log;

	if (fd < 0)
		return;
	zaudit_refresh_leases();

	for (int round = 0; round < 32; round++) {
		memset(&req, 0, sizeof(req));
		req.version = ZTE_NPU_AUDIT_VERSION;
		req.op = ZTE_NPU_AUDIT_OP_DRAIN;
		req.cursor_seq = g_cursor_seq;
		req.max_recs = ZTE_NPU_AUDIT_MAX_DRAIN;
		req.recs_ptr = (uint64_t)(uintptr_t)batch;

		if (ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req) != 0) {
			int e = errno;
			uint64_t now = (uint64_t)time(NULL);

			g_drain_errors++;
			if (now >= last_err_log + 60U) {
				zaudit_log(ZAUDIT_LOG_ERROR,
					   "内核审计环读取失败: %s (累计 %llu 次)",
					   strerror(e),
					   (unsigned long long)g_drain_errors);
				last_err_log = now;
			}
			break;
		}
		g_cursor_seq = req.cursor_seq;
		for (uint32_t i = 0; i < req.out_recs; i++)
			zaudit_ingest_krec(&batch[i]);
		if (req.out_recs < ZTE_NPU_AUDIT_MAX_DRAIN ||
		    req.cursor_seq >= req.write_seq)
			break;
	}
	g_last_drain_ts = (uint64_t)time(NULL);
}

/*
 * UBIFS power-cut-safe atomic snapshot (Issue #199 + Issue #50 <=96 KiB cap),
 * streamed in 2.6 KiB micro-stack chunks (0 heap allocation, <3 KiB stack).
 */
static void zaudit_persist_error(const char *stage, int err)
{
	g_persist_errors++;
	zaudit_log(ZAUDIT_LOG_ERROR, "持久化快照%s失败: %s", stage,
		   err ? strerror(err) : "I/O 错误");
}

static bool zaudit_rule_stats_save(void)
{
	struct zaudit_rule_stat_disk recs[ZAUDIT_MAX_RULES];
	struct zaudit_rule_stats_hdr hdr;
	uint32_t count = 0, crc_state = 0xffffffffU;
	int fd, dir_fd;

	memset(recs, 0, sizeof(recs));
	for (uint32_t i = 0; i < g_rule_count; i++) {
		const struct zaudit_rule *r = &g_rules[i];
		struct zaudit_rule_stat_disk *d;

		if (!r->valid)
			continue;
		d = &recs[count++];
		snprintf(d->id, sizeof(d->id), "%.*s",
			 (int)sizeof(d->id) - 1, r->id);
		d->hits = r->hits;
		d->last_ts = r->last_ts;
		memcpy(d->last_mac, r->last_mac, sizeof(d->last_mac));
		snprintf(d->last_target, sizeof(d->last_target), "%.*s",
			 (int)sizeof(d->last_target) - 1, r->last_target);
	}
	if (count)
		crc_state = zaudit_crc32_update(crc_state, recs,
						(size_t)count * sizeof(recs[0]));
	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = ZAUDIT_RULE_STATS_MAGIC;
	hdr.version = ZAUDIT_RULE_STATS_VERSION;
	hdr.count = count;
	hdr.crc32 = count ? ~crc_state : 0U;
	hdr.saved_ts = (uint64_t)time(NULL);

	fd = open(ZAUDIT_RULE_STATS_TMP,
		  O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		zaudit_persist_error("打开规则统计临时文件", errno);
		return false;
	}
	if (!zaudit_write_full(fd, &hdr, sizeof(hdr)) ||
	    (count && !zaudit_write_full(fd, recs,
					 (size_t)count * sizeof(recs[0])))) {
		int e = errno ? errno : EIO;

		close(fd);
		unlink(ZAUDIT_RULE_STATS_TMP);
		zaudit_persist_error("写入规则统计", e);
		return false;
	}
	if (fsync(fd) != 0) {
		int e = errno;

		close(fd);
		unlink(ZAUDIT_RULE_STATS_TMP);
		zaudit_persist_error("规则统计 fsync", e);
		return false;
	}
	close(fd);
	if (rename(ZAUDIT_RULE_STATS_TMP, ZAUDIT_RULE_STATS_FILE) != 0) {
		int e = errno;

		unlink(ZAUDIT_RULE_STATS_TMP);
		zaudit_persist_error("替换规则统计", e);
		return false;
	}
	dir_fd = open(ZAUDIT_PERSIST_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd >= 0) {
		(void)fsync(dir_fd);
		close(dir_fd);
	}
	return true;
}

static void zaudit_rule_stats_load(void)
{
	struct zaudit_rule_stat_disk recs[ZAUDIT_MAX_RULES];
	struct zaudit_rule_stats_hdr hdr;
	struct stat st;
	size_t body_bytes;
	uint32_t crc_state = 0xffffffffU, restored = 0;
	int fd;

	if (!g_cfg.persist)
		return;
	if (stat(ZAUDIT_RULE_STATS_FILE, &st) != 0)
		return;
	if (st.st_size < (off_t)sizeof(hdr) ||
	    st.st_size > (off_t)(sizeof(hdr) + sizeof(recs))) {
		zaudit_log(ZAUDIT_LOG_WARN, "忽略损坏的规则统计快照: 大小异常");
		return;
	}
	fd = open(ZAUDIT_RULE_STATS_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	if (!zaudit_read_full(fd, &hdr, sizeof(hdr)) ||
	    hdr.magic != ZAUDIT_RULE_STATS_MAGIC ||
	    hdr.version != ZAUDIT_RULE_STATS_VERSION ||
	    hdr.count > ZAUDIT_MAX_RULES) {
		close(fd);
		zaudit_log(ZAUDIT_LOG_WARN, "忽略规则统计快照: 文件头不匹配");
		return;
	}
	body_bytes = (size_t)hdr.count * sizeof(recs[0]);
	if ((off_t)(sizeof(hdr) + body_bytes) != st.st_size) {
		close(fd);
		zaudit_log(ZAUDIT_LOG_WARN, "忽略规则统计快照: 长度不一致");
		return;
	}
	if (hdr.count) {
		if (!zaudit_read_full(fd, recs, body_bytes)) {
			close(fd);
			zaudit_log(ZAUDIT_LOG_WARN, "读取规则统计快照失败");
			return;
		}
		crc_state = zaudit_crc32_update(crc_state, recs, body_bytes);
		if (~crc_state != hdr.crc32) {
			close(fd);
			zaudit_log(ZAUDIT_LOG_WARN,
				   "规则统计快照 CRC 校验失败，已忽略");
			return;
		}
	}
	close(fd);

	for (uint32_t k = 0; k < hdr.count; k++) {
		struct zaudit_rule_stat_disk *d = &recs[k];

		d->id[sizeof(d->id) - 1] = '\0';
		d->last_target[sizeof(d->last_target) - 1] = '\0';
		for (uint32_t i = 0; i < g_rule_count; i++) {
			struct zaudit_rule *r = &g_rules[i];

			if (!r->valid || strcmp(r->id, d->id))
				continue;
			r->hits = d->hits;
			r->last_ts = d->last_ts;
			memcpy(r->last_mac, d->last_mac, sizeof(r->last_mac));
			memcpy(r->last_target, d->last_target,
			       sizeof(r->last_target));
			restored++;
			break;
		}
	}
	g_rule_hits = 0;
	for (uint32_t i = 0; i < g_rule_count; i++) {
		uint64_t h = g_rules[i].hits;

		g_rule_hits = (UINT64_MAX - g_rule_hits < h) ? UINT64_MAX :
			      (g_rule_hits + h);
	}
	if (restored)
		zaudit_log(ZAUDIT_LOG_NOTICE,
			   "已从规则统计快照恢复 %u 条规则命中数据",
			   (unsigned int)restored);
}

static void zaudit_persist_save(void)
{
	struct zaudit_entry chunk[ZAUDIT_PERSIST_CHUNK];
	struct zaudit_zba_hdr hdr;
	uint32_t to_save, start_off, crc_state = 0xffffffffU;
	int fd, dir_fd;

	if (!g_cfg.persist || !g_dirty)
		return;

	if (mkdir(ZAUDIT_PERSIST_DIR, 0700) != 0 && errno != EEXIST) {
		zaudit_persist_error("创建目录", errno);
		return;
	}

	to_save = g_hist_count;
	if (to_save > ZAUDIT_PERSIST_MAX_RECS)
		to_save = ZAUDIT_PERSIST_MAX_RECS;
	if (sizeof(hdr) + (size_t)to_save * sizeof(chunk[0]) >
	    ZAUDIT_PERSIST_MAX_BYTES)
		to_save = (uint32_t)((ZAUDIT_PERSIST_MAX_BYTES - sizeof(hdr)) /
				     sizeof(chunk[0]));

	start_off = to_save;
	for (uint32_t i = 0; i < to_save; i++) {
		uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - start_off + i) %
			       ZAUDIT_MAX_HIST_CAP;

		crc_state = zaudit_crc32_update(crc_state, &g_hist[idx],
						sizeof(g_hist[idx]));
	}

	memset(&hdr, 0, sizeof(hdr));
	hdr.magic = ZAUDIT_MAGIC;
	hdr.version = ZAUDIT_FMT_VERSION;
	hdr.count = to_save;
	hdr.crc32 = to_save ? ~crc_state : 0U;
	hdr.saved_ts = (uint64_t)time(NULL);
	hdr.dedup_merged = g_dedup_merged;

	fd = open(ZAUDIT_PERSIST_TMP, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		zaudit_persist_error("打开临时文件", errno);
		return;
	}

	if (!zaudit_write_full(fd, &hdr, sizeof(hdr))) {
		int e = errno ? errno : EIO;

		close(fd);
		unlink(ZAUDIT_PERSIST_TMP);
		zaudit_persist_error("写入文件头", e);
		return;
	}

	for (uint32_t base = 0; base < to_save; base += ZAUDIT_PERSIST_CHUNK) {
		uint32_t n = to_save - base;

		if (n > ZAUDIT_PERSIST_CHUNK)
			n = ZAUDIT_PERSIST_CHUNK;
		for (uint32_t k = 0; k < n; k++) {
			uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP -
					start_off + base + k) %
				       ZAUDIT_MAX_HIST_CAP;

			chunk[k] = g_hist[idx];
		}
		if (!zaudit_write_full(fd, chunk, (size_t)n * sizeof(chunk[0]))) {
			int e = errno ? errno : EIO;

			close(fd);
			unlink(ZAUDIT_PERSIST_TMP);
			zaudit_persist_error("写入记录", e);
			return;
		}
	}

	if (fsync(fd) != 0) {
		int e = errno;

		close(fd);
		unlink(ZAUDIT_PERSIST_TMP);
		zaudit_persist_error("fsync", e);
		return;
	}
	close(fd);

	if (rename(ZAUDIT_PERSIST_TMP, ZAUDIT_PERSIST_FILE) != 0) {
		int e = errno;

		unlink(ZAUDIT_PERSIST_TMP);
		zaudit_persist_error("替换快照", e);
		return;
	}

	dir_fd = open(ZAUDIT_PERSIST_DIR, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd >= 0) {
		(void)fsync(dir_fd);
		close(dir_fd);
	}
	if (!zaudit_rule_stats_save())
		return;
	g_persist_saved_ts = (uint64_t)time(NULL);
	g_dirty = false;
}

static void zaudit_persist_load(void)
{
	struct zaudit_entry chunk[ZAUDIT_PERSIST_CHUNK];
	struct stat st;
	struct zaudit_zba_hdr hdr;
	size_t body_bytes;
	int fd;

	g_persist_loaded = false;
	if (!g_cfg.persist)
		return;
	if (stat(ZAUDIT_PERSIST_FILE, &st) != 0)
		return;
	if (st.st_size < (off_t)sizeof(hdr) ||
	    st.st_size > (off_t)ZAUDIT_PERSIST_MAX_BYTES) {
		zaudit_log(ZAUDIT_LOG_WARN,
			   "忽略损坏的持久化快照: 文件大小 %lld 超出范围",
			   (long long)st.st_size);
		return;
	}

	fd = open(ZAUDIT_PERSIST_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		zaudit_log(ZAUDIT_LOG_WARN, "无法读取持久化快照: %s",
			   strerror(errno));
		return;
	}
	if (!zaudit_read_full(fd, &hdr, sizeof(hdr)) ||
	    hdr.magic != ZAUDIT_MAGIC ||
	    hdr.version != ZAUDIT_FMT_VERSION ||
	    hdr.count > ZAUDIT_PERSIST_MAX_RECS) {
		close(fd);
		zaudit_log(ZAUDIT_LOG_WARN,
			   "忽略持久化快照: 文件头或版本不匹配");
		return;
	}

	body_bytes = (size_t)hdr.count * sizeof(chunk[0]);
	if ((off_t)(sizeof(hdr) + body_bytes) != st.st_size) {
		close(fd);
		zaudit_log(ZAUDIT_LOG_WARN,
			   "忽略持久化快照: 记录长度与文件大小不一致");
		return;
	}

	if (hdr.count > 0U) {
		uint32_t crc_state = 0xffffffffU;
		uint32_t saved_dedup = g_cfg.dedup_window_sec;
		uint64_t loaded_events = 0;

		/* Pass 1: verify full IEEE CRC32 before mutating in-memory tables */
		for (uint32_t base = 0; base < hdr.count; base += ZAUDIT_PERSIST_CHUNK) {
			uint32_t n = hdr.count - base;

			if (n > ZAUDIT_PERSIST_CHUNK)
				n = ZAUDIT_PERSIST_CHUNK;
			if (!zaudit_read_full(fd, chunk, (size_t)n * sizeof(chunk[0]))) {
				close(fd);
				zaudit_log(ZAUDIT_LOG_WARN,
					   "读取持久化快照失败，已放弃载入");
				return;
			}
			crc_state = zaudit_crc32_update(crc_state, chunk,
							(size_t)n * sizeof(chunk[0]));
		}
		if (~crc_state != hdr.crc32 ||
		    lseek(fd, (off_t)sizeof(hdr), SEEK_SET) != (off_t)sizeof(hdr)) {
			close(fd);
			zaudit_log(ZAUDIT_LOG_WARN,
				   "持久化快照 CRC 校验失败，已忽略");
			return;
		}

		/* Pass 2: stream validated entries into bounded static ring */
		g_cfg.dedup_window_sec = 0U;
		g_loading_persist = true;
		for (uint32_t base = 0; base < hdr.count; base += ZAUDIT_PERSIST_CHUNK) {
			uint32_t n = hdr.count - base;

			if (n > ZAUDIT_PERSIST_CHUNK)
				n = ZAUDIT_PERSIST_CHUNK;
			if (!zaudit_read_full(fd, chunk, (size_t)n * sizeof(chunk[0])))
				break;
			for (uint32_t k = 0; k < n; k++) {
				chunk[k].host[sizeof(chunk[k].host) - 1] = '\0';
				chunk[k].extra[sizeof(chunk[k].extra) - 1] = '\0';
				if (!chunk[k].hits)
					chunk[k].hits = 1U;
				loaded_events += chunk[k].hits;
				zaudit_ingest_entry(&chunk[k]);
			}
		}
		g_loading_persist = false;
		g_cfg.dedup_window_sec = saved_dedup;
		g_persisted_events = loaded_events;
		g_persist_loaded = true;
		zaudit_log(ZAUDIT_LOG_NOTICE,
			   "已从持久化快照恢复 %u 条聚合记录 (%llu 事件)",
			   (unsigned int)hdr.count,
			   (unsigned long long)loaded_events);
	}
	close(fd);
	g_dedup_merged = hdr.dedup_merged;
	g_persist_saved_ts = hdr.saved_ts;
	g_dirty = false;
}

static void zaudit_persist_timer_cb(struct uloop_timeout *t)
{
	zaudit_persist_save();
	if (g_cfg.enabled && g_cfg.persist)
		uloop_timeout_set(t, (int)(g_cfg.persist_interval_sec * 1000U));
}

static void zaudit_ctl_fd_cb(struct uloop_fd *u, unsigned int events)
{
	if (events & ULOOP_READ)
		zaudit_drain_kernel(u->fd);
}

/* --- Case-insensitive substring matcher --- */
static bool zaudit_icontains(const char *hay, const char *needle)
{
	size_t nlen;

	if (!needle || !needle[0])
		return true;
	if (!hay || !hay[0])
		return false;
	nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		if (strncasecmp(p, needle, nlen) == 0)
			return true;
	}
	return false;
}

/* --- ubus RPC Handlers ("zte.audit") --- */

enum {
	LIST_LIMIT,
	LIST_OFFSET,
	LIST_MAC,
	LIST_PROTO,
	LIST_ACTION,
	LIST_QUERY,
	LIST_SINCE,
	LIST_UNTIL,
	LIST_SORT,
	__LIST_MAX,
};

static const struct blobmsg_policy g_list_policy[__LIST_MAX] = {
	[LIST_LIMIT]  = { .name = "limit",  .type = BLOBMSG_TYPE_INT32 },
	[LIST_OFFSET] = { .name = "offset", .type = BLOBMSG_TYPE_INT32 },
	[LIST_MAC]    = { .name = "mac",    .type = BLOBMSG_TYPE_STRING },
	[LIST_PROTO]  = { .name = "proto",  .type = BLOBMSG_TYPE_STRING },
	[LIST_ACTION] = { .name = "action", .type = BLOBMSG_TYPE_STRING },
	[LIST_QUERY]  = { .name = "q",      .type = BLOBMSG_TYPE_STRING },
	[LIST_SINCE]  = { .name = "since",  .type = BLOBMSG_TYPE_INT32 },
	[LIST_UNTIL]  = { .name = "until",  .type = BLOBMSG_TYPE_INT32 },
	[LIST_SORT]   = { .name = "sort",   .type = BLOBMSG_TYPE_STRING },
};

static uint64_t zaudit_kdelta(uint64_t cur, uint64_t base)
{
	return (base && cur >= base) ? (cur - base) : cur;
}

static int zaudit_ubus_status(struct ubus_context *ctx,
			      struct ubus_object *obj,
			      struct ubus_request_data *req,
			      const char *method,
			      struct blob_attr *msg)
{
	struct zte_npu_audit_op_req kst;
	struct zaudit_kbase kb;
	uint32_t active_clients = 0, unique_domains = 0, rules_enabled = 0;
	uint64_t now = (uint64_t)time(NULL);

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	memset(&kst, 0, sizeof(kst));
	kst.version = ZTE_NPU_AUDIT_VERSION;
	kst.op = ZTE_NPU_AUDIT_OP_GET_STATUS;
	if (g_ctl_ufd.fd >= 0)
		(void)ioctl(g_ctl_ufd.fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &kst);
	memset(&kb, 0, sizeof(kb));
	if (g_persist_loaded)
		kb = g_kbase;

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++)
		if (g_clients[i].used)
			active_clients++;
	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++)
		if (g_domains[i].used)
			unique_domains++;
	for (uint32_t i = 0; i < g_rule_count; i++)
		if (g_rules[i].valid && g_rules[i].enabled)
			rules_enabled++;

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "running", g_cfg.enabled ? 1 : 0);
	blobmsg_add_u8(&g_bb, "enabled", g_cfg.enabled ? 1 : 0);
	blobmsg_add_u8(&g_bb, "log_dns", g_cfg.log_dns ? 1 : 0);
	blobmsg_add_u8(&g_bb, "log_l4", g_cfg.log_l4 ? 1 : 0);
	blobmsg_add_u8(&g_bb, "quic_decrypt", g_cfg.quic_decrypt ? 1 : 0);
	blobmsg_add_u8(&g_bb, "persist", g_cfg.persist ? 1 : 0);
	blobmsg_add_u8(&g_bb, "selftest_ok", kst.selftest_ok ? 1 : 0);
	blobmsg_add_u8(&g_bb, "persist_loaded", g_persist_loaded ? 1 : 0);
	blobmsg_add_u32(&g_bb, "quic_budget_pps", g_cfg.quic_budget_pps);
	blobmsg_add_u32(&g_bb, "dedup_window_sec", g_cfg.dedup_window_sec);
	blobmsg_add_u32(&g_bb, "max_records", g_cfg.max_records);
	blobmsg_add_u32(&g_bb, "persist_interval_sec",
			g_cfg.persist_interval_sec);
	blobmsg_add_u32(&g_bb, "stored_records", g_hist_count);
	blobmsg_add_u32(&g_bb, "active_clients", active_clients);
	blobmsg_add_u32(&g_bb, "unique_domains", unique_domains);
	blobmsg_add_u32(&g_bb, "hw_zcam_flows", kst.hw_zcam_flows);
	blobmsg_add_u32(&g_bb, "hw_ddr_flows", kst.hw_ddr_flows);
	blobmsg_add_u32(&g_bb, "ring_capacity", kst.ring_capacity);
	blobmsg_add_u64(&g_bb, "total_events",
			g_persisted_events +
			zaudit_kdelta(kst.total_events, kb.total_events));
	blobmsg_add_u64(&g_bb, "dedup_merged", g_dedup_merged);
	blobmsg_add_u64(&g_bb, "dns_hits", zaudit_kdelta(kst.dns_hits, kb.dns_hits));
	blobmsg_add_u64(&g_bb, "http_hits", zaudit_kdelta(kst.http_hits, kb.http_hits));
	blobmsg_add_u64(&g_bb, "tls_hits", zaudit_kdelta(kst.tls_hits, kb.tls_hits));
	blobmsg_add_u64(&g_bb, "quic_hits", zaudit_kdelta(kst.quic_hits, kb.quic_hits));
	blobmsg_add_u64(&g_bb, "ech_hits", g_ech_hits);
	blobmsg_add_u64(&g_bb, "pq_2pkt_hits", g_pq_2pkt_hits);
	blobmsg_add_u64(&g_bb, "quic_budget_skips",
			zaudit_kdelta(kst.quic_budget_skips, kb.quic_budget_skips));
	blobmsg_add_u64(&g_bb, "sqm_block_hits",
			zaudit_kdelta(kst.sqm_block_hits, kb.sqm_block_hits));
	blobmsg_add_u64(&g_bb, "dropped_ring", kst.dropped_ring);
	blobmsg_add_u32(&g_bb, "rules_total", g_rule_count);
	blobmsg_add_u32(&g_bb, "rules_enabled", rules_enabled);
	blobmsg_add_u32(&g_bb, "rules_invalid", g_rule_invalid);
	blobmsg_add_u64(&g_bb, "rule_alerts", g_rule_hits);
	blobmsg_add_u64(&g_bb, "persist_saved_ts", g_persist_saved_ts);
	blobmsg_add_u64(&g_bb, "persist_errors", g_persist_errors);
	blobmsg_add_u64(&g_bb, "drain_errors", g_drain_errors);
	blobmsg_add_u64(&g_bb, "last_drain_ts", g_last_drain_ts);
	blobmsg_add_u64(&g_bb, "last_reload_ts", g_last_reload_ts);
	blobmsg_add_u32(&g_bb, "log_entries", g_log_count);
	blobmsg_add_u32(&g_bb, "uptime_sec",
			(now >= g_start_ts) ? (uint32_t)(now - g_start_ts) : 0U);

	return ubus_send_reply(ctx, req, g_bb.head);
}

enum zaudit_list_sort {
	ZAUDIT_LS_NATURAL = 0,
	ZAUDIT_LS_TIME_DESC,
	ZAUDIT_LS_TIME_ASC,
	ZAUDIT_LS_HITS_DESC,
	ZAUDIT_LS_HITS_ASC,
};

static uint16_t g_list_idx[ZAUDIT_MAX_HIST_CAP];
static uint8_t g_list_sort;

static int zaudit_cmp_list_idx(const void *a, const void *b)
{
	uint32_t ia = *(const uint16_t *)a;
	uint32_t ib = *(const uint16_t *)b;
	const struct zaudit_entry *ea = &g_hist[ia];
	const struct zaudit_entry *eb = &g_hist[ib];

	switch (g_list_sort) {
	case ZAUDIT_LS_TIME_ASC:
		if (ea->last_ts != eb->last_ts)
			return (ea->last_ts > eb->last_ts) ? 1 : -1;
		break;
	case ZAUDIT_LS_TIME_DESC:
		if (ea->last_ts != eb->last_ts)
			return (ea->last_ts < eb->last_ts) ? 1 : -1;
		break;
	case ZAUDIT_LS_HITS_DESC:
		if (ea->hits != eb->hits)
			return (ea->hits < eb->hits) ? 1 : -1;
		if (ea->last_ts != eb->last_ts)
			return (ea->last_ts < eb->last_ts) ? 1 : -1;
		break;
	case ZAUDIT_LS_HITS_ASC:
		if (ea->hits != eb->hits)
			return (ea->hits > eb->hits) ? 1 : -1;
		if (ea->last_ts != eb->last_ts)
			return (ea->last_ts < eb->last_ts) ? 1 : -1;
		break;
	default:
		break;
	}
	return (ia < ib) ? -1 : ((ia > ib) ? 1 : 0);
}

static int zaudit_ubus_list(struct ubus_context *ctx,
			    struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__LIST_MAX];
	uint32_t limit = 100U, offset = 0U, matched = 0U, emitted = 0U;
	const char *f_mac = NULL, *f_proto = NULL, *f_act = NULL, *f_q = NULL;
	const char *f_sort = NULL;
	uint64_t since_ts = 0, until_ts = 0;
	uint8_t sort_mode = ZAUDIT_LS_NATURAL;
	void *arr;

	(void)obj;
	(void)method;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_refresh_leases();

	memset(tb, 0, sizeof(tb));
	if (msg && blob_len(msg) > 0)
		blobmsg_parse(g_list_policy, __LIST_MAX, tb,
			      blob_data(msg), blob_len(msg));
	if (tb[LIST_LIMIT]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_LIMIT]);

		limit = (v < 1) ? 1U : ((v > 200) ? 200U : (uint32_t)v);
	}
	if (tb[LIST_OFFSET]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_OFFSET]);

		offset = (v < 0) ? 0U : (uint32_t)v;
	}
	if (tb[LIST_SINCE]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_SINCE]);

		if (v > 0)
			since_ts = (uint64_t)v;
	}
	if (tb[LIST_UNTIL]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LIST_UNTIL]);

		if (v > 0)
			until_ts = (uint64_t)v;
	}
	if (tb[LIST_MAC])
		f_mac = blobmsg_get_string(tb[LIST_MAC]);
	if (tb[LIST_PROTO])
		f_proto = blobmsg_get_string(tb[LIST_PROTO]);
	if (tb[LIST_ACTION])
		f_act = blobmsg_get_string(tb[LIST_ACTION]);
	if (tb[LIST_QUERY])
		f_q = blobmsg_get_string(tb[LIST_QUERY]);
	if (tb[LIST_SORT])
		f_sort = blobmsg_get_string(tb[LIST_SORT]);
	if (f_sort && f_sort[0]) {
		if (!strcasecmp(f_sort, "time_desc"))
			sort_mode = ZAUDIT_LS_TIME_DESC;
		else if (!strcasecmp(f_sort, "time_asc"))
			sort_mode = ZAUDIT_LS_TIME_ASC;
		else if (!strcasecmp(f_sort, "hits_desc"))
			sort_mode = ZAUDIT_LS_HITS_DESC;
		else if (!strcasecmp(f_sort, "hits_asc"))
			sort_mode = ZAUDIT_LS_HITS_ASC;
	}

	for (uint32_t s = 0; s < g_hist_count; s++) {
		uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
			       ZAUDIT_MAX_HIST_CAP;
		const struct zaudit_entry *e = &g_hist[idx];
		char mac_s[18], lip_s[64], pip_s[64];
		const char *pname = zaudit_l7_name(e->l7proto, e->flags);
		const char *aname = zaudit_action_name(e->action);
		const char *hname;

		if (since_ts && e->last_ts < since_ts)
			continue;
		if (until_ts && e->last_ts > until_ts)
			continue;
		zaudit_fmt_mac(e->mac, mac_s);
		if (f_mac && f_mac[0] && strcasecmp(mac_s, f_mac) != 0)
			continue;
		if (f_proto && f_proto[0]) {
			if (!strcasecmp(f_proto, "QUIC")) {
				if (e->l7proto != ZTE_NPU_AUDIT_L7_QUIC)
					continue;
			} else if (strcasecmp(pname, f_proto) != 0) {
				continue;
			}
		}
		if (f_act && f_act[0] && strcasecmp(aname, f_act) != 0)
			continue;

		zaudit_fmt_ip(e->family, e->lan_addr, lip_s, sizeof(lip_s));
		zaudit_fmt_ip(e->family, e->peer_addr, pip_s, sizeof(pip_s));
		hname = zaudit_lookup_hostname(e->mac, e->family,
					       e->lan_addr, NULL);

		if (f_q && f_q[0]) {
			if (!zaudit_icontains(e->host, f_q) &&
			    !zaudit_icontains(e->extra, f_q) &&
			    !zaudit_icontains(hname, f_q) &&
			    !zaudit_icontains(mac_s, f_q) &&
			    !zaudit_icontains(lip_s, f_q) &&
			    !zaudit_icontains(pip_s, f_q))
				continue;
		}
		g_list_idx[matched++] = (uint16_t)idx;
	}

	if (sort_mode != ZAUDIT_LS_NATURAL && matched > 1U) {
		g_list_sort = sort_mode;
		qsort(g_list_idx, matched, sizeof(g_list_idx[0]),
		      zaudit_cmp_list_idx);
	}

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "records");
	uint32_t start = (offset < matched) ? offset : matched;
	uint32_t end = start + limit;

	if (end > matched)
		end = matched;
	for (uint32_t pos = start; pos < end; pos++) {
		const struct zaudit_entry *e = &g_hist[g_list_idx[pos]];
		char mac_s[18], lip_s[64], pip_s[64];
		const char *pname = zaudit_l7_name(e->l7proto, e->flags);
		const char *aname = zaudit_action_name(e->action);
		const char *hname;
		void *item;

		zaudit_fmt_mac(e->mac, mac_s);
		zaudit_fmt_ip(e->family, e->lan_addr, lip_s, sizeof(lip_s));
		zaudit_fmt_ip(e->family, e->peer_addr, pip_s, sizeof(pip_s));
		hname = zaudit_lookup_hostname(e->mac, e->family,
					       e->lan_addr, NULL);

		item = blobmsg_open_table(&g_bb, NULL);
		blobmsg_add_u64(&g_bb, "ts", e->last_ts);
		blobmsg_add_u64(&g_bb, "first_ts", e->first_ts);
		blobmsg_add_u32(&g_bb, "hits", e->hits);
		blobmsg_add_string(&g_bb, "mac",
				   zaudit_mac_is_zero(e->mac) ? "-" : mac_s);
		blobmsg_add_string(&g_bb, "hostname", hname);
		blobmsg_add_string(&g_bb, "lan_ip", lip_s);
		blobmsg_add_u32(&g_bb, "lan_port", e->lan_port);
		blobmsg_add_string(&g_bb, "peer_ip", pip_s);
		blobmsg_add_u32(&g_bb, "peer_port", e->peer_port);
		blobmsg_add_string(&g_bb, "l4", zaudit_l4_name(e->l4proto));
		blobmsg_add_string(&g_bb, "proto", pname);
		blobmsg_add_string(&g_bb, "action", aname);
		blobmsg_add_string(&g_bb, "host", e->host);
		blobmsg_add_string(&g_bb, "extra", e->extra);
		blobmsg_add_u32(&g_bb, "cat_id", e->cat_id);
		blobmsg_add_u32(&g_bb, "app_id", e->app_id);
		blobmsg_add_u32(&g_bb, "aux", e->aux_u16);
		blobmsg_add_u8(&g_bb, "ech",
			       (e->flags & ZTE_NPU_AUDIT_F_ECH) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "quic_v2",
			       (e->flags & ZTE_NPU_AUDIT_F_QUIC_V2) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "pq_2pkt",
			       (e->flags & ZTE_NPU_AUDIT_F_PQ_2PKT) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "hw_hash",
			       (e->flags & ZTE_NPU_AUDIT_F_HW_HASH) ? 1 : 0);
		blobmsg_add_u8(&g_bb, "local_dns",
			       (e->flags & ZTE_NPU_AUDIT_F_LOCAL_DNS) ? 1 : 0);
		blobmsg_close_table(&g_bb, item);
		emitted++;
	}

	blobmsg_close_array(&g_bb, arr);
	blobmsg_add_u32(&g_bb, "total_matched", matched);
	blobmsg_add_u32(&g_bb, "returned", emitted);

	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_cmp_client_desc(const void *a, const void *b)
{
	const struct zaudit_client * const *pa = a;
	const struct zaudit_client * const *pb = b;

	if ((*pb)->total_hits != (*pa)->total_hits)
		return ((*pb)->total_hits > (*pa)->total_hits) ? 1 : -1;
	if ((*pb)->last_ts != (*pa)->last_ts)
		return ((*pb)->last_ts > (*pa)->last_ts) ? 1 : -1;
	return 0;
}

static int zaudit_ubus_clients(struct ubus_context *ctx,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method,
			       struct blob_attr *msg)
{
	const struct zaudit_client *ptrs[ZAUDIT_MAX_CLIENTS];
	uint32_t cnt = 0;
	void *arr;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_refresh_leases();

	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++)
		if (g_clients[i].used)
			ptrs[cnt++] = &g_clients[i];
	if (cnt > 1U)
		qsort(ptrs, cnt, sizeof(ptrs[0]), zaudit_cmp_client_desc);

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "clients");
	for (uint32_t i = 0; i < cnt; i++) {
		const struct zaudit_client *c = ptrs[i];
		char mac_s[18], ip_s[64];
		const char *hname;
		void *t = blobmsg_open_table(&g_bb, NULL);

		zaudit_fmt_mac(c->mac, mac_s);
		zaudit_fmt_ip(c->family, c->last_ip, ip_s, sizeof(ip_s));
		hname = zaudit_lookup_hostname(c->mac, c->family,
					       c->last_ip, NULL);

		blobmsg_add_string(&g_bb, "mac", mac_s);
		blobmsg_add_string(&g_bb, "hostname", hname);
		blobmsg_add_string(&g_bb, "last_ip", ip_s);
		blobmsg_add_u64(&g_bb, "last_ts", c->last_ts);
		blobmsg_add_u64(&g_bb, "total_hits", c->total_hits);
		blobmsg_add_u64(&g_bb, "dns_hits", c->dns_hits);
		blobmsg_add_u64(&g_bb, "web_hits", c->web_hits);
		blobmsg_add_u64(&g_bb, "quic_hits", c->quic_hits);
		blobmsg_add_u64(&g_bb, "block_hits", c->block_hits);
		blobmsg_add_string(&g_bb, "top_host", c->top_host);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_cmp_domain_desc(const void *a, const void *b)
{
	const struct zaudit_domain * const *pa = a;
	const struct zaudit_domain * const *pb = b;

	if ((*pb)->hits != (*pa)->hits)
		return ((*pb)->hits > (*pa)->hits) ? 1 : -1;
	if ((*pb)->last_ts != (*pa)->last_ts)
		return ((*pb)->last_ts > (*pa)->last_ts) ? 1 : -1;
	return 0;
}

static int zaudit_ubus_domains(struct ubus_context *ctx,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method,
			       struct blob_attr *msg)
{
	const struct zaudit_domain *ptrs[ZAUDIT_MAX_DOMAINS];
	uint32_t cnt = 0, out_lim;
	void *arr;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++)
		if (g_domains[i].used)
			ptrs[cnt++] = &g_domains[i];
	if (cnt > 1U)
		qsort(ptrs, cnt, sizeof(ptrs[0]), zaudit_cmp_domain_desc);

	out_lim = cnt > 64U ? 64U : cnt;
	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "domains");
	for (uint32_t i = 0; i < out_lim; i++) {
		const struct zaudit_domain *d = ptrs[i];
		char mac_s[18];
		void *t = blobmsg_open_table(&g_bb, NULL);

		zaudit_fmt_mac(d->last_mac, mac_s);
		blobmsg_add_string(&g_bb, "host", d->host);
		blobmsg_add_u64(&g_bb, "hits", d->hits);
		blobmsg_add_u64(&g_bb, "dns_hits", d->dns_hits);
		blobmsg_add_u64(&g_bb, "tls_hits", d->tls_hits);
		blobmsg_add_u64(&g_bb, "quic_hits", d->quic_hits);
		blobmsg_add_u64(&g_bb, "block_hits", d->block_hits);
		blobmsg_add_u64(&g_bb, "last_ts", d->last_ts);
		blobmsg_add_string(&g_bb, "last_mac",
				   zaudit_mac_is_zero(d->last_mac) ? "-" : mac_s);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	return ubus_send_reply(ctx, req, g_bb.head);
}

struct zaudit_sum_bucket {
	uint64_t ts;
	uint64_t dns;
	uint64_t http;
	uint64_t tls;
	uint64_t quic;
	uint64_t l4;
	uint64_t block;
};

struct zaudit_sum_domain {
	char host[ZTE_NPU_AUDIT_HOST_LEN];
	uint64_t hits;
	uint64_t block;
};

struct zaudit_sum_client {
	uint8_t mac[6];
	uint64_t hits;
	uint64_t block;
};

struct zaudit_sum_rule {
	uint32_t idx;
	uint64_t hits;
};

static uint64_t zaudit_sat_add(uint64_t a, uint64_t b)
{
	return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
}

static int zaudit_cmp_sum_domain(const void *a, const void *b)
{
	const struct zaudit_sum_domain *da = a;
	const struct zaudit_sum_domain *db = b;

	if (da->hits != db->hits)
		return (da->hits < db->hits) ? 1 : -1;
	return strcasecmp(da->host, db->host);
}

static int zaudit_cmp_sum_client(const void *a, const void *b)
{
	const struct zaudit_sum_client *ca = a;
	const struct zaudit_sum_client *cb = b;

	if (ca->hits != cb->hits)
		return (ca->hits < cb->hits) ? 1 : -1;
	return memcmp(ca->mac, cb->mac, 6);
}

static int zaudit_cmp_sum_rule(const void *a, const void *b)
{
	const struct zaudit_sum_rule *ra = a;
	const struct zaudit_sum_rule *rb = b;

	if (ra->hits != rb->hits)
		return (ra->hits < rb->hits) ? 1 : -1;
	return 0;
}

static void zaudit_sum_add_domain(struct zaudit_sum_domain *arr, uint32_t *cnt,
				  const char *host, uint64_t hits, uint64_t block)
{
	uint32_t low = 0;

	if (!host || !host[0])
		return;
	for (uint32_t i = 0; i < *cnt; i++) {
		if (!strcmp(arr[i].host, host)) {
			arr[i].hits = zaudit_sat_add(arr[i].hits, hits);
			arr[i].block = zaudit_sat_add(arr[i].block, block);
			return;
		}
		if (arr[i].hits < arr[low].hits)
			low = i;
	}
	if (*cnt < ZAUDIT_TOP_N) {
		struct zaudit_sum_domain *d = &arr[(*cnt)++];

		memset(d, 0, sizeof(*d));
		snprintf(d->host, sizeof(d->host), "%s", host);
		d->hits = hits;
		d->block = block;
		return;
	}
	if (arr[low].hits < hits) {
		memset(&arr[low], 0, sizeof(arr[low]));
		snprintf(arr[low].host, sizeof(arr[low].host), "%s", host);
		arr[low].hits = hits;
		arr[low].block = block;
	}
}

static void zaudit_sum_add_client(struct zaudit_sum_client *arr, uint32_t *cnt,
				  const uint8_t mac[6], uint64_t hits,
				  uint64_t block)
{
	uint32_t low = 0;

	for (uint32_t i = 0; i < *cnt; i++) {
		if (!memcmp(arr[i].mac, mac, 6)) {
			arr[i].hits = zaudit_sat_add(arr[i].hits, hits);
			arr[i].block = zaudit_sat_add(arr[i].block, block);
			return;
		}
		if (arr[i].hits < arr[low].hits)
			low = i;
	}
	if (*cnt < ZAUDIT_TOP_N) {
		struct zaudit_sum_client *c = &arr[(*cnt)++];

		memset(c, 0, sizeof(*c));
		memcpy(c->mac, mac, 6);
		c->hits = hits;
		c->block = block;
		return;
	}
	if (arr[low].hits < hits) {
		memset(&arr[low], 0, sizeof(arr[low]));
		memcpy(arr[low].mac, mac, 6);
		arr[low].hits = hits;
		arr[low].block = block;
	}
}

enum {
	SUMMARY_WINDOW,
	__SUMMARY_MAX,
};

static const struct blobmsg_policy g_summary_policy[__SUMMARY_MAX] = {
	[SUMMARY_WINDOW] = { .name = "window", .type = BLOBMSG_TYPE_INT32 },
};

static int zaudit_ubus_summary(struct ubus_context *ctx,
			       struct ubus_object *obj,
			       struct ubus_request_data *req,
			       const char *method,
			       struct blob_attr *msg)
{
	struct blob_attr *tb[__SUMMARY_MAX];
	struct zaudit_sum_bucket buckets[ZAUDIT_SUMMARY_BUCKETS];
	struct zaudit_sum_domain top_d[ZAUDIT_TOP_N];
	struct zaudit_sum_client top_c[ZAUDIT_TOP_N];
	struct zaudit_sum_rule top_r[ZAUDIT_TOP_RULES_N];
	uint32_t req_window = 3600U, top_dc = 0, top_cc = 0, top_rc = 0;
	uint32_t records = 0, uniq_d = 0, uniq_c = 0, rules_enabled = 0;
	uint64_t now = (uint64_t)time(NULL), since, bucket_sec, span;
	uint64_t total = 0, dns = 0, http = 0, tls = 0, quic = 0, l4 = 0;
	uint64_t block = 0;
	bool all_time = false;
	void *arr;

	(void)obj;
	(void)method;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_refresh_leases();

	memset(tb, 0, sizeof(tb));
	if (msg && blob_len(msg) > 0)
		blobmsg_parse(g_summary_policy, __SUMMARY_MAX, tb,
			      blob_data(msg), blob_len(msg));
	if (tb[SUMMARY_WINDOW]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[SUMMARY_WINDOW]);

		if (v <= 0) {
			all_time = true;
		} else {
			req_window = (uint32_t)v;
			if (req_window < 60U)
				req_window = 60U;
			if (req_window > 604800U)
				req_window = 604800U;
		}
	}
	memset(buckets, 0, sizeof(buckets));
	memset(top_d, 0, sizeof(top_d));
	memset(top_c, 0, sizeof(top_c));
	memset(top_r, 0, sizeof(top_r));

	if (all_time) {
		uint64_t min_ts = 0;

		for (uint32_t s = 0; s < g_hist_count; s++) {
			uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
				       ZAUDIT_MAX_HIST_CAP;
			uint64_t ts = g_hist[idx].last_ts;

			if (ts && (!min_ts || ts < min_ts))
				min_ts = ts;
		}
		if (!min_ts)
			min_ts = (now > 3600U) ? (now - 3600U) : 0;
		since = min_ts;
		span = (now > since) ? (now - since) : 60U;
		if (span < 60U)
			span = 60U;
	} else {
		since = (now > req_window) ? (now - req_window) : 0;
		span = (now > since) ? (now - since) : req_window;
		if (!span)
			span = 60U;
	}
	bucket_sec = (span + ZAUDIT_SUMMARY_BUCKETS - 1U) /
		     ZAUDIT_SUMMARY_BUCKETS;
	if (!bucket_sec)
		bucket_sec = 1U;
	for (uint32_t i = 0; i < ZAUDIT_SUMMARY_BUCKETS; i++)
		buckets[i].ts = since + (uint64_t)i * bucket_sec;

	for (uint32_t s = 0; s < g_hist_count; s++) {
		uint32_t idx = (g_hist_head + ZAUDIT_MAX_HIST_CAP - 1U - s) %
			       ZAUDIT_MAX_HIST_CAP;
		const struct zaudit_entry *e = &g_hist[idx];
		uint64_t hits = e->hits ? e->hits : 1U;
		bool is_block = (e->action == ZTE_NPU_AUDIT_ACT_SQM_BLOCK);
		uint32_t bi;

		if (!all_time && e->last_ts < since)
			continue;
		total = zaudit_sat_add(total, hits);
		if (is_block)
			block = zaudit_sat_add(block, hits);
		switch (e->l7proto) {
		case ZTE_NPU_AUDIT_L7_DNS:
			dns = zaudit_sat_add(dns, hits);
			break;
		case ZTE_NPU_AUDIT_L7_HTTP:
			http = zaudit_sat_add(http, hits);
			break;
		case ZTE_NPU_AUDIT_L7_TLS:
			tls = zaudit_sat_add(tls, hits);
			break;
		case ZTE_NPU_AUDIT_L7_QUIC:
			quic = zaudit_sat_add(quic, hits);
			break;
		default:
			l4 = zaudit_sat_add(l4, hits);
			break;
		}
		records++;
		bi = (e->last_ts >= since) ?
		     (uint32_t)((e->last_ts - since) / bucket_sec) : 0U;
		if (bi >= ZAUDIT_SUMMARY_BUCKETS)
			bi = ZAUDIT_SUMMARY_BUCKETS - 1U;
		struct zaudit_sum_bucket *b = &buckets[bi];

		switch (e->l7proto) {
		case ZTE_NPU_AUDIT_L7_DNS:
			b->dns = zaudit_sat_add(b->dns, hits);
			break;
		case ZTE_NPU_AUDIT_L7_HTTP:
			b->http = zaudit_sat_add(b->http, hits);
			break;
		case ZTE_NPU_AUDIT_L7_TLS:
			b->tls = zaudit_sat_add(b->tls, hits);
			break;
		case ZTE_NPU_AUDIT_L7_QUIC:
			b->quic = zaudit_sat_add(b->quic, hits);
			break;
		default:
			b->l4 = zaudit_sat_add(b->l4, hits);
			break;
		}
		if (is_block)
			b->block = zaudit_sat_add(b->block, hits);

		if (e->host[0])
			zaudit_sum_add_domain(top_d, &top_dc, e->host, hits,
					      is_block ? hits : 0);
		if (!zaudit_mac_is_zero(e->mac))
			zaudit_sum_add_client(top_c, &top_cc, e->mac, hits,
					      is_block ? hits : 0);
	}

	for (uint32_t i = 0; i < ZAUDIT_MAX_DOMAINS; i++) {
		if (!g_domains[i].used)
			continue;
		if (!all_time && g_domains[i].last_ts < since)
			continue;
		uniq_d++;
	}
	for (uint32_t i = 0; i < ZAUDIT_MAX_CLIENTS; i++) {
		if (!g_clients[i].used)
			continue;
		if (!all_time && g_clients[i].last_ts < since)
			continue;
		uniq_c++;
	}
	for (uint32_t i = 0; i < g_rule_count; i++) {
		const struct zaudit_rule *r = &g_rules[i];
		uint32_t low = 0;

		if (!r->valid || !r->enabled)
			continue;
		rules_enabled++;
		if (!r->hits)
			continue;
		if (top_rc < ZAUDIT_TOP_RULES_N) {
			top_r[top_rc].idx = i;
			top_r[top_rc].hits = r->hits;
			top_rc++;
			continue;
		}
		for (uint32_t k = 0; k < top_rc; k++)
			if (top_r[k].hits < top_r[low].hits)
				low = k;
		if (top_r[low].hits < r->hits) {
			top_r[low].idx = i;
			top_r[low].hits = r->hits;
		}
	}
	if (top_dc > 1U)
		qsort(top_d, top_dc, sizeof(top_d[0]), zaudit_cmp_sum_domain);
	if (top_cc > 1U)
		qsort(top_c, top_cc, sizeof(top_c[0]), zaudit_cmp_sum_client);
	if (top_rc > 1U)
		qsort(top_r, top_rc, sizeof(top_r[0]), zaudit_cmp_sum_rule);

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u64(&g_bb, "now", now);
	blobmsg_add_u32(&g_bb, "window_sec",
			all_time ? (uint32_t)(span > UINT32_MAX ? UINT32_MAX : span) :
			req_window);
	blobmsg_add_u64(&g_bb, "since", since);
	blobmsg_add_u64(&g_bb, "bucket_sec", bucket_sec);
	blobmsg_add_u8(&g_bb, "all_time", all_time ? 1 : 0);
	blobmsg_add_u32(&g_bb, "records", records);
	blobmsg_add_u64(&g_bb, "total_hits", total);
	blobmsg_add_u64(&g_bb, "dns_hits", dns);
	blobmsg_add_u64(&g_bb, "http_hits", http);
	blobmsg_add_u64(&g_bb, "tls_hits", tls);
	blobmsg_add_u64(&g_bb, "quic_hits", quic);
	blobmsg_add_u64(&g_bb, "l4_hits", l4);
	blobmsg_add_u64(&g_bb, "block_hits", block);
	blobmsg_add_u32(&g_bb, "unique_domains", uniq_d);
	blobmsg_add_u32(&g_bb, "unique_clients", uniq_c);
	blobmsg_add_u32(&g_bb, "rules_enabled", rules_enabled);
	blobmsg_add_u64(&g_bb, "rule_hits", g_rule_hits);
	arr = blobmsg_open_array(&g_bb, "buckets");
	for (uint32_t i = 0; i < ZAUDIT_SUMMARY_BUCKETS; i++) {
		const struct zaudit_sum_bucket *b = &buckets[i];
		void *t = blobmsg_open_table(&g_bb, NULL);

		blobmsg_add_u64(&g_bb, "ts", b->ts);
		blobmsg_add_u64(&g_bb, "dns", b->dns);
		blobmsg_add_u64(&g_bb, "http", b->http);
		blobmsg_add_u64(&g_bb, "tls", b->tls);
		blobmsg_add_u64(&g_bb, "quic", b->quic);
		blobmsg_add_u64(&g_bb, "l4", b->l4);
		blobmsg_add_u64(&g_bb, "block", b->block);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	arr = blobmsg_open_array(&g_bb, "top_domains");
	for (uint32_t i = 0; i < top_dc; i++) {
		void *t = blobmsg_open_table(&g_bb, NULL);

		blobmsg_add_string(&g_bb, "host", top_d[i].host);
		blobmsg_add_u64(&g_bb, "hits", top_d[i].hits);
		blobmsg_add_u64(&g_bb, "block", top_d[i].block);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	arr = blobmsg_open_array(&g_bb, "top_clients");
	for (uint32_t i = 0; i < top_cc; i++) {
		uint8_t zero[16] = { 0 };
		char mac_s[18];
		const char *hname;
		void *t;

		zaudit_fmt_mac(top_c[i].mac, mac_s);
		hname = zaudit_lookup_hostname(top_c[i].mac, 0, zero, NULL);
		t = blobmsg_open_table(&g_bb, NULL);
		blobmsg_add_string(&g_bb, "mac", mac_s);
		blobmsg_add_string(&g_bb, "hostname", hname);
		blobmsg_add_u64(&g_bb, "hits", top_c[i].hits);
		blobmsg_add_u64(&g_bb, "block", top_c[i].block);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	arr = blobmsg_open_array(&g_bb, "top_rules");
	for (uint32_t i = 0; i < top_rc; i++) {
		const struct zaudit_rule *r = &g_rules[top_r[i].idx];
		void *t = blobmsg_open_table(&g_bb, NULL);

		blobmsg_add_string(&g_bb, "id", r->id);
		blobmsg_add_string(&g_bb, "name", r->name);
		blobmsg_add_string(&g_bb, "severity",
				   zaudit_rule_severity_name(r->severity));
		blobmsg_add_u64(&g_bb, "hits", r->hits);
		blobmsg_add_u64(&g_bb, "last_ts", r->last_ts);
		blobmsg_add_string(&g_bb, "last_target", r->last_target);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);

	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_clear(struct ubus_context *ctx,
			     struct ubus_object *obj,
			     struct ubus_request_data *req,
			     const char *method,
			     struct blob_attr *msg)
{
	struct zte_npu_audit_op_req kreq;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_ctl_ufd.fd >= 0) {
		memset(&kreq, 0, sizeof(kreq));
		kreq.version = ZTE_NPU_AUDIT_VERSION;
		kreq.op = ZTE_NPU_AUDIT_OP_CLEAR;
		(void)ioctl(g_ctl_ufd.fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &kreq);
	}

	memset(g_hist, 0, sizeof(g_hist));
	memset(g_clients, 0, sizeof(g_clients));
	memset(g_domains, 0, sizeof(g_domains));
	g_hist_head = 0;
	g_hist_count = 0;
	g_dedup_merged = 0;
	g_persisted_events = 0;
	g_ech_hits = 0;
	g_pq_2pkt_hits = 0;
	g_cursor_seq = 0;
	g_dirty = false;
	memset(&g_kbase, 0, sizeof(g_kbase));
	g_persist_loaded = false;
	for (uint32_t i = 0; i < g_rule_count; i++) {
		g_rules[i].hits = 0;
		g_rules[i].last_ts = 0;
		g_rules[i].last_log_ts = 0;
		g_rules[i].last_target[0] = '\0';
		memset(g_rules[i].last_mac, 0, sizeof(g_rules[i].last_mac));
	}
	g_rule_hits = 0;
	unlink(ZAUDIT_PERSIST_TMP);
	unlink(ZAUDIT_PERSIST_FILE);
	unlink(ZAUDIT_RULE_STATS_TMP);
	unlink(ZAUDIT_RULE_STATS_FILE);
	zaudit_log(ZAUDIT_LOG_NOTICE, "审计记录与规则命中统计已清空");

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "ok", 1);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_reload(struct ubus_context *ctx,
			      struct ubus_object *obj,
			      struct ubus_request_data *req,
			      const char *method,
			      struct blob_attr *msg)
{
	bool was_enabled = g_cfg.enabled;
	int kerr = 0;

	(void)obj;
	(void)method;
	(void)msg;

	/* Drain pending records BEFORE SET_CFG advances priv->audit_seen_seq (D19) */
	if (was_enabled && g_ctl_ufd.fd >= 0)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	if (!zaudit_load_uci(true)) {
		zaudit_log(ZAUDIT_LOG_ERROR,
			   "配置重载失败: 无法读取 %s，保留当前配置",
			   ZAUDIT_UCI_PATH);
		blob_buf_init(&g_bb, 0);
		blobmsg_add_u8(&g_bb, "ok", 0);
		blobmsg_add_string(&g_bb, "error", "config_load_failed");
		return ubus_send_reply(ctx, req, g_bb.head);
	}
	if (!g_cfg.enabled) {
		/*
		 * Quiesce kernel hooks & dynamic RAM without uloop_end() so direct
		 * `ubus call zte.audit reload` never triggers a procd respawn loop (D13).
		 */
		zaudit_persist_save();
		if (g_ctl_ufd.fd >= 0 &&
		    zaudit_apply_kernel_cfg(g_ctl_ufd.fd, true) != 0)
			kerr = errno ? errno : EIO;
		g_cursor_seq = 0;
		uloop_timeout_cancel(&g_persist_timer);
	} else {
		if (g_ctl_ufd.fd >= 0) {
			if (zaudit_apply_kernel_cfg(g_ctl_ufd.fd, false) != 0)
				kerr = errno ? errno : EIO;
			else
				zaudit_drain_kernel(g_ctl_ufd.fd);
		}
		if (g_cfg.persist)
			uloop_timeout_set(&g_persist_timer,
					  (int)(g_cfg.persist_interval_sec * 1000U));
		else
			uloop_timeout_cancel(&g_persist_timer);
	}
	g_last_reload_ts = (uint64_t)time(NULL);
	if (kerr)
		zaudit_log(ZAUDIT_LOG_ERROR,
			   "应用内核审计配置失败: %s (enabled=%u)",
			   strerror(kerr), g_cfg.enabled ? 1U : 0U);
	else
		zaudit_log(ZAUDIT_LOG_NOTICE,
			   "配置已重载: enabled=%u dns=%u l4=%u quic=%u persist=%u 规则=%u/%u",
			   g_cfg.enabled ? 1U : 0U, g_cfg.log_dns ? 1U : 0U,
			   g_cfg.log_l4 ? 1U : 0U,
			   g_cfg.quic_decrypt ? 1U : 0U,
			   g_cfg.persist ? 1U : 0U,
			   (unsigned int)(g_rule_count - g_rule_invalid),
			   (unsigned int)g_rule_count);

	blob_buf_init(&g_bb, 0);
	blobmsg_add_u8(&g_bb, "ok", kerr ? 0 : 1);
	if (kerr) {
		char ebuf[64];

		snprintf(ebuf, sizeof(ebuf), "kernel_config_failed: %s",
			 strerror(kerr));
		blobmsg_add_string(&g_bb, "error", ebuf);
	}
	return ubus_send_reply(ctx, req, g_bb.head);
}

static int zaudit_ubus_rules(struct ubus_context *ctx,
			     struct ubus_object *obj,
			     struct ubus_request_data *req,
			     const char *method,
			     struct blob_attr *msg)
{
	uint32_t enabled_cnt = 0;
	void *arr;

	(void)obj;
	(void)method;
	(void)msg;

	if (g_cfg.enabled)
		zaudit_drain_kernel(g_ctl_ufd.fd);

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "rules");
	for (uint32_t i = 0; i < g_rule_count; i++) {
		const struct zaudit_rule *r = &g_rules[i];
		char mac_s[18];
		void *t;

		if (r->valid && r->enabled)
			enabled_cnt++;
		t = blobmsg_open_table(&g_bb, NULL);
		blobmsg_add_string(&g_bb, "id", r->id);
		blobmsg_add_string(&g_bb, "name", r->name);
		blobmsg_add_u8(&g_bb, "enabled", r->enabled ? 1 : 0);
		blobmsg_add_u8(&g_bb, "valid", r->valid ? 1 : 0);
		blobmsg_add_string(&g_bb, "field",
				   zaudit_rule_field_name(r->field));
		blobmsg_add_string(&g_bb, "match",
				   zaudit_rule_match_name(r->match));
		blobmsg_add_string(&g_bb, "value", r->value);
		blobmsg_add_string(&g_bb, "severity",
				   zaudit_rule_severity_name(r->severity));
		blobmsg_add_string(&g_bb, "error", r->error);
		blobmsg_add_u64(&g_bb, "hits", r->hits);
		blobmsg_add_u64(&g_bb, "last_ts", r->last_ts);
		blobmsg_add_string(&g_bb, "last_target", r->last_target);
		zaudit_fmt_mac(r->last_mac, mac_s);
		blobmsg_add_string(&g_bb, "last_mac",
				   zaudit_mac_is_zero(r->last_mac) ? "-" : mac_s);
		blobmsg_close_table(&g_bb, t);
	}
	blobmsg_close_array(&g_bb, arr);
	blobmsg_add_u32(&g_bb, "total", g_rule_count);
	blobmsg_add_u32(&g_bb, "enabled", enabled_cnt);
	blobmsg_add_u32(&g_bb, "invalid", g_rule_invalid);
	blobmsg_add_u64(&g_bb, "total_hits", g_rule_hits);
	return ubus_send_reply(ctx, req, g_bb.head);
}

enum {
	LOGS_LIMIT,
	__LOGS_MAX,
};

static const struct blobmsg_policy g_logs_policy[__LOGS_MAX] = {
	[LOGS_LIMIT] = { .name = "limit", .type = BLOBMSG_TYPE_INT32 },
};

static int zaudit_ubus_logs(struct ubus_context *ctx,
			    struct ubus_object *obj,
			    struct ubus_request_data *req,
			    const char *method,
			    struct blob_attr *msg)
{
	struct blob_attr *tb[__LOGS_MAX];
	uint32_t limit = ZAUDIT_MAX_LOGS, emitted = 0;
	void *arr;

	(void)obj;
	(void)method;

	memset(tb, 0, sizeof(tb));
	if (msg && blob_len(msg) > 0)
		blobmsg_parse(g_logs_policy, __LOGS_MAX, tb,
			      blob_data(msg), blob_len(msg));
	if (tb[LOGS_LIMIT]) {
		int32_t v = (int32_t)blobmsg_get_u32(tb[LOGS_LIMIT]);

		if (v < 1)
			limit = 1U;
		else if ((uint32_t)v > ZAUDIT_MAX_LOGS)
			limit = ZAUDIT_MAX_LOGS;
		else
			limit = (uint32_t)v;
	}

	blob_buf_init(&g_bb, 0);
	arr = blobmsg_open_array(&g_bb, "logs");
	for (uint32_t i = 0; i < g_log_count && emitted < limit; i++) {
		uint32_t idx = (g_log_head + ZAUDIT_MAX_LOGS - 1U - i) %
			       ZAUDIT_MAX_LOGS;
		const struct zaudit_log_entry *le = &g_logs[idx];
		void *t = blobmsg_open_table(&g_bb, NULL);

		blobmsg_add_u64(&g_bb, "ts", le->ts);
		blobmsg_add_u64(&g_bb, "seq", le->seq);
		blobmsg_add_string(&g_bb, "level",
				   zaudit_log_level_name(le->level));
		blobmsg_add_string(&g_bb, "msg", le->msg);
		blobmsg_close_table(&g_bb, t);
		emitted++;
	}
	blobmsg_close_array(&g_bb, arr);
	blobmsg_add_u32(&g_bb, "returned", emitted);
	blobmsg_add_u32(&g_bb, "stored", g_log_count);
	blobmsg_add_u64(&g_bb, "total", g_log_seq);
	return ubus_send_reply(ctx, req, g_bb.head);
}

static const struct ubus_method g_ubus_methods[] = {
	UBUS_METHOD_NOARG("status",  zaudit_ubus_status),
	UBUS_METHOD("list",          zaudit_ubus_list, g_list_policy),
	UBUS_METHOD_NOARG("clients", zaudit_ubus_clients),
	UBUS_METHOD_NOARG("domains", zaudit_ubus_domains),
	UBUS_METHOD_NOARG("clear",   zaudit_ubus_clear),
	UBUS_METHOD("summary",       zaudit_ubus_summary, g_summary_policy),
	UBUS_METHOD_NOARG("reload",  zaudit_ubus_reload),
	UBUS_METHOD_NOARG("rules",   zaudit_ubus_rules),
	UBUS_METHOD("logs",          zaudit_ubus_logs, g_logs_policy),
};

static struct ubus_object_type g_ubus_obj_type =
	UBUS_OBJECT_TYPE("zte.audit", g_ubus_methods);

static struct ubus_object g_ubus_obj = {
	.name = "zte.audit",
	.type = &g_ubus_obj_type,
	.methods = g_ubus_methods,
	.n_methods = ARRAY_SIZE(g_ubus_methods),
};

static void zaudit_ubus_connect_cb(struct ubus_context *ctx)
{
	(void)ubus_add_object(ctx, &g_ubus_obj);
}

static int zaudit_cli_disable(void)
{
	int fd = zc_npu_ctl_open(true);

	if (fd < 0)
		return 0;
	(void)zaudit_apply_kernel_cfg(fd, true);
	zc_npu_ctl_close(fd);
	return 0;
}

static int zaudit_cli_status(void)
{
	struct zte_npu_audit_op_req req;
	int fd = zc_npu_ctl_open(false);

	if (fd < 0) {
		printf("{\"enabled\":0,\"error\":\"device_unavailable\"}\n");
		return 0;
	}
	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_AUDIT_VERSION;
	req.op = ZTE_NPU_AUDIT_OP_GET_STATUS;
	if (ioctl(fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &req) != 0) {
		zc_npu_ctl_close(fd);
		printf("{\"enabled\":0,\"error\":\"ioctl_failed\"}\n");
		return 1;
	}
	zc_npu_ctl_close(fd);
	printf("{\"enabled\":%u,\"selftest_ok\":%u,\"hw_zcam_flows\":%u,"
	       "\"hw_ddr_flows\":%u,\"total_events\":%" PRIu64 ","
	       "\"dns_hits\":%" PRIu64 ",\"http_hits\":%" PRIu64 ","
	       "\"tls_hits\":%" PRIu64 ",\"quic_hits\":%" PRIu64 ","
	       "\"sqm_block_hits\":%" PRIu64 "}\n",
	       (req.cfg_flags & ZTE_NPU_AUDIT_CFG_F_ENABLED) ? 1U : 0U,
	       req.selftest_ok, req.hw_zcam_flows, req.hw_ddr_flows,
	       (uint64_t)req.total_events, (uint64_t)req.dns_hits,
	       (uint64_t)req.http_hits, (uint64_t)req.tls_hits,
	       (uint64_t)req.quic_hits, (uint64_t)req.sqm_block_hits);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc > 1) {
		if (!strcmp(argv[1], "--disable"))
			return zaudit_cli_disable();
		if (!strcmp(argv[1], "--status"))
			return zaudit_cli_status();
	}

	signal(SIGPIPE, SIG_IGN);
	g_start_ts = (uint64_t)time(NULL);
	(void)zaudit_load_uci(false);
	if (!g_cfg.enabled)
		return zaudit_cli_disable();

	zaudit_refresh_leases();
	zaudit_persist_load();
	zaudit_rule_stats_load();

	uloop_init();

	g_ctl_ufd.fd = open(ZAUDIT_NPU_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (g_ctl_ufd.fd < 0) {
		fprintf(stderr, "zte-auditd: failed to open %s: %s\n",
			ZAUDIT_NPU_DEV, strerror(errno));
		uloop_done();
		return 1;
	}

	if (zaudit_apply_kernel_cfg(g_ctl_ufd.fd, false) != 0) {
		fprintf(stderr, "zte-auditd: failed to configure kernel audit: %s\n",
			strerror(errno));
		close(g_ctl_ufd.fd);
		uloop_done();
		return 1;
	}

	/*
	 * When a persisted snapshot was restored after a same-boot daemon
	 * restart, kernel counters and the ring still contain the already
	 * persisted records. Capture a baseline and skip the stale ring so
	 * history and KPI totals are not double-counted.
	 */
	if (g_persist_loaded) {
		struct zte_npu_audit_op_req kst;

		memset(&kst, 0, sizeof(kst));
		kst.version = ZTE_NPU_AUDIT_VERSION;
		kst.op = ZTE_NPU_AUDIT_OP_GET_STATUS;
		if (ioctl(g_ctl_ufd.fd, ZTE_NPU_CTL_IOC_AUDIT_OP, &kst) == 0) {
			g_kbase.total_events = kst.total_events;
			g_kbase.dns_hits = kst.dns_hits;
			g_kbase.http_hits = kst.http_hits;
			g_kbase.tls_hits = kst.tls_hits;
			g_kbase.quic_hits = kst.quic_hits;
			g_kbase.quic_budget_skips = kst.quic_budget_skips;
			g_kbase.sqm_block_hits = kst.sqm_block_hits;
			g_cursor_seq = kst.write_seq;
			if (kst.write_seq)
				zaudit_log(ZAUDIT_LOG_NOTICE,
					   "快照恢复后跳过内核环中 %llu 条旧记录以避免重复",
					   (unsigned long long)kst.write_seq);
		}
	}

	zaudit_log(ZAUDIT_LOG_NOTICE,
		   "NPU 行为审计已启动: 规则 %u 条 (无效 %u)，持久化 %s，QUIC 预算 %u pps",
		   (unsigned int)g_rule_count, (unsigned int)g_rule_invalid,
		   g_cfg.persist ? "开启" : "关闭", g_cfg.quic_budget_pps);
	zaudit_drain_kernel(g_ctl_ufd.fd);
	g_ctl_ufd.cb = zaudit_ctl_fd_cb;
	uloop_fd_add(&g_ctl_ufd, ULOOP_READ);

	g_persist_timer.cb = zaudit_persist_timer_cb;
	if (g_cfg.persist)
		uloop_timeout_set(&g_persist_timer,
				  (int)(g_cfg.persist_interval_sec * 1000U));

	g_ubus_conn.cb = zaudit_ubus_connect_cb;
	ubus_auto_connect(&g_ubus_conn);

	uloop_run();

	zaudit_drain_kernel(g_ctl_ufd.fd);
	zaudit_persist_save();
	(void)zaudit_apply_kernel_cfg(g_ctl_ufd.fd, true);

	ubus_auto_shutdown(&g_ubus_conn);
	uloop_fd_delete(&g_ctl_ufd);
	close(g_ctl_ufd.fd);
	blob_buf_free(&g_bb);
	uloop_done();
	return 0;
}
