/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_core.c - pure C11 core of the ZTE network behaviour audit daemon.
 *
 * See audit_core.h for the design contract.  Everything in this file is
 * deliberately free of libubox/libubus/libuci so that it can be compiled and
 * exercised on the build host as well as on the router.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "audit_core.h"

#ifndef ZTE_AUDIT_VERSION
#define ZTE_AUDIT_VERSION "1.0-r1"
#endif
#include "audit_sqm.h"

/* --------------------------------------------------------------- utilities */

static void copy_str(char *dst, size_t dstlen, const char *src)
{
	if (!dst || !dstlen)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	snprintf(dst, dstlen, "%s", src);
}

static int parse_ll(const char *s, long long *out)
{
	char *end = NULL;
	long long v;

	if (!s || !*s)
		return -1;
	errno = 0;
	v = strtoll(s, &end, 0);
	if (errno != 0 || !end || *end != '\0')
		return -1;
	*out = v;
	return 0;
}

static int contains_ci(const char *hay, const char *needle)
{
	size_t nlen;

	if (!needle || !*needle)
		return 1;
	if (!hay)
		return 0;
	nlen = strlen(needle);
	for (; *hay; hay++) {
		size_t i;

		for (i = 0; i < nlen; i++) {
			unsigned char a = (unsigned char)hay[i];
			unsigned char b = (unsigned char)needle[i];

			if (!a || tolower(a) != tolower(b))
				break;
		}
		if (i == nlen)
			return 1;
	}
	return 0;
}

static int str_is_number(const char *s)
{
	if (!s || !*s)
		return 0;
	for (; *s; s++)
		if (!isdigit((unsigned char)*s))
			return 0;
	return 1;
}

static void mac_to_bytes(const uint8_t mac[6], char *buf, size_t len, int mask)
{
	if (mask) {
		snprintf(buf, len, "%02x:%02x:%02x:xx:xx:xx",
			 mac[0], mac[1], mac[2]);
		return;
	}
	snprintf(buf, len, "%02x:%02x:%02x:%02x:%02x:%02x",
		 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static int parse_mac_prefix(const char *str, uint8_t out[6], size_t *count)
{
	size_t n = 0;
	int hi = -1;

	if (!str || !out || !count)
		return -1;
	for (; *str; str++) {
		int v;

		if (*str == ':' || *str == '-' || *str == '.')
			continue;
		v = isxdigit((unsigned char)*str) ? isdigit((unsigned char)*str) ?
			*str - '0' : tolower((unsigned char)*str) - 'a' + 10 : -1;
		if (v < 0 || n >= 6)
			return -1;
		if (hi < 0) {
			hi = v;
		} else {
			out[n++] = (uint8_t)((hi << 4) | v);
			hi = -1;
		}
	}
	if (hi >= 0 || n == 0)
		return -1;
	*count = n;
	return 0;
}

static int mac_prefix_match(const uint8_t mac[6], const uint8_t *prefix, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (mac[i] != prefix[i])
			return 0;
	return 1;
}

int zam_parse_mac_prefix(const char *str, uint8_t mac[6], size_t *count)
{
	return parse_mac_prefix(str, mac, count);
}

int zam_parse_mac(const char *str, uint8_t mac[6])
{
	size_t n = 0;

	if (parse_mac_prefix(str, mac, &n) != 0 || n != 6)
		return -1;
	return 0;
}

/* ------------------------------------------------------------------ config */

void zam_cfg_defaults(struct zam_cfg *cfg)
{
	if (!cfg)
		return;
	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = ZAM_DEFAULT_ENABLED;
	cfg->sample_len = ZAM_DEFAULT_SAMPLE_LEN;
	cfg->poll_ms = ZAM_DEFAULT_POLL_MS;
	cfg->ring_size = ZAM_DEFAULT_RING_SIZE;
	cfg->mask_mac = ZAM_DEFAULT_MASK_MAC;
	cfg->mask_ip = ZAM_DEFAULT_MASK_IP;
	cfg->dns_dedupe_sec = ZAM_DEFAULT_DNS_DEDUPE_SEC;
	cfg->http = ZAM_DEFAULT_HTTP;
	cfg->tls = ZAM_DEFAULT_TLS;
	cfg->dns = ZAM_DEFAULT_DNS;
	cfg->quic_meta = ZAM_DEFAULT_QUIC_META;
	cfg->quic = ZAM_DEFAULT_QUIC;
	cfg->persist = ZAM_DEFAULT_PERSIST;
	cfg->retain_days = ZAM_DEFAULT_RETAIN_DAYS;
	cfg->max_mb = ZAM_DEFAULT_MAX_MB;
}

static int clamp_int(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

void zam_cfg_sanitize(struct zam_cfg *cfg)
{
	if (!cfg)
		return;
	cfg->enabled = !!cfg->enabled;
	cfg->http = !!cfg->http;
	cfg->tls = !!cfg->tls;
	cfg->dns = !!cfg->dns;
	cfg->quic_meta = !!cfg->quic_meta;
	cfg->quic = !!cfg->quic;
	cfg->persist = !!cfg->persist;
	cfg->retain_days = clamp_int(cfg->retain_days, ZAM_RETAIN_DAYS_MIN,
				     ZAM_RETAIN_DAYS_MAX);
	cfg->max_mb = clamp_int(cfg->max_mb, ZAM_MAX_MB_MIN, ZAM_MAX_MB_MAX);
	cfg->mask_mac = !!cfg->mask_mac;
	cfg->mask_ip = !!cfg->mask_ip;
	cfg->sample_len = clamp_int(cfg->sample_len, ZAM_SAMPLE_LEN_MIN,
				     ZAM_SAMPLE_LEN_MAX);
	cfg->poll_ms = clamp_int(cfg->poll_ms, ZAM_POLL_MS_MIN, ZAM_POLL_MS_MAX);
	cfg->ring_size = clamp_int(cfg->ring_size, (int)ZAM_RING_SIZE_MIN,
				   (int)ZAM_RING_SIZE_MAX);
	cfg->dns_dedupe_sec = clamp_int(cfg->dns_dedupe_sec, 0,
					ZAM_DNS_DEDUPE_SEC_MAX);
}

uint32_t zam_cfg_engine_mask(const struct zam_cfg *cfg)
{
	uint32_t mask = 0;

	if (!cfg || !cfg->enabled)
		return 0;
	mask |= ZTE_SQM_AUDIT_EN;
	if (cfg->http)
		mask |= ZTE_SQM_AUDIT_EN_HTTP;
	if (cfg->tls)
		mask |= ZTE_SQM_AUDIT_EN_TLS;
	if (cfg->dns)
		mask |= ZTE_SQM_AUDIT_EN_DNS;
	if (cfg->quic_meta)
		mask |= ZTE_SQM_AUDIT_EN_QUIC_META;
	if (cfg->quic) {
		/* P2-c: the payload sampler needs QUIC_META so every sampled
		 * packet has an audit record (rec_seq) to associate with; the
		 * kernel also auto-enables it, the daemon asks explicitly. */
		mask |= ZTE_SQM_AUDIT_EN_QUIC_SNI | ZTE_SQM_AUDIT_EN_QUIC_META;
	}
	return mask & ZTE_SQM_AUDIT_MASK_ALL;
}

static void cfg_apply_option(struct zam_cfg *cfg, const char *key,
			     const char *val)
{
	long long v;

	if (!cfg || !key || !val)
		return;
	if (!strcmp(key, "enabled") || !strcmp(key, "http") ||
	    !strcmp(key, "tls") || !strcmp(key, "dns") ||
	    !strcmp(key, "quic_meta") || !strcmp(key, "quic") ||
	    !strcmp(key, "persist") || !strcmp(key, "retain_days") ||
	    !strcmp(key, "max_mb") ||
	    !strcmp(key, "mask_mac") ||
	    !strcmp(key, "mask_ip") || !strcmp(key, "sample_len") ||
	    !strcmp(key, "poll_ms") || !strcmp(key, "ring_size") ||
	    !strcmp(key, "dns_dedupe_sec")) {
		if (parse_ll(val, &v) != 0)
			return;
		if (!strcmp(key, "enabled"))
			cfg->enabled = (int)v;
		else if (!strcmp(key, "http"))
			cfg->http = (int)v;
		else if (!strcmp(key, "tls"))
			cfg->tls = (int)v;
		else if (!strcmp(key, "dns"))
			cfg->dns = (int)v;
		else if (!strcmp(key, "quic_meta"))
			cfg->quic_meta = (int)v;
		else if (!strcmp(key, "quic"))
			cfg->quic = (int)v;
		else if (!strcmp(key, "persist"))
			cfg->persist = (int)v;
		else if (!strcmp(key, "retain_days"))
			cfg->retain_days = (int)v;
		else if (!strcmp(key, "max_mb"))
			cfg->max_mb = (int)v;
		else if (!strcmp(key, "mask_mac"))
			cfg->mask_mac = (int)v;
		else if (!strcmp(key, "mask_ip"))
			cfg->mask_ip = (int)v;
		else if (!strcmp(key, "sample_len"))
			cfg->sample_len = (int)v;
		else if (!strcmp(key, "poll_ms"))
			cfg->poll_ms = (int)v;
		else if (!strcmp(key, "ring_size"))
			cfg->ring_size = (int)v;
		else if (!strcmp(key, "dns_dedupe_sec"))
			cfg->dns_dedupe_sec = (int)v;
	}
}

static char *trim_ws(char *s)
{
	char *end;

	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
			   end[-1] == '\r' || end[-1] == '\n'))
		*--end = '\0';
	return s;
}

static void strip_quotes(char *s)
{
	size_t n = strlen(s);

	if (n >= 2 && ((s[0] == '\'' && s[n - 1] == '\'') ||
		       (s[0] == '"' && s[n - 1] == '"'))) {
		s[n - 1] = '\0';
		memmove(s, s + 1, n - 1);
	}
}

/*
 * Split an "option <key> <value>" / "list <key> <value>" line.  The line is
 * modified in place; *key and *val point inside it.
 */
static int split_uci_line(char *line, char **key, char **val)
{
	char *p = line;

	while (*p && !isspace((unsigned char)*p))
		p++;
	if (!*p)
		return -1;
	while (*p && isspace((unsigned char)*p))
		p++;
	*key = p;
	while (*p && !isspace((unsigned char)*p))
		p++;
	if (!*p)
		return -1;
	*p++ = '\0';
	while (*p && isspace((unsigned char)*p))
		p++;
	*val = p;
	if (!*p)
		return -1;
	strip_quotes(p);
	return 0;
}

/* ------------------------------------------------- persistence helpers */

size_t zam_utf8_truncate(char *dst, size_t dstlen, const char *src)
{
	size_t used = 0;

	if (!dst || !dstlen)
		return 0;
	dst[0] = '\0';
	if (!src)
		return 0;
	while (*src) {
		unsigned char c = (unsigned char)*src;
		size_t n;

		if (c < 0x80)
			n = 1;
		else if ((c & 0xe0) == 0xc0 && c >= 0xc2)
			n = 2;
		else if ((c & 0xf0) == 0xe0)
			n = 3;
		else if ((c & 0xf8) == 0xf0 && c <= 0xf4)
			n = 4;
		else
			break;		/* invalid lead byte: stop, keep valid prefix */
		if (used + n > dstlen - 1)
			break;
		/* reject overlong/invalid continuation bytes: stop at the first
		 * byte that does not belong to a complete valid sequence */
		{
			size_t k;
			int ok = 1;

			for (k = 1; k < n; k++) {
				if (((unsigned char)src[k] & 0xc0) != 0x80) {
					ok = 0;
					break;
				}
			}
			if (!ok)
				break;
		}
		memcpy(dst + used, src, n);
		used += n;
		src += n;
	}
	dst[used] = '\0';
	return used;
}

int zam_uci_set_arg(char *buf, size_t len, const char *key, const char *value)
{
	int n;

	if (!buf || !len || !key || !value)
		return -1;
	n = snprintf(buf, len, "%s=%s", key, value);
	if (n < 0 || (size_t)n >= len)
		return -1;
	return 0;
}

static void alias_table_set(struct zam_alias_table *tbl, const uint8_t mac[6],
			    const char *name)
{
	uint32_t i;

	if (!tbl || !name || !*name)
		return;
	for (i = 0; i < tbl->count; i++) {
		if (!memcmp(tbl->items[i].mac, mac, 6)) {
			zam_utf8_truncate(tbl->items[i].name,
					  sizeof(tbl->items[i].name), name);
			return;
		}
	}
	if (tbl->count >= ZAM_MAX_ALIASES)
		return;
	memcpy(tbl->items[tbl->count].mac, mac, 6);
	zam_utf8_truncate(tbl->items[tbl->count].name,
			  sizeof(tbl->items[tbl->count].name), name);
	tbl->count++;
}

/* Remove the alias of one MAC (empty rename name = delete). */
static int alias_table_remove(struct zam_alias_table *tbl, const uint8_t mac[6])
{
	uint32_t i;

	if (!tbl || !mac)
		return 0;
	for (i = 0; i < tbl->count; i++) {
		if (!memcmp(tbl->items[i].mac, mac, 6)) {
			if (i + 1 < tbl->count)
				memmove(&tbl->items[i], &tbl->items[i + 1],
					(tbl->count - i - 1) *
						sizeof(tbl->items[0]));
			tbl->count--;
			memset(&tbl->items[tbl->count], 0,
			       sizeof(tbl->items[0]));
			return 1;
		}
	}
	return 0;
}

int zam_alias_table_save(const struct zam_alias_table *a, const char *path)
{
	char tmp[260];
	FILE *f = NULL;
	uint32_t i;
	int fd;

	if (!a || !path)
		return -1;
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -1;
	(void)fchmod(fd, 0600);
	f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	for (i = 0; i < a->count; i++) {
		char mac[20];

		zam_format_mac(a->items[i].mac, mac, sizeof(mac));
		if (fprintf(f, "%s %s\n", mac, a->items[i].name) < 0)
			goto fail;
	}
	if (fflush(f) != 0 || fsync(fileno(f)) != 0)
		goto fail;
	if (fclose(f) != 0) {
		f = NULL;
		unlink(tmp);
		return -1;
	}
	f = NULL;
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
fail:
	fclose(f);
	unlink(tmp);
	return -1;
}

int zam_alias_table_load(struct zam_alias_table *a, const char *path)
{
	FILE *f;
	char line[512];
	int loaded = 0;

	if (!a || !path)
		return -1;
	f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? 0 : -1;
	while (fgets(line, sizeof(line), f)) {
		char *p, *name;
		uint8_t mac[6];

		line[strcspn(line, "\r\n")] = '\0';
		if (!line[0] || line[0] == '#')
			continue;
		p = line;
		while (*p && !isspace((unsigned char)*p))
			p++;
		if (!*p)
			continue;
		*p++ = '\0';
		while (*p && isspace((unsigned char)*p))
			p++;
		name = p;
		if (!*name || zam_parse_mac(line, mac) != 0)
			continue;
		if (a->count >= ZAM_MAX_ALIASES)
			break;
		alias_table_set(a, mac, name);
		loaded++;
	}
	fclose(f);
	return loaded;
}

int zam_cfg_load(struct zam_cfg *cfg, struct zam_alias_table *aliases,
		 const char *path)
{
	FILE *f;
	char line[512];
	enum { SEC_NONE, SEC_AUDIT, SEC_ALIAS } sec = SEC_NONE;
	struct zam_alias pending;
	int have_mac = 0;
	int have_name = 0;

	if (!cfg || !path)
		return -1;
	zam_cfg_defaults(cfg);
	memset(&pending, 0, sizeof(pending));
	f = fopen(path, "r");
	if (!f)
		return errno == ENOENT ? 0 : -1;
	while (fgets(line, sizeof(line), f)) {
		char *s = trim_ws(line);
		char *key, *val;

		if (!*s || *s == '#')
			continue;
		if (!strncmp(s, "config", 6) && isspace((unsigned char)s[6])) {
			char *p = s + 6;

			while (*p && isspace((unsigned char)*p))
				p++;
			if (!strncmp(p, "audit", 5) &&
			    (!p[5] || isspace((unsigned char)p[5]))) {
				if (have_mac && have_name && aliases)
					alias_table_set(aliases, pending.mac,
							pending.name);
				sec = SEC_AUDIT;
			} else if (!strncmp(p, "device_alias", 12) &&
				   (!p[12] || isspace((unsigned char)p[12]))) {
				if (have_mac && have_name && aliases)
					alias_table_set(aliases, pending.mac,
							pending.name);
				memset(&pending, 0, sizeof(pending));
				have_mac = 0;
				have_name = 0;
				sec = SEC_ALIAS;
			} else {
				if (have_mac && have_name && aliases)
					alias_table_set(aliases, pending.mac,
							pending.name);
				memset(&pending, 0, sizeof(pending));
				have_mac = 0;
				have_name = 0;
				sec = SEC_NONE;
			}
			continue;
		}
		if (strncmp(s, "option", 6) || !isspace((unsigned char)s[6]))
			continue;
		if (split_uci_line(s, &key, &val) != 0)
			continue;
		if (sec == SEC_AUDIT) {
			cfg_apply_option(cfg, key, val);
		} else if (sec == SEC_ALIAS) {
			if (!strcmp(key, "mac")) {
				size_t nbytes = 0;

				if (parse_mac_prefix(val, pending.mac,
						     &nbytes) == 0 &&
				    nbytes == 6)
					have_mac = 1;
			} else if (!strcmp(key, "name")) {
				copy_str(pending.name, sizeof(pending.name), val);
				have_name = 1;
			}
		}
	}
	if (have_mac && have_name && aliases)
		alias_table_set(aliases, pending.mac, pending.name);
	fclose(f);
	zam_cfg_sanitize(cfg);
	return 0;
}

/* ------------------------------------------------------------- formatting */

uint64_t zam_real_ns_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void zam_format_time(uint64_t wall_ns, char *buf, size_t len)
{
	time_t sec;
	struct tm tm;

	if (!buf || !len)
		return;
	buf[0] = '\0';
	if (!wall_ns)
		return;
	sec = (time_t)(wall_ns / 1000000000ULL);
	if (!localtime_r(&sec, &tm))
		return;
	if (!strftime(buf, len, "%Y-%m-%d %H:%M:%S", &tm))
		buf[0] = '\0';
}

void zam_format_mac(const uint8_t mac[6], char *buf, size_t len)
{
	if (!mac || !buf || !len) {
		if (buf && len)
			buf[0] = '\0';
		return;
	}
	mac_to_bytes(mac, buf, len, 0);
}

void zam_format_mac_masked(const uint8_t mac[6], int mask, char *buf, size_t len)
{
	if (!mac || !buf || !len) {
		if (buf && len)
			buf[0] = '\0';
		return;
	}
	mac_to_bytes(mac, buf, len, mask);
}

void zam_format_ipv4(uint32_t addr_be, char *buf, size_t len)
{
	struct in_addr in;

	if (!buf || !len)
		return;
	buf[0] = '\0';
	if (!addr_be)
		return;
	in.s_addr = addr_be;
	if (!inet_ntop(AF_INET, &in, buf, (socklen_t)len))
		buf[0] = '\0';
}

void zam_format_addr(const uint8_t addr[16], uint8_t family, int mask,
		     char *buf, size_t len)
{
	struct in6_addr a6;
	uint32_t v4;

	if (!buf || !len)
		return;
	buf[0] = '\0';
	if (!addr)
		return;
	if (family == 6) {
		memcpy(a6.s6_addr, addr, 16);
		/* IPv4-mapped IPv6 keeps the legacy dotted-quad display */
		if (!memcmp(a6.s6_addr, "\0\0\0\0\0\0\0\0\0\0\xff\xff", 12)) {
			memcpy(&v4, addr + 12, 4);
			zam_format_ipv4_masked(v4, mask, buf, len);
			return;
		}
		if (!inet_ntop(AF_INET6, &a6, buf, (socklen_t)len)) {
			buf[0] = '\0';
			return;
		}
		if (mask) {
			/* Export-only IPv6 masking: keep the /64 prefix and
			 * hide the interface identifier. */
			char tmp[INET6_ADDRSTRLEN];
			int colons = 0;
			size_t i, keep = 0;

			snprintf(tmp, sizeof(tmp), "%s", buf);
			for (i = 0; tmp[i]; i++) {
				if (tmp[i] == ':' && ++colons == 4) {
					keep = i;
					break;
				}
			}
			if (keep)
				snprintf(buf, len, "%.*s:*:*:*:*", (int)keep,
					 tmp);
		}
		return;
	}
	memcpy(&v4, addr, 4);
	zam_format_ipv4_masked(v4, mask, buf, len);
}

void zam_format_ipv4_masked(uint32_t addr_be, int mask, char *buf, size_t len)
{
	const uint8_t *b;

	if (!buf || !len)
		return;
	buf[0] = '\0';
	if (!addr_be)
		return;
	if (!mask) {
		zam_format_ipv4(addr_be, buf, len);
		return;
	}
	b = (const uint8_t *)&addr_be;
	snprintf(buf, len, "%u.%u.*.*", b[0], b[1]);
}

const char *zam_engine_name(uint8_t engine)
{
	switch (engine) {
	case ZTE_SQM_AUDIT_ENG_TLS:
		return "tls";
	case ZTE_SQM_AUDIT_ENG_HTTP:
		return "http";
	case ZTE_SQM_AUDIT_ENG_DNS:
		return "dns";
	case ZTE_SQM_AUDIT_ENG_QUIC_META:
		return "quic_meta";
	case ZAM_ENGINE_QUIC:
		return "quic";
	case ZTE_SQM_AUDIT_ENG_UNKNOWN:
		return "unknown";
	case ZTE_SQM_AUDIT_ENG_NONE:
	default:
		return "none";
	}
}

const char *zam_engine_filter_name(uint8_t engine)
{
	return zam_engine_name(engine);
}

int zam_engine_parse(const char *name)
{
	if (!name || !*name)
		return -1;
	if (!strcmp(name, "tls") || !strcmp(name, "tls_sni") ||
	    !strcmp(name, "sni"))
		return ZTE_SQM_AUDIT_ENG_TLS;
	if (!strcmp(name, "http") || !strcmp(name, "http_host") ||
	    !strcmp(name, "host"))
		return ZTE_SQM_AUDIT_ENG_HTTP;
	if (!strcmp(name, "dns") || !strcmp(name, "dns_qname") ||
	    !strcmp(name, "qname"))
		return ZTE_SQM_AUDIT_ENG_DNS;
	if (!strcmp(name, "quic") || !strcmp(name, "quic_sni") ||
	    !strcmp(name, "quic_initial"))
		return ZAM_ENGINE_QUIC;
	if (!strcmp(name, "quic_meta"))
		return ZTE_SQM_AUDIT_ENG_QUIC_META;
	if (!strcmp(name, "unknown"))
		return ZTE_SQM_AUDIT_ENG_UNKNOWN;
	if (!strcmp(name, "none"))
		return ZTE_SQM_AUDIT_ENG_NONE;
	if (str_is_number(name))
		return (int)strtoul(name, NULL, 10);
	return -1;
}

const char *zam_proto_name(uint8_t proto)
{
	switch (proto) {
	case ZTE_SQM_AUDIT_TCP:
		return "tcp";
	case ZTE_SQM_AUDIT_UDP:
		return "udp";
	case ZTE_SQM_AUDIT_ICMP:
		return "icmp";
	default:
		return "other";
	}
}

const char *zam_action_name(uint8_t action)
{
	switch (action) {
	case ZTE_SQM_AUDIT_ACT_AUDIT:
		return "audit";
	case ZTE_SQM_AUDIT_ACT_DROP:
		return "drop";
	case ZTE_SQM_AUDIT_ACT_RESERVED:
		return "reserved";
	case ZTE_SQM_AUDIT_ACT_FORWARD:
	default:
		return "forward";
	}
}

const char *zam_family_name(uint8_t family)
{
	switch (family) {
	case 4:
		return "ipv4";
	case 6:
		return "ipv6";
	default:
		return "unknown";
	}
}

/* OAF category names, kept in sync with oaf_db.c zc_oaf_cat_name(). */
static const char *const zam_cat_names[] = {
	"其他流量", "游戏对战", "实时通话", "直播互动", "影音流媒",
	"社交通讯", "网页资讯", "办公协作", "云盘同步", "高速下载",
	"代理隧道", "P2P雷区", "系统控制",
};

const char *zam_cat_name(uint32_t cat_id)
{
	if (cat_id >= sizeof(zam_cat_names) / sizeof(zam_cat_names[0]))
		return "其他流量";
	return zam_cat_names[cat_id];
}

/* --------------------------------------------------------------- enrich */

void zam_enrich_init(struct zam_enrich *e)
{
	if (!e)
		return;
	memset(e, 0, sizeof(*e));
}

int zam_enrich_load_apps(struct zam_enrich *e, const char *path)
{
	FILE *f;
	char line[256];
	uint32_t n = 0;

	if (!e || !path)
		return -1;
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f) && n < ZAM_MAX_APPS) {
		char *s = trim_ws(line);
		char *p1, *p2, *p3;
		long long app_id, cat_id;

		if (!*s || *s == '#')
			continue;
		p1 = strchr(s, '\t');
		if (!p1)
			continue;
		*p1++ = '\0';
		p2 = strchr(p1, '\t');
		if (!p2)
			continue;
		*p2++ = '\0';
		p3 = strchr(p2, '\t');
		if (!p3)
			continue;
		*p3++ = '\0';
		if (parse_ll(s, &app_id) != 0 || parse_ll(p1, &cat_id) != 0)
			continue;
		if (app_id < 0 || app_id > 0xffff || cat_id < 0 ||
		    cat_id > 0xffff)
			continue;
		e->apps[n].app_id = (uint16_t)app_id;
		e->apps[n].cat_id = (uint16_t)cat_id;
		copy_str(e->apps[n].name, sizeof(e->apps[n].name), trim_ws(p3));
		n++;
	}
	fclose(f);
	e->n_apps = n;
	return (int)n;
}

int zam_enrich_load_leases(struct zam_enrich *e, const char *path)
{
	FILE *f;
	char line[512];
	uint32_t n = 0;

	if (!e || !path)
		return -1;
	f = fopen(path, "r");
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f) && n < ZAM_MAX_LEASES) {
		char *save = NULL;
		char *expiry, *mac, *ip, *host;
		uint8_t bin[6];
		size_t nbytes;
		struct in_addr in;
		long long exp_v;

		expiry = strtok_r(line, " \t\r\n", &save);
		if (!expiry || !strcmp(expiry, "duid"))
			continue;
		mac = strtok_r(NULL, " \t\r\n", &save);
		ip = strtok_r(NULL, " \t\r\n", &save);
		host = strtok_r(NULL, " \t\r\n", &save);
		if (!mac || !ip || !host)
			continue;
		if (parse_mac_prefix(mac, bin, &nbytes) != 0 || nbytes != 6)
			continue;
		if (!inet_pton(AF_INET, ip, &in))
			continue;
		if (parse_ll(expiry, &exp_v) != 0)
			exp_v = 0;
		(void)exp_v;
		memcpy(e->leases[n].mac, bin, 6);
		e->leases[n].ip_be = in.s_addr;
		if (!strcmp(host, "*"))
			e->leases[n].hostname[0] = '\0';
		else
			copy_str(e->leases[n].hostname,
				 sizeof(e->leases[n].hostname), host);
		n++;
	}
	fclose(f);
	e->n_leases = n;
	return (int)n;
}

const char *zam_enrich_app_name(const struct zam_enrich *e, uint32_t app_id)
{
	uint32_t i;

	if (!e || !app_id)
		return NULL;
	for (i = 0; i < e->n_apps; i++)
		if (e->apps[i].app_id == app_id)
			return e->apps[i].name;
	return NULL;
}

uint32_t zam_enrich_app_cat(const struct zam_enrich *e, uint32_t app_id)
{
	uint32_t i;

	if (!e || !app_id)
		return 0;
	for (i = 0; i < e->n_apps; i++)
		if (e->apps[i].app_id == app_id)
			return e->apps[i].cat_id;
	return 0;
}

const char *zam_enrich_alias(const struct zam_enrich *e, const uint8_t mac[6])
{
	uint32_t i;

	if (!e || !mac)
		return NULL;
	for (i = 0; i < e->aliases.count; i++)
		if (!memcmp(e->aliases.items[i].mac, mac, 6))
			return e->aliases.items[i].name;
	return NULL;
}

const char *zam_enrich_hostname(const struct zam_enrich *e, const uint8_t mac[6])
{
	const char *alias;
	uint32_t i;

	alias = zam_enrich_alias(e, mac);
	if (alias && *alias)
		return alias;
	if (!e || !mac)
		return NULL;
	for (i = 0; i < e->n_leases; i++)
		if (!memcmp(e->leases[i].mac, mac, 6) && *e->leases[i].hostname)
			return e->leases[i].hostname;
	return NULL;
}

int zam_enrich_set_alias(struct zam_enrich *e, const uint8_t mac[6],
			 const char *name)
{
	char trimmed[ZAM_NAME_MAX];
	size_t len;

	if (!e || !mac || !name)
		return -1;
	(void)zam_utf8_truncate(trimmed, sizeof(trimmed), name);
	len = strlen(trimmed);
	while (len && (trimmed[len - 1] == ' ' || trimmed[len - 1] == '\t'))
		trimmed[--len] = '\0';
	if (!len) {
		/* Empty name = clear the alias of this MAC (V1 W18).  Deleting
		 * a non-existent alias is not an error: rename replies ok. */
		(void)alias_table_remove(&e->aliases, mac);
		return 0;
	}
	alias_table_set(&e->aliases, mac, trimmed);
	return 0;
}

/* ------------------------------------------------------------------- ring */

int zam_ring_init(struct zam_ring *r, uint32_t cap)
{
	if (!r)
		return -1;
	memset(r, 0, sizeof(*r));
	if (cap < ZAM_RING_SIZE_MIN)
		cap = ZAM_RING_SIZE_MIN;
	if (cap > ZAM_RING_SIZE_MAX)
		cap = ZAM_RING_SIZE_MAX;
	r->recs = calloc(cap, sizeof(*r->recs));
	r->seq_window = calloc(cap, sizeof(*r->seq_window));
	if (!r->recs || !r->seq_window) {
		free(r->recs);
		free(r->seq_window);
		r->recs = NULL;
		r->seq_window = NULL;
		return -1;
	}
	r->cap = cap;
	if (pthread_rwlock_init(&r->lock, NULL) != 0) {
		free(r->recs);
		free(r->seq_window);
		r->recs = NULL;
		r->seq_window = NULL;
		return -1;
	}
	return 0;
}

void zam_ring_destroy(struct zam_ring *r)
{
	if (!r)
		return;
	if (r->recs || r->seq_window)
		pthread_rwlock_destroy(&r->lock);
	free(r->recs);
	free(r->seq_window);
	memset(r, 0, sizeof(*r));
}

static uint32_t engine_bucket(uint8_t engine)
{
	switch (engine) {
	case ZTE_SQM_AUDIT_ENG_TLS:
		return 0;
	case ZTE_SQM_AUDIT_ENG_HTTP:
		return 1;
	case ZTE_SQM_AUDIT_ENG_DNS:
		return 2;
	case ZTE_SQM_AUDIT_ENG_QUIC_META:
		return 3;
	case ZAM_ENGINE_QUIC:
		return 4;
	default:
		return 5;
	}
}

int zam_ring_push(struct zam_ring *r, const struct zam_rec *rec)
{
	uint64_t slot;
	struct zam_rec *dst;
	int ret = 0;

	if (!r || !r->recs || !rec || !r->cap)
		return -1;
	pthread_rwlock_wrlock(&r->lock);
	if (r->used && rec->seq <= r->head_seq) {
		ret = -2;
		goto out;
	}
	slot = r->written % r->cap;
	dst = &r->recs[slot];
	if (r->written >= r->cap) {
		r->engine_counts[engine_bucket(dst->engine)]--;
		r->overwritten++;
	}
	if (dst->flags & ZTE_SQM_AUDIT_F_HW_OFFLOAD)
		r->hw_seen--;
	*dst = *rec;
	r->seq_window[slot] = rec->seq;
	r->written++;
	r->head_seq = rec->seq;
	if (r->used < r->cap) {
		if (!r->used)
			r->first_seq = rec->seq;
		r->used++;
	} else {
		uint64_t oldest = (r->written - r->cap) % r->cap;

		r->first_seq = r->seq_window[oldest];
	}
	r->sampled++;
	if (rec->domain[0])
		r->with_domain++;
	r->engine_counts[engine_bucket(rec->engine)]++;
	if (rec->flags & ZTE_SQM_AUDIT_F_HW_OFFLOAD)
		r->hw_seen++;
	if (rec->wall_ns)
		r->last_update_ns = rec->wall_ns;
out:
	pthread_rwlock_unlock(&r->lock);
	return ret;
}

int zam_ring_resize(struct zam_ring *r, uint32_t cap)
{
	struct zam_rec *new_recs;
	uint64_t *new_win;
	uint64_t n, i;

	if (!r)
		return -1;
	if (cap < ZAM_RING_SIZE_MIN)
		cap = ZAM_RING_SIZE_MIN;
	if (cap > ZAM_RING_SIZE_MAX)
		cap = ZAM_RING_SIZE_MAX;
	new_recs = calloc(cap, sizeof(*new_recs));
	new_win = calloc(cap, sizeof(*new_win));
	if (!new_recs || !new_win) {
		free(new_recs);
		free(new_win);
		return -1;
	}
	pthread_rwlock_wrlock(&r->lock);
	if (cap == r->cap) {
		pthread_rwlock_unlock(&r->lock);
		free(new_recs);
		free(new_win);
		return 0;
	}
	n = r->used < cap ? r->used : cap;
	for (i = 0; i < n; i++) {
		uint64_t src_push = r->written - n + i;
		uint64_t src_slot = src_push % r->cap;
		uint64_t seq = r->seq_window[src_slot];

		new_win[i % cap] = seq;
		new_recs[i % cap] = r->recs[src_slot];
	}
	free(r->recs);
	free(r->seq_window);
	r->recs = new_recs;
	r->seq_window = new_win;
	r->cap = cap;
	r->used = (uint32_t)n;
	r->written = n;
	r->first_seq = n ? new_win[0] : 0;
	r->head_seq = n ? new_win[(n - 1) % cap] : 0;
	memset(r->engine_counts, 0, sizeof(r->engine_counts));
	r->hw_seen = 0;
	r->last_update_ns = 0;
	for (i = 0; i < n; i++) {
		const struct zam_rec *rec = &new_recs[i % cap];

		r->engine_counts[engine_bucket(rec->engine)]++;
		if (rec->flags & ZTE_SQM_AUDIT_F_HW_OFFLOAD)
			r->hw_seen++;
		if (rec->wall_ns)
			r->last_update_ns = rec->wall_ns;
	}
	pthread_rwlock_unlock(&r->lock);
	return 0;
}

int zam_ring_clear(struct zam_ring *r, uint32_t *cleared)
{
	uint32_t old;

	if (!r)
		return -1;
	pthread_rwlock_wrlock(&r->lock);
	old = r->used;
	r->used = 0;
	r->written = 0;
	r->head_seq = 0;
	r->first_seq = 0;
	r->hw_seen = 0;
	r->last_update_ns = 0;
	memset(r->engine_counts, 0, sizeof(r->engine_counts));
	if (r->recs && r->cap)
		memset(r->recs, 0, sizeof(*r->recs) * r->cap);
	if (r->seq_window && r->cap)
		memset(r->seq_window, 0, sizeof(*r->seq_window) * r->cap);
	pthread_rwlock_unlock(&r->lock);
	if (cleared)
		*cleared = old;
	return 0;
}

void zam_ring_set_kernel_dropped(struct zam_ring *r, uint64_t dropped)
{
	if (!r)
		return;
	pthread_rwlock_wrlock(&r->lock);
	r->kernel_dropped = dropped;
	pthread_rwlock_unlock(&r->lock);
}

int zam_ring_update_flow(struct zam_ring *r, uint64_t seq, uint64_t bytes,
			 uint64_t pkts)
{
	uint64_t i;
	int found = 0;

	if (!r)
		return 0;
	pthread_rwlock_wrlock(&r->lock);
	for (i = r->written - r->used; i < r->written; i++) {
		uint32_t slot = (uint32_t)(i % r->cap);

		if (r->seq_window[slot] != seq)
			continue;
		/* ABI v4 UPDATE totals are authoritative: never replace them
		 * with the coarser connections-join snapshot. */
		if (r->recs[slot].bytes_src != 2) {
			r->recs[slot].bytes = bytes;
			r->recs[slot].pkts = pkts;
			r->recs[slot].bytes_src = 1;
		}
		found = 1;
		break;
	}
	pthread_rwlock_unlock(&r->lock);
	return found;
}

int zam_ring_update_quic(struct zam_ring *r, uint64_t seq, const char *domain)
{
	uint64_t i;
	int found = 0;

	if (!r || !domain)
		return 0;
	pthread_rwlock_wrlock(&r->lock);
	for (i = r->written - r->used; i < r->written; i++) {
		uint32_t slot = (uint32_t)(i % r->cap);
		struct zam_rec *rec = &r->recs[slot];
		size_t n;

		if (r->seq_window[slot] != seq)
			continue;
		{
			uint32_t old_bucket = engine_bucket(rec->engine);
			uint32_t new_bucket = engine_bucket(ZAM_ENGINE_QUIC);

			if (old_bucket != new_bucket) {
				if (r->engine_counts[old_bucket])
					r->engine_counts[old_bucket]--;
				r->engine_counts[new_bucket]++;
			}
		}
		rec->engine = ZAM_ENGINE_QUIC;
		rec->truncated = 0;
		if (!rec->domain[0])
			r->with_domain++;
		n = strlen(domain);
		if (n > sizeof(rec->domain) - 1) {
			n = sizeof(rec->domain) - 1;
			rec->truncated = 1;
		}
		memcpy(rec->domain, domain, n);
		rec->domain[n] = '\0';
		rec->domain_len = (uint16_t)n;
		for (i = 0; i < n; i++)
			if (rec->domain[i] >= 'A' && rec->domain[i] <= 'Z')
				rec->domain[i] =
					(char)(rec->domain[i] - 'A' + 'a');
		found = 1;
		break;
	}
	pthread_rwlock_unlock(&r->lock);
	return found;
}


int zam_audit_abi_compatible(uint32_t abi_version)
{
	return abi_version == ZTE_SQM_AUDIT_ABI_VERSION;
}

int zam_ring_apply_update(struct zam_ring *r, uint32_t ref_seq, uint64_t bytes,
			  uint64_t pkts)
{
	uint64_t i;
	int hit = 0;

	if (!r)
		return 0;
	pthread_rwlock_wrlock(&r->lock);
	for (i = r->written - r->used; i < r->written; i++) {
		uint32_t slot = (uint32_t)(i % r->cap);

		if (r->seq_window[slot] != (uint64_t)ref_seq)
			continue;
		r->recs[slot].bytes = bytes;
		r->recs[slot].pkts = pkts;
		r->recs[slot].bytes_src = 2;
		hit = 1;
		break;
	}
	if (hit)
		r->update_hits++;
	else
		r->update_missed++;
	pthread_rwlock_unlock(&r->lock);
	return hit;
}

void zam_ring_seq_bounds(struct zam_ring *r, uint64_t *first_seq,
			 uint64_t *head_seq)
{
	if (first_seq)
		*first_seq = 0;
	if (head_seq)
		*head_seq = 0;
	if (!r)
		return;
	pthread_rwlock_rdlock(&r->lock);
	if (r->used && first_seq)
		*first_seq = r->seq_window[(r->written - r->used) % r->cap];
	if (head_seq)
		*head_seq = r->head_seq;
	pthread_rwlock_unlock(&r->lock);
}

uint32_t zam_ring_copy_since(struct zam_ring *r, uint64_t since_seq,
			     struct zam_rec *out, uint32_t max,
			     uint64_t *last_seq, uint64_t *first_seq)
{
	uint32_t n = 0;
	uint64_t i;

	if (last_seq)
		*last_seq = since_seq;
	if (first_seq)
		*first_seq = 0;
	if (!r || !out || !max)
		return 0;
	pthread_rwlock_rdlock(&r->lock);
	if (r->used && first_seq)
		*first_seq = r->seq_window[(r->written - r->used) % r->cap];
	for (i = r->written - r->used; i < r->written && n < max; i++) {
		uint32_t slot = (uint32_t)(i % r->cap);

		if (r->seq_window[slot] < since_seq)
			continue;
		out[n] = r->recs[slot];
		if (last_seq)
			*last_seq = r->seq_window[slot];
		n++;
	}
	pthread_rwlock_unlock(&r->lock);
	return n;
}

/* ------------------------------------------------ kernel ring resync policy */

int zam_kernel_ring_restarted(uint32_t last_head_seq, uint32_t head_seq)
{
	if (!last_head_seq)
		return 0;
	if (!head_seq)
		return 1;
	return (int32_t)(head_seq - last_head_seq) < 0;
}

uint32_t zam_audit_cursor_sync(uint32_t cursor, uint32_t last_kernel_head,
			       const struct zte_sqm_audit_info *info, int *resync,
			       uint32_t *missed)
{
	int restart;

	if (missed)
		*missed = 0;
	if (resync)
		*resync = 0;
	if (!info)
		return cursor;

	restart = zam_kernel_ring_restarted(last_kernel_head, info->head_seq);
	/* A cursor ahead of the kernel head also means the ring was recreated
	 * (or we lost track of it); treating it as a restart is always safe:
	 * the caller drops its cache and starts over from the ring window. */
	if (info->head_seq != 0 &&
	    (int32_t)(cursor - (info->head_seq + 1U)) > 0)
		restart = 1;
	if (restart) {
		if (resync)
			*resync = 1;
		return info->min_seq;
	}
	if (info->head_seq == 0)
		return cursor;
	if ((int32_t)(cursor - info->min_seq) < 0) {
		if (missed)
			*missed = info->min_seq - cursor;
		return info->min_seq;
	}
	return cursor;
}

void zam_ring_stats_get(struct zam_ring *r, struct zam_ring_stats *st)
{
	if (!st)
		return;
	memset(st, 0, sizeof(*st));
	if (!r)
		return;
	pthread_rwlock_rdlock(&r->lock);
	st->size = r->cap;
	st->used = r->used;
	st->head_seq = r->head_seq;
	st->first_seq = r->first_seq;
	st->sampled = r->sampled;
	st->overwritten = r->overwritten;
	st->kernel_dropped = r->kernel_dropped;
	st->hw_seen = r->hw_seen;
	memcpy(st->engine_counts, r->engine_counts, sizeof(st->engine_counts));
	st->update_hits = r->update_hits;
	st->update_missed = r->update_missed;
	st->last_update_ns = r->last_update_ns;
	st->with_domain = r->with_domain;
	st->evicted = r->overwritten;
	st->missed = 0;
	st->quic_samples = 0;
	st->quic_decoded = 0;
	st->quic_failed = 0;
	pthread_rwlock_unlock(&r->lock);
}

/* ------------------------------------------------------------ conversion */

static size_t bounded_strlen(const char *s, size_t max)
{
	size_t n = 0;

	while (n < max && s[n])
		n++;
	return n;
}

int zam_rec_from_uapi(struct zam_rec *out, const struct zte_sqm_audit_rec *in,
		      uint64_t wall_offset_ns)
{
	size_t dl;

	if (!out || !in)
		return -1;
	memset(out, 0, sizeof(*out));
	out->seq = in->seq;
	out->mono_ns = in->ts_ns;
	if (in->ts_ns && wall_offset_ns)
		out->wall_ns = in->ts_ns + wall_offset_ns;
	if (in->family == 4) {
		memcpy(out->saddr, &in->saddr.v4, 4);
		memcpy(out->daddr, &in->daddr.v4, 4);
	} else {
		memcpy(out->saddr, in->saddr.v6, 16);
		memcpy(out->daddr, in->daddr.v6, 16);
	}
	/* uapi declares sport/dport as __be16: every consumer (JSON, CSV,
	 * filters) wants host order, so normalise once here. */
	out->sport = ntohs(in->sport);
	out->dport = ntohs(in->dport);
	out->proto = in->proto;
	out->family = in->family;
	memcpy(out->mac, in->mac, 6);
	out->flags = in->flags;
	switch (in->engine) {
	case ZTE_SQM_AUDIT_ENG_NONE:
	case ZTE_SQM_AUDIT_ENG_HTTP:
	case ZTE_SQM_AUDIT_ENG_TLS:
	case ZTE_SQM_AUDIT_ENG_DNS:
	case ZTE_SQM_AUDIT_ENG_QUIC_META:
		out->engine = in->engine;
		break;
	default:
		out->engine = ZTE_SQM_AUDIT_ENG_UNKNOWN;
		break;
	}
	out->action = in->action <= ZTE_SQM_AUDIT_ACT_RESERVED ? in->action :
							     ZTE_SQM_AUDIT_ACT_FORWARD;
	out->app_id = in->app_id;
	out->group_id = in->group_id;
	out->vlan = in->vlan;
	dl = in->domain_len;
	if (dl > sizeof(out->domain) - 1) {
		dl = sizeof(out->domain) - 1;
		out->truncated = 1;
	}
	/* The kernel clamps the stored domain to sizeof(domain)-1 bytes and does
	 * not publish a truncation flag; reaching that limit means the original
	 * QNAME/SNI may have been cut, so report it conservatively. */
	if (in->domain_len >= sizeof(in->domain) - 1)
		out->truncated = 1;
	dl = bounded_strlen(in->domain, dl);
	memcpy(out->domain, in->domain, dl);
	out->domain[dl] = '\0';
	out->domain_len = (uint16_t)dl;
	if (!out->family)
		out->family = 4;
	return 0;
}

/* -------------------------------------------------------- query handling */

/* The uapi record carries app_id only; the OAF category is resolved from the
 * app catalogue (the same mapping the UI uses for "应用 · 分类"). */
static uint32_t record_cat_id(const struct zam_enrich *e, const struct zam_rec *rec)
{
	if (!rec->app_id)
		return 0;
	return zam_enrich_app_cat(e, rec->app_id);
}

static int record_matches(const struct zam_rec *rec, const struct zam_enrich *e,
			  const struct zam_query *q)
{
	uint8_t mac_prefix[6];
	size_t mac_len = 0;

	if (rec->seq < q->since_seq)
		return 0;
	if (q->from_sec && rec->wall_ns &&
	    rec->wall_ns / 1000000000ULL < q->from_sec)
		return 0;
	if (q->to_sec && rec->wall_ns &&
	    rec->wall_ns / 1000000000ULL > q->to_sec)
		return 0;
	if (q->mac[0]) {
		if (parse_mac_prefix(q->mac, mac_prefix, &mac_len) != 0)
			return 0;
		if (!mac_prefix_match(rec->mac, mac_prefix, mac_len))
			return 0;
	}
	if (q->ip[0]) {
		char ip[64];
		char rip[64];
		int hit = 0;

		zam_format_addr(rec->saddr, rec->family, 0, ip, sizeof(ip));
		zam_format_addr(rec->daddr, rec->family, 0, rip, sizeof(rip));
		if ((ip[0] && contains_ci(ip, q->ip)) ||
		    (rip[0] && contains_ci(rip, q->ip)))
			hit = 1;
		if (!hit)
			return 0;
	}
	if (q->q[0]) {
		char ip[64], rip[64], mac[24], port[16];
		const char *app_name = zam_enrich_app_name(e, rec->app_id);
		const char *hostname = zam_enrich_hostname(e, rec->mac);
		const char *alias = zam_enrich_alias(e, rec->mac);
		int hit = 0;

		/* The UI search box promises domain, application, IP, MAC and
		 * port; app-ranking clicks pass the application label here. */
		if (contains_ci(rec->domain, q->q))
			hit = 1;
		if (!hit && app_name && contains_ci(app_name, q->q))
			hit = 1;
		if (!hit && contains_ci(zam_cat_name(record_cat_id(e, rec)),
					q->q))
			hit = 1;
		if (!hit && hostname && contains_ci(hostname, q->q))
			hit = 1;
		if (!hit && alias && contains_ci(alias, q->q))
			hit = 1;
		if (!hit) {
			zam_format_addr(rec->saddr, rec->family, 0, ip,
					sizeof(ip));
			zam_format_addr(rec->daddr, rec->family, 0, rip,
					sizeof(rip));
			if ((ip[0] && contains_ci(ip, q->q)) ||
			    (rip[0] && contains_ci(rip, q->q)))
				hit = 1;
		}
		if (!hit) {
			zam_format_mac_masked(rec->mac, 0, mac, sizeof(mac));
			if (contains_ci(mac, q->q))
				hit = 1;
		}
		if (!hit) {
			snprintf(port, sizeof(port), "%u", rec->sport);
			if (contains_ci(port, q->q))
				hit = 1;
			else {
				snprintf(port, sizeof(port), "%u", rec->dport);
				if (contains_ci(port, q->q))
					hit = 1;
			}
		}
		if (!hit && contains_ci(zam_engine_name(rec->engine), q->q))
			hit = 1;
		if (!hit)
			return 0;
	}
	if (q->app[0]) {
		const char *app_name;
		int hit = 0;

		app_name = zam_enrich_app_name(e, rec->app_id);
		if (str_is_number(q->app)) {
			hit = rec->app_id == (uint16_t)strtoul(q->app, NULL, 10);
		} else {
			if (app_name && contains_ci(app_name, q->app))
				hit = 1;
			if (!hit && contains_ci(zam_cat_name(record_cat_id(e, rec)),
						q->app))
				hit = 1;
		}
		if (!hit)
			return 0;
	}
	if (q->group[0]) {
		uint32_t want;

		if (q->group[0] == 'G' || q->group[0] == 'g')
			want = (uint32_t)strtoul(q->group + 1, NULL, 10);
		else
			want = (uint32_t)strtoul(q->group, NULL, 10);
		if (rec->group_id != want)
			return 0;
	}
	if (q->engine[0]) {
		int want = zam_engine_parse(q->engine);

		if (want < 0)
			return 0;
		if (want == ZTE_SQM_AUDIT_ENG_UNKNOWN) {
			if (rec->engine != ZTE_SQM_AUDIT_ENG_UNKNOWN &&
			    rec->engine != ZTE_SQM_AUDIT_ENG_NONE)
				return 0;
		} else if (rec->engine != (uint8_t)want) {
			return 0;
		}
	}
	return 1;
}

int zam_query_select(struct zam_ring *r, const struct zam_enrich *e,
		     const struct zam_query *q, struct zam_selection *out)
{
	uint32_t want, cap_alloc;
	uint64_t i;
	struct zam_rec *slice = NULL;
	uint32_t total = 0;
	uint32_t copied = 0;
	uint64_t last_seq = 0;
	uint64_t last_copied = 0;
	int have_last = 0;
	int have_copied = 0;

	if (!r || !q || !out)
		return -1;
	memset(out, 0, sizeof(*out));
	want = q->limit;
	if (want > ZAM_LIST_LIMIT_MAX)
		want = ZAM_LIST_LIMIT_MAX;
	cap_alloc = want ? want : (r->cap ? r->cap : 1);
	slice = calloc(cap_alloc, sizeof(*slice));
	if (!slice)
		return -1;
	pthread_rwlock_rdlock(&r->lock);
	for (i = r->written - r->used; i < r->written; i++) {
		const struct zam_rec *rec = &r->recs[i % r->cap];

		if (!record_matches(rec, e, q))
			continue;
		if (want && (total < q->offset ||
			     total - q->offset >= want)) {
			total++;
			last_seq = rec->seq;
			have_last = 1;
			continue;
		}
		if (copied < cap_alloc) {
			slice[copied++] = *rec;
			last_copied = rec->seq;
			have_copied = 1;
		}
		total++;
		last_seq = rec->seq;
		have_last = 1;
	}
	pthread_rwlock_unlock(&r->lock);
	out->recs = slice;
	out->total = total;
	out->returned = copied;
	out->offset = q->offset;
	if (have_copied)
		out->next_seq = last_copied + 1;
	else if (have_last)
		out->next_seq = last_seq + 1;
	else
		out->next_seq = q->since_seq;
	out->has_more = ((uint64_t)q->offset + copied) < total;
	return 0;
}

void zam_selection_free(struct zam_selection *s)
{
	if (!s)
		return;
	free(s->recs);
	s->recs = NULL;
	s->returned = 0;
}

/* ------------------------------------------------------------ JSON builder */

struct zam_sb {
	char *buf;
	size_t len;
	size_t cap;
	int oom;
};

static void sb_reserve(struct zam_sb *sb, size_t extra)
{
	size_t need, cap;
	char *nb;

	if (sb->oom)
		return;
	need = sb->len + extra + 1;
	if (need <= sb->cap)
		return;
	cap = sb->cap ? sb->cap : 256;
	while (cap < need) {
		if (cap > (1u << 20)) {
			sb->oom = 1;
			return;
		}
		cap *= 2;
	}
	nb = realloc(sb->buf, cap);
	if (!nb) {
		sb->oom = 1;
		return;
	}
	sb->buf = nb;
	sb->cap = cap;
}

static void sb_putn(struct zam_sb *sb, const char *s, size_t n)
{
	sb_reserve(sb, n);
	if (sb->oom)
		return;
	memcpy(sb->buf + sb->len, s, n);
	sb->len += n;
	sb->buf[sb->len] = '\0';
}

static void sb_puts(struct zam_sb *sb, const char *s)
{
	sb_putn(sb, s, strlen(s));
}

static void sb_putc(struct zam_sb *sb, char c)
{
	sb_putn(sb, &c, 1);
}

static void sb_printf(struct zam_sb *sb, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void sb_printf(struct zam_sb *sb, const char *fmt, ...)
{
	char tmp[256];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(tmp)) {
		sb->oom = 1;
		return;
	}
	sb_putn(sb, tmp, (size_t)n);
}

/* Validate one UTF-8 sequence at p and return its length, or 0 when the bytes
 * are not valid UTF-8 (they are then escaped as \u00XX by the JSON writer). */
static size_t sb_utf8_seq_len(const unsigned char *p)
{
	unsigned int cp;
	size_t n;
	size_t i;

	if (p[0] < 0x80)
		return 1;
	if ((p[0] & 0xe0) == 0xc0) {
		n = 2;
		cp = p[0] & 0x1f;
	} else if ((p[0] & 0xf0) == 0xe0) {
		n = 3;
		cp = p[0] & 0x0f;
	} else if ((p[0] & 0xf8) == 0xf0) {
		n = 4;
		cp = p[0] & 0x07;
	} else {
		return 0;
	}
	for (i = 1; i < n; i++) {
		if ((p[i] & 0xc0) != 0x80)
			return 0;
		cp = (cp << 6) | (p[i] & 0x3f);
	}
	if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) ||
	    (n == 4 && cp < 0x10000))
		return 0;
	if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
		return 0;
	return n;
}

static void sb_json_string(struct zam_sb *sb, const char *s)
{
	const unsigned char *p;

	sb_putc(sb, '"');
	if (s) {
		for (p = (const unsigned char *)s; *p; p++) {
			switch (*p) {
			case '"':
				sb_puts(sb, "\\\"");
				continue;
			case '\\':
				sb_puts(sb, "\\\\");
				continue;
			case '\n':
				sb_puts(sb, "\\n");
				continue;
			case '\r':
				sb_puts(sb, "\\r");
				continue;
			case '\t':
				sb_puts(sb, "\\t");
				continue;
			case '\b':
				sb_puts(sb, "\\b");
				continue;
			case '\f':
				sb_puts(sb, "\\f");
				continue;
			default:
				break;
			}
			if (*p < 0x20) {
				sb_printf(sb, "\\u%04x", *p);
			} else if (*p < 0x7f) {
				sb_putc(sb, (char)*p);
			} else {
				size_t n = sb_utf8_seq_len(p);

				if (n > 1) {
					sb_putn(sb, (const char *)p, n);
					p += n - 1;
				} else {
					/* keep arbitrary kernel bytes from
					 * breaking the JSON parser */
					sb_printf(sb, "\\u%04x", *p);
				}
			}
		}
	}
	sb_putc(sb, '"');
}

static void sb_field(struct zam_sb *sb, bool *first, const char *name)
{
	if (!*first)
		sb_putc(sb, ',');
	*first = false;
	sb_json_string(sb, name);
	sb_putc(sb, ':');
}

static void sb_str_field(struct zam_sb *sb, bool *first, const char *name,
			 const char *val)
{
	sb_field(sb, first, name);
	sb_json_string(sb, val);
}

static void sb_u64_field(struct zam_sb *sb, bool *first, const char *name,
			 uint64_t val)
{
	sb_field(sb, first, name);
	sb_printf(sb, "%" PRIu64, val);
}

static void sb_bool_field(struct zam_sb *sb, bool *first, const char *name,
			  int val)
{
	sb_field(sb, first, name);
	sb_puts(sb, val ? "true" : "false");
}

static char *sb_steal(struct zam_sb *sb)
{
	char *ret;

	if (sb->oom || !sb->buf) {
		free(sb->buf);
		return NULL;
	}
	ret = sb->buf;
	sb->buf = NULL;
	return ret;
}

static void json_record(struct zam_sb *sb, const struct zam_rec *rec,
			const struct zam_enrich *e, const struct zam_cfg *cfg)
{
	char mac[24], ip[64], rip[64], tbuf[32];

	(void)cfg; /* live RPC is never masked */
	char host[ZAM_HOST_MAX];
	const char *alias, *hostname, *app_name;
	uint32_t cat_id;
	bool first = true;

	alias = zam_enrich_alias(e, rec->mac);
	hostname = zam_enrich_hostname(e, rec->mac);
	copy_str(host, sizeof(host), hostname ? hostname : "");
	/* mask_mac/mask_ip are export-only; live RPC must stay actionable. */
	zam_format_mac_masked(rec->mac, 0, mac, sizeof(mac));
	zam_format_addr(rec->saddr, rec->family, 0, ip, sizeof(ip));
	zam_format_addr(rec->daddr, rec->family, 0, rip, sizeof(rip));
	zam_format_time(rec->wall_ns, tbuf, sizeof(tbuf));
	app_name = zam_enrich_app_name(e, rec->app_id);
	cat_id = record_cat_id(e, rec);

	sb_putc(sb, '{');
	sb_u64_field(sb, &first, "seq", rec->seq);
	sb_u64_field(sb, &first, "ts_ns", rec->wall_ns);
	sb_u64_field(sb, &first, "mono_ns", rec->mono_ns);
	sb_str_field(sb, &first, "time", tbuf);
	sb_str_field(sb, &first, "mac", mac);
	sb_str_field(sb, &first, "ip", ip);
	sb_str_field(sb, &first, "hostname", host);
	sb_str_field(sb, &first, "alias", alias ? alias : "");
	sb_str_field(sb, &first, "proto", zam_proto_name(rec->proto));
	sb_str_field(sb, &first, "family", zam_family_name(rec->family));
	sb_u64_field(sb, &first, "sport", rec->sport);
	sb_u64_field(sb, &first, "dport", rec->dport);
	sb_str_field(sb, &first, "remote_ip", rip);
	sb_u64_field(sb, &first, "remote_port", rec->dport);
	sb_str_field(sb, &first, "domain", rec->domain);
	sb_str_field(sb, &first, "engine", zam_engine_name(rec->engine));
	sb_u64_field(sb, &first, "app_id", rec->app_id);
	sb_str_field(sb, &first, "app_name", app_name ? app_name : "");
	sb_u64_field(sb, &first, "cat_id", cat_id);
	sb_str_field(sb, &first, "cat_name", zam_cat_name(cat_id));
	sb_u64_field(sb, &first, "group_id", rec->group_id);
	sb_field(sb, &first, "group");
	if (rec->group_id) {
		sb_printf(sb, "\"G%u\"", rec->group_id);
	} else {
		sb_puts(sb, "\"\"");
	}
	sb_str_field(sb, &first, "action", zam_action_name(rec->action));
	sb_u64_field(sb, &first, "flags", rec->flags);
	sb_bool_field(sb, &first, "hw_offload",
		      !!(rec->flags & ZTE_SQM_AUDIT_F_HW_OFFLOAD));
	sb_bool_field(sb, &first, "truncated", rec->truncated);
	sb_u64_field(sb, &first, "bytes", rec->bytes);
	sb_u64_field(sb, &first, "pkts", rec->pkts);
	sb_putc(sb, '}');
}

char *zam_json_record_line(const struct zam_rec *rec,
			   const struct zam_enrich *e,
			   const struct zam_cfg *cfg)
{
	struct zam_sb sb = { 0 };

	if (!rec)
		return NULL;
	json_record(&sb, rec, e, cfg);
	return sb_steal(&sb);
}

char *zam_json_status(const struct zam_ring_stats *st, const struct zam_cfg *cfg,
		      int available, const struct zam_persist_status *persist)
{
	struct zam_sb sb = { 0 };
	bool first = true;
	uint64_t dropped, evicted;

	if (!st || !cfg)
		return NULL;
	dropped = st->missed;
	evicted = st->kernel_dropped > st->overwritten ?
			st->kernel_dropped : st->overwritten;
	sb_putc(&sb, '{');
	sb_bool_field(&sb, &first, "running", !!(cfg->enabled));
	sb_str_field(&sb, &first, "engine",
		     cfg->enabled ? "kernel_sni+p1" : "disabled");
	sb_str_field(&sb, &first, "version", ZTE_AUDIT_VERSION);
	sb_bool_field(&sb, &first, "available", !!available);
	sb_bool_field(&sb, &first, "hw_offload", st->hw_seen > 0);
	sb_bool_field(&sb, &first, "quic", !!cfg->quic);
	sb_field(&sb, &first, "ring");
	sb_putc(&sb, '{');
	{
		bool f2 = true;

		sb_u64_field(&sb, &f2, "size", st->size);
		sb_u64_field(&sb, &f2, "used", st->used);
		sb_u64_field(&sb, &f2, "head_seq", st->head_seq);
		sb_u64_field(&sb, &f2, "dropped", dropped);
		sb_u64_field(&sb, &f2, "evicted", evicted);
		sb_u64_field(&sb, &f2, "missed", st->missed);
		sb_u64_field(&sb, &f2, "sampled", st->sampled);
		sb_u64_field(&sb, &f2, "update_hits", st->update_hits);
		sb_u64_field(&sb, &f2, "update_missed", st->update_missed);
	}
	sb_putc(&sb, '}');
	sb_field(&sb, &first, "parse");
	sb_putc(&sb, '{');
	{
		bool f2 = true;

		sb_u64_field(&sb, &f2, "tls", st->engine_counts[0]);
		sb_u64_field(&sb, &f2, "http", st->engine_counts[1]);
		sb_u64_field(&sb, &f2, "dns", st->engine_counts[2]);
		sb_u64_field(&sb, &f2, "quic_meta", st->engine_counts[3]);
		sb_u64_field(&sb, &f2, "quic_sni", st->engine_counts[4]);
		sb_u64_field(&sb, &f2, "quic",
			     st->engine_counts[3] + st->engine_counts[4]);
		sb_u64_field(&sb, &f2, "unknown", st->engine_counts[5]);
	}
	sb_putc(&sb, '}');
	sb_u64_field(&sb, &first, "updated_ns", st->last_update_ns);
	sb_field(&sb, &first, "coverage");
	sb_putc(&sb, '{');
	{
		bool f2 = true;

		sb_u64_field(&sb, &f2, "sampled", st->sampled);
		sb_u64_field(&sb, &f2, "with_domain", st->with_domain);
	}
	sb_putc(&sb, '}');
	sb_field(&sb, &first, "quic_sampler");
	sb_putc(&sb, '{');
	{
		bool f2 = true;

		sb_u64_field(&sb, &f2, "samples", st->quic_samples);
		sb_u64_field(&sb, &f2, "decoded", st->quic_decoded);
		sb_u64_field(&sb, &f2, "failed", st->quic_failed);
	}
	sb_putc(&sb, '}');
	sb_field(&sb, &first, "persist");
	sb_putc(&sb, '{');
	{
		bool f2 = true;

		sb_bool_field(&sb, &f2, "enabled",
			      persist ? persist->enabled : !!cfg->persist);
		sb_u64_field(&sb, &f2, "retain_days",
			     persist ? (uint64_t)persist->retain_days :
				       (uint64_t)cfg->retain_days);
		sb_u64_field(&sb, &f2, "max_mb",
			     persist ? (uint64_t)persist->max_mb :
				       (uint64_t)cfg->max_mb);
		sb_u64_field(&sb, &f2, "records",
			     persist ? persist->records : 0);
		sb_u64_field(&sb, &f2, "files", persist ? persist->files : 0);
		sb_u64_field(&sb, &f2, "bytes", persist ? persist->bytes : 0);
		sb_u64_field(&sb, &f2, "dropped",
			     persist ? persist->dropped : 0);
		sb_u64_field(&sb, &f2, "errors", persist ? persist->errors : 0);
		sb_u64_field(&sb, &f2, "last_write_ns",
			     persist ? persist->last_write_ns : 0);
		sb_str_field(&sb, &f2, "dir", persist ? persist->dir : "");
		sb_str_field(&sb, &f2, "last_error",
			     persist ? persist->last_error : "");
	}
	sb_putc(&sb, '}');
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

char *zam_json_list(const struct zam_selection *sel, const struct zam_enrich *e,
		    const struct zam_cfg *cfg)
{
	struct zam_sb sb = { 0 };
	bool first = true;
	uint32_t i;

	if (!sel)
		return NULL;
	sb_putc(&sb, '{');
	sb_u64_field(&sb, &first, "total", sel->total);
	sb_field(&sb, &first, "records");
	sb_putc(&sb, '[');
	for (i = 0; i < sel->returned; i++) {
		if (i)
			sb_putc(&sb, ',');
		json_record(&sb, &sel->recs[i], e, cfg);
	}
	sb_putc(&sb, ']');
	sb_u64_field(&sb, &first, "next_seq", sel->next_seq);
	sb_bool_field(&sb, &first, "has_more", sel->has_more);
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

struct dev_app_acc {
	uint32_t key;		/* app_id, or 0x10000 | cat_id when app_id == 0 */
	uint32_t count;
};

struct dev_domain_acc {
	char name[ZAM_DOMAIN_MAX];
	uint32_t count;
};

struct dev_hw {
	uint64_t rx_bytes;
	uint64_t tx_bytes;
	uint64_t rx_pkts;
	uint64_t tx_pkts;
	uint32_t idle_sec;
};

struct dev_acc {
	uint8_t mac[6];
	uint32_t count;
	uint64_t last_ns;
	uint8_t ip[16];
	uint8_t ip_family;
	uint8_t has_ip;
	struct dev_hw hw;
	struct dev_app_acc apps[ZAM_DEV_TOPS];
	uint8_t n_apps;
	struct dev_domain_acc domains[ZAM_DEV_TOPS];
	uint8_t n_domains;
};

static int dom_acc_cmp(const void *a, const void *b)
{
	const struct dev_domain_acc *da = a;
	const struct dev_domain_acc *db = b;
	int c;

	if (da->count != db->count)
		return da->count < db->count ? 1 : -1;
	c = strcmp(da->name, db->name);
	return c;
}

/*
 * Per-terminal view: audit ring aggregation (record count / last seen / top
 * applications / top domains) merged with the read-only SQM statistics from
 * "sqm-npu-ctl mac-snap" when available (hardware rx/tx bytes+packets, per app
 * hits/bytes/queue).  SQM is the accounting owner (dedupe decision 2026-12-11,
 * see 02-daemon.md section 13); the audit daemon never recomputes traffic and
 * keeps working with an empty/absent SQM snapshot (degraded: no hw fields).
 * The OAF app_id -> app_name/cat_name mapping still comes from
 * /tmp/run/sqm-npu-apps.map (missing dump only degrades the labels).
 */
static int dev_cmp(const void *a, const void *b)
{
	const struct dev_acc *da = a;
	const struct dev_acc *db = b;
	uint64_t ha = da->hw.rx_bytes + da->hw.tx_bytes;
	uint64_t hb = db->hw.rx_bytes + db->hw.tx_bytes;

	if (da->count != db->count)
		return da->count < db->count ? 1 : -1;
	if (ha != hb)
		return ha < hb ? 1 : -1;
	return memcmp(da->mac, db->mac, 6);
}

struct dev_app_merged {
	uint32_t key;
	uint32_t count;		/* audit ring hits */
	uint32_t hits;		/* SQM app hits */
	uint64_t bytes;		/* SQM app bytes */
	uint32_t active_sec;	/* SQM app active seconds (max over clients) */
	uint8_t queue;
	char name[ZAM_NAME_MAX * 2];
	char cat[ZAM_NAME_MAX];
};

#define ZAM_MERGED_APPS (ZAM_DEV_TOPS + ZAM_SQM_APPS_PER_CLIENT)

static int merged_app_cmp(const void *a, const void *b)
{
	const struct dev_app_merged *aa = a;
	const struct dev_app_merged *ab = b;

	if (aa->bytes != ab->bytes)
		return aa->bytes < ab->bytes ? 1 : -1;
	if (aa->count != ab->count)
		return aa->count < ab->count ? 1 : -1;
	return strcmp(aa->name, ab->name);
}

static void app_label_from_audit(const struct zam_enrich *e, uint32_t key,
				 char *name, size_t nlen, char *cat, size_t clen)
{
	uint32_t cat_id = key & 0xffffu;

	if (key & 0x10000u) {
		copy_str(name, nlen, zam_cat_name(cat_id));
		copy_str(cat, clen, zam_cat_name(cat_id));
		return;
	}
	{
		const char *an = zam_enrich_app_name(e, key);

		copy_str(cat, clen,
			 zam_cat_name(zam_enrich_app_cat(e, key)));
		if (an && *an)
			copy_str(name, nlen, an);
		else
			copy_str(name, nlen, cat);
	}
}

static char *json_devices_impl(struct zam_ring *r, const struct zam_enrich *e,
			       const struct zam_cfg *cfg,
			       const struct zam_sqm_snapshot *sqm)
{
	static const uint8_t zero_addr[16] = { 0 };

	(void)cfg; /* live device view is never masked */
	struct dev_acc *devs = NULL;
	uint32_t n_devs = 0;
	struct zam_sb sb = { 0 };
	bool first = true;
	uint64_t i;
	uint32_t di;
	int sqm_ok = (sqm && sqm->valid) ? 1 : 0;

	if (!r)
		return NULL;
	devs = calloc(ZAM_MAX_DEVICES, sizeof(*devs));
	if (!devs)
		return NULL;
	pthread_rwlock_rdlock(&r->lock);
	for (i = r->written - r->used; i < r->written; i++) {
		const struct zam_rec *rec = &r->recs[i % r->cap];
		struct dev_acc *d = NULL;
		uint32_t k;

		for (k = 0; k < n_devs; k++) {
			if (!memcmp(devs[k].mac, rec->mac, 6)) {
				d = &devs[k];
				break;
			}
		}
		if (!d) {
			if (n_devs >= ZAM_MAX_DEVICES)
				continue;
			d = &devs[n_devs++];
			memcpy(d->mac, rec->mac, 6);
		}
		d->count++;
		if (rec->wall_ns > d->last_ns)
			d->last_ns = rec->wall_ns;
		if (!d->has_ip && memcmp(rec->saddr, zero_addr, 16)) {
			memcpy(d->ip, rec->saddr, 16);
			d->ip_family = rec->family;
			d->has_ip = 1;
		}
		{
			uint32_t cat = record_cat_id(e, rec);
			uint32_t key = rec->app_id ? rec->app_id :
						     (0x10000u | cat);
			uint32_t ai;

			for (ai = 0; ai < d->n_apps; ai++) {
				if (d->apps[ai].key == key) {
					d->apps[ai].count++;
					break;
				}
			}
			if (ai == d->n_apps && d->n_apps < ZAM_DEV_TOPS) {
				d->apps[d->n_apps].key = key;
				d->apps[d->n_apps].count = 1;
				d->n_apps++;
			}
		}
		if (rec->domain[0]) {
			uint32_t dn;

			for (dn = 0; dn < d->n_domains; dn++) {
				if (!strcmp(d->domains[dn].name, rec->domain)) {
					d->domains[dn].count++;
					break;
				}
			}
			if (dn == d->n_domains && d->n_domains < ZAM_DEV_TOPS) {
				copy_str(d->domains[d->n_domains].name,
					 sizeof(d->domains[d->n_domains].name),
					 rec->domain);
				d->domains[d->n_domains].count = 1;
				d->n_domains++;
			}
		}
	}
	pthread_rwlock_unlock(&r->lock);

	/* Add SQM-only clients (no audit record in the ring) so that the device
	 * profile is still useful right after SQM/audit startup. */
	if (sqm_ok) {
		uint32_t ci;

		for (ci = 0; ci < sqm->n_clients && n_devs < ZAM_MAX_DEVICES;
		     ci++) {
			const struct zam_sqm_client *sc = &sqm->clients[ci];
			uint32_t k;

			for (k = 0; k < n_devs; k++)
				if (!memcmp(devs[k].mac, sc->mac, 6))
					break;
			if (k != n_devs)
				continue;
			memcpy(devs[n_devs].mac, sc->mac, 6);
			n_devs++;
		}
	}

	/* Bind the SQM client stats (memory only, no ownership). */
	for (di = 0; di < n_devs; di++) {
		const struct zam_sqm_client *sc =
			sqm_ok ? zam_sqm_client_by_mac(sqm, devs[di].mac) : NULL;

		if (!sc)
			continue;
		devs[di].hw.rx_bytes = sc->rx_bytes;
		devs[di].hw.tx_bytes = sc->tx_bytes;
		devs[di].hw.rx_pkts = sc->rx_pkts;
		devs[di].hw.tx_pkts = sc->tx_pkts;
		devs[di].hw.idle_sec = sc->idle_sec;
		if (!devs[di].has_ip && sc->ip[0]) {
			struct in_addr in4;
			struct in6_addr in6;

			if (inet_pton(AF_INET6, sc->ip, &in6) == 1) {
				memcpy(devs[di].ip, in6.s6_addr, 16);
				devs[di].ip_family = 6;
				devs[di].has_ip = 1;
			} else if (inet_pton(AF_INET, sc->ip, &in4) == 1) {
				memcpy(devs[di].ip, &in4.s_addr, 4);
				devs[di].ip_family = 4;
				devs[di].has_ip = 1;
			}
		}
	}

	qsort(devs, n_devs, sizeof(*devs), dev_cmp);
	sb_putc(&sb, '{');
	sb_str_field(&sb, &first, "source",
		     sqm_ok ? "audit+sqm-readonly" : "audit");
	sb_bool_field(&sb, &first, "sqm_enabled",
		      sqm ? sqm->sqm_enabled : 0);
	sb_bool_field(&sb, &first, "sqm_available",
		      sqm_ok ? sqm->available : 0);
	sb_field(&sb, &first, "devices");
	sb_putc(&sb, '[');
	for (di = 0; di < n_devs; di++) {
		struct dev_acc *d = &devs[di];
		const struct zam_sqm_client *sc =
			sqm_ok ? zam_sqm_client_by_mac(sqm, d->mac) : NULL;
		struct dev_app_merged mapps[ZAM_MERGED_APPS];
		uint32_t nm = 0;
		char mac[24], ip[64], host[ZAM_HOST_MAX];
		const char *alias;
		const char *hostname;
		bool f2 = true;
		uint32_t k;

		memset(mapps, 0, sizeof(mapps));
		if (di)
			sb_putc(&sb, ',');
		/* live device view stays unmasked (rename/filter need real ids) */
		zam_format_mac_masked(d->mac, 0, mac, sizeof(mac));
		zam_format_addr(d->ip, d->ip_family, 0, ip, sizeof(ip));
		hostname = zam_enrich_hostname(e, d->mac);
		alias = zam_enrich_alias(e, d->mac);
		copy_str(host, sizeof(host), hostname ? hostname : "");

		for (k = 0; k < d->n_apps && nm < ZAM_MERGED_APPS; k++) {
			mapps[nm].key = d->apps[k].key;
			mapps[nm].count = d->apps[k].count;
			app_label_from_audit(e, d->apps[k].key, mapps[nm].name,
					     sizeof(mapps[nm].name),
					     mapps[nm].cat,
					     sizeof(mapps[nm].cat));
			nm++;
		}
		if (sc) {
			uint32_t a;

			for (a = 0; a < sc->n_apps && nm < ZAM_MERGED_APPS; a++) {
				const struct zam_sqm_app *ap = &sc->apps[a];
				const struct zam_sqm_app_name *an;
				uint32_t key = ap->app_id ? ap->app_id :
					   (0x10000u | ap->cat_id);
				uint32_t mi;

				an = zam_sqm_find_app(sqm, ap->app_id,
						      ap->cat_id);
				for (mi = 0; mi < nm; mi++)
					if (mapps[mi].key == key)
						break;
				if (mi == nm) {
					mapps[nm].key = key;
					if (an)
						copy_str(mapps[nm].name,
							 sizeof(mapps[nm].name),
							 an->name);
					else
						snprintf(mapps[nm].name,
							 sizeof(mapps[nm].name),
							 "应用#%u",
							 ap->app_id);
					if (an)
						copy_str(mapps[nm].cat,
							 sizeof(mapps[nm].cat),
							 an->cat);
					else
						copy_str(mapps[nm].cat,
							 sizeof(mapps[nm].cat),
							 zam_cat_name(
								ap->cat_id));
					nm++;
				}
				mapps[mi].hits += ap->hits;
				mapps[mi].bytes += ap->bytes;
				if (ap->active_sec > mapps[mi].active_sec)
					mapps[mi].active_sec = ap->active_sec;
				mapps[mi].queue = ap->queue;
			}
		}
		qsort(mapps, nm, sizeof(mapps[0]), merged_app_cmp);
		if (nm > ZAM_DEV_TOPS)
			nm = ZAM_DEV_TOPS;
		qsort(d->domains, d->n_domains, sizeof(d->domains[0]),
		      dom_acc_cmp);
		sb_putc(&sb, '{');
		sb_str_field(&sb, &f2, "mac", mac);
		sb_str_field(&sb, &f2, "ip", ip);
		sb_str_field(&sb, &f2, "hostname", host);
		sb_str_field(&sb, &f2, "alias", alias ? alias : "");
		sb_u64_field(&sb, &f2, "seen_ns", d->last_ns);
		sb_u64_field(&sb, &f2, "count", d->count);
		sb_u64_field(&sb, &f2, "rx_bytes", d->hw.rx_bytes);
		sb_u64_field(&sb, &f2, "tx_bytes", d->hw.tx_bytes);
		sb_u64_field(&sb, &f2, "rx_pkts", d->hw.rx_pkts);
		sb_u64_field(&sb, &f2, "tx_pkts", d->hw.tx_pkts);
		sb_u64_field(&sb, &f2, "idle_sec", d->hw.idle_sec);
		sb_field(&sb, &f2, "apps");
		sb_putc(&sb, '[');
		for (k = 0; k < nm; k++) {
			bool f3 = true;

			if (k)
				sb_putc(&sb, ',');
			sb_putc(&sb, '{');
			sb_str_field(&sb, &f3, "name", mapps[k].name);
			sb_str_field(&sb, &f3, "cat", mapps[k].cat);
			sb_u64_field(&sb, &f3, "count", mapps[k].count);
			sb_u64_field(&sb, &f3, "hits", mapps[k].hits);
			sb_u64_field(&sb, &f3, "bytes", mapps[k].bytes);
			sb_u64_field(&sb, &f3, "queue", mapps[k].queue);
			sb_u64_field(&sb, &f3, "active_sec",
				     mapps[k].active_sec);
			sb_putc(&sb, '}');
		}
		sb_putc(&sb, ']');
		sb_field(&sb, &f2, "domains");
		sb_putc(&sb, '[');
		for (k = 0; k < d->n_domains; k++) {
			bool f3 = true;

			if (k)
				sb_putc(&sb, ',');
			sb_putc(&sb, '{');
			sb_str_field(&sb, &f3, "name", d->domains[k].name);
			sb_u64_field(&sb, &f3, "count", d->domains[k].count);
			sb_putc(&sb, '}');
		}
		sb_putc(&sb, ']');
		sb_putc(&sb, '}');
	}
	sb_putc(&sb, ']');
	sb_putc(&sb, '}');
	free(devs);
	return sb_steal(&sb);
}

char *zam_json_devices(struct zam_ring *r, const struct zam_enrich *e,
		       const struct zam_cfg *cfg)
{
	return json_devices_impl(r, e, cfg, NULL);
}

char *zam_json_devices_sqm(struct zam_ring *r, const struct zam_enrich *e,
			   const struct zam_cfg *cfg,
			   const struct zam_sqm_snapshot *sqm)
{
	return json_devices_impl(r, e, cfg, sqm);
}

/* --------------------------------------------------------------- SQM rank */

int zam_date_valid(const char *ymd)
{
	static const int md[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30,
				    31, 30, 31 };
	int year, mon, day, i;

	if (!ymd || strlen(ymd) != 10 || ymd[4] != '-' || ymd[7] != '-')
		return 0;
	for (i = 0; i < 10; i++) {
		if (i == 4 || i == 7)
			continue;
		if (ymd[i] < '0' || ymd[i] > '9')
			return 0;
	}
	year = (ymd[0] - '0') * 1000 + (ymd[1] - '0') * 100 +
	       (ymd[2] - '0') * 10 + (ymd[3] - '0');
	mon = (ymd[5] - '0') * 10 + (ymd[6] - '0');
	day = (ymd[8] - '0') * 10 + (ymd[9] - '0');
	if (year < 1970 || year > 2100 || mon < 1 || mon > 12 || day < 1)
		return 0;
	if (mon == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
		if (day > 29)
			return 0;
	} else if (day > md[mon - 1]) {
		return 0;
	}
	return 1;
}



struct rank_app_acc {
	uint32_t key;		/* app_id, or 0x10000 | cat_id */
	uint32_t clients;
	uint32_t hits;
	uint32_t active_sec;
	uint64_t bytes;
	uint8_t queue;
	char name[ZAM_NAME_MAX];
	char cat[ZAM_NAME_MAX];
};

static int rank_app_cmp(const void *a, const void *b)
{
	const struct rank_app_acc *aa = a;
	const struct rank_app_acc *ab = b;

	if (aa->bytes != ab->bytes)
		return aa->bytes < ab->bytes ? 1 : -1;
	if (aa->hits != ab->hits)
		return aa->hits < ab->hits ? 1 : -1;
	return strcmp(aa->name, ab->name);
}

char *zam_json_rank(const struct zam_sqm_snapshot *sqm, uint32_t limit,
		    const char *from, const char *to)
{
	struct rank_app_acc *apps = NULL;
	uint64_t qbytes[16];
	uint32_t qapps[16];
	uint32_t n_q = 16;
	uint32_t n_apps = 0;
	uint32_t i, k;
	struct zam_sb sb = { 0 };
	bool first = true;
	int valid = (sqm && sqm->valid) ? 1 : 0;

	if (limit == 0)
		limit = 10;
	if (limit > 50)
		limit = 50;
	memset(qbytes, 0, sizeof(qbytes));
	memset(qapps, 0, sizeof(qapps));
	apps = calloc(ZAM_SQM_MAX_APP_NAMES + 13, sizeof(*apps));
	if (!apps)
		return NULL;

	if (valid) {
		for (i = 0; i < sqm->n_clients; i++) {
			const struct zam_sqm_client *cl = &sqm->clients[i];

			for (k = 0; k < cl->n_apps; k++) {
				const struct zam_sqm_app *ap = &cl->apps[k];
				const struct zam_sqm_app_name *an;
				uint32_t key = ap->app_id ? ap->app_id :
					   (0x10000u | ap->cat_id);
				uint32_t mi;

				for (mi = 0; mi < n_apps; mi++)
					if (apps[mi].key == key)
						break;
				if (mi == n_apps) {
					an = zam_sqm_find_app(sqm, ap->app_id,
							      ap->cat_id);
					if (n_apps >= ZAM_SQM_MAX_APP_NAMES + 13)
						break;
					apps[mi].key = key;
					if (an) {
						copy_str(apps[mi].name,
							 sizeof(apps[mi].name),
							 an->name);
						copy_str(apps[mi].cat,
							 sizeof(apps[mi].cat),
							 an->cat);
					} else {
						snprintf(apps[mi].name,
							 sizeof(apps[mi].name),
							 "应用#%u",
							 ap->app_id);
						copy_str(apps[mi].cat,
							 sizeof(apps[mi].cat),
							 zam_cat_name(
								ap->cat_id));
					}
					n_apps++;
				}
				apps[mi].bytes += ap->bytes;
				apps[mi].hits += ap->hits;
				if (ap->active_sec > apps[mi].active_sec)
					apps[mi].active_sec = ap->active_sec;
				apps[mi].clients++;
				apps[mi].queue = ap->queue;
				if (ap->queue < n_q) {
					qbytes[ap->queue] += ap->bytes;
					qapps[ap->queue]++;
				}
			}
		}
	}
	qsort(apps, n_apps, sizeof(*apps), rank_app_cmp);

	sb_putc(&sb, '{');
	sb_str_field(&sb, &first, "source", "sqm-readonly");
	sb_bool_field(&sb, &first, "sqm_enabled",
		      sqm ? sqm->sqm_enabled : 0);
	sb_bool_field(&sb, &first, "available", valid ? sqm->available : 0);
	sb_u64_field(&sb, &first, "updated_ns",
		     (sqm && valid) ? sqm->updated_ns : 0);
	sb_u64_field(&sb, &first, "generated_ns", zam_real_ns_now());
	sb_str_field(&sb, &first, "window",
		     (from && *from) ? "range" : "today");
	sb_str_field(&sb, &first, "from", (from && *from) ? from : "");
	sb_str_field(&sb, &first, "to", (to && *to) ? to : "");
	sb_u64_field(&sb, &first, "clients",
		     valid ? sqm->n_clients : 0);
	sb_field(&sb, &first, "apps");
	sb_putc(&sb, '[');
	for (i = 0; i < n_apps && i < limit; i++) {
		bool f2 = true;

		if (i)
			sb_putc(&sb, ',');
		sb_putc(&sb, '{');
		sb_u64_field(&sb, &f2, "app_id", apps[i].key & 0xffffu);
		sb_str_field(&sb, &f2, "name", apps[i].name);
		sb_str_field(&sb, &f2, "cat", apps[i].cat);
		sb_u64_field(&sb, &f2, "queue", apps[i].queue);
		sb_u64_field(&sb, &f2, "bytes", apps[i].bytes);
		sb_u64_field(&sb, &f2, "hits", apps[i].hits);
		sb_u64_field(&sb, &f2, "active_sec", apps[i].active_sec);
		sb_u64_field(&sb, &f2, "clients", apps[i].clients);
		sb_putc(&sb, '}');
	}
	sb_putc(&sb, ']');
	sb_field(&sb, &first, "queues");
	sb_putc(&sb, '[');
	{
		uint32_t q;
		bool fq = true;

		for (q = 0; q < n_q; q++) {
			if (!qbytes[q])
				continue;
			if (!fq)
				sb_putc(&sb, ',');
			fq = false;
			{
				bool f2 = true;

				sb_putc(&sb, '{');
				sb_u64_field(&sb, &f2, "queue", q);
				sb_u64_field(&sb, &f2, "bytes", qbytes[q]);
				sb_u64_field(&sb, &f2, "apps", qapps[q]);
				sb_putc(&sb, '}');
			}
		}
	}
	sb_putc(&sb, ']');
	sb_putc(&sb, '}');
	free(apps);
	return sb_steal(&sb);
}

char *zam_json_config(const struct zam_cfg *cfg)
{
	struct zam_sb sb = { 0 };
	bool first = true;

	if (!cfg)
		return NULL;
	sb_putc(&sb, '{');
	sb_u64_field(&sb, &first, "enabled", cfg->enabled);
	sb_u64_field(&sb, &first, "sample_len", cfg->sample_len);
	sb_u64_field(&sb, &first, "poll_ms", cfg->poll_ms);
	sb_u64_field(&sb, &first, "ring_size", cfg->ring_size);
	sb_u64_field(&sb, &first, "mask_mac", cfg->mask_mac);
	sb_u64_field(&sb, &first, "mask_ip", cfg->mask_ip);
	sb_u64_field(&sb, &first, "dns_dedupe_sec", cfg->dns_dedupe_sec);
	sb_u64_field(&sb, &first, "http", cfg->http);
	sb_u64_field(&sb, &first, "tls", cfg->tls);
	sb_u64_field(&sb, &first, "dns", cfg->dns);
	sb_u64_field(&sb, &first, "quic_meta", cfg->quic_meta);
	sb_u64_field(&sb, &first, "quic", cfg->quic);
	sb_u64_field(&sb, &first, "persist", cfg->persist);
	sb_u64_field(&sb, &first, "retain_days", cfg->retain_days);
	sb_u64_field(&sb, &first, "max_mb", cfg->max_mb);
	sb_u64_field(&sb, &first, "enable_mask",
		     zam_cfg_engine_mask(cfg));
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

char *zam_json_export(const char *path, uint32_t rows)
{
	struct zam_sb sb = { 0 };
	bool first = true;

	if (!path)
		return NULL;
	sb_putc(&sb, '{');
	sb_str_field(&sb, &first, "path", path);
	sb_u64_field(&sb, &first, "rows", rows);
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

char *zam_json_ok(void)
{
	struct zam_sb sb = { 0 };

	sb_puts(&sb, "{\"ok\":true}");
	return sb_steal(&sb);
}

char *zam_json_clear_result(uint32_t cleared)
{
	struct zam_sb sb = { 0 };
	bool first = true;

	sb_putc(&sb, '{');
	sb_bool_field(&sb, &first, "ok", 1);
	sb_u64_field(&sb, &first, "cleared", cleared);
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

char *zam_json_rename_result(const char *mac, const char *name)
{
	struct zam_sb sb = { 0 };
	bool first = true;

	sb_putc(&sb, '{');
	sb_bool_field(&sb, &first, "ok", 1);
	sb_str_field(&sb, &first, "mac", mac ? mac : "");
	sb_str_field(&sb, &first, "name", name ? name : "");
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

char *zam_json_err(const char *msg)
{
	struct zam_sb sb = { 0 };
	bool first = true;

	sb_putc(&sb, '{');
	sb_bool_field(&sb, &first, "ok", 0);
	sb_str_field(&sb, &first, "error", msg ? msg : "error");
	sb_putc(&sb, '}');
	return sb_steal(&sb);
}

/* ------------------------------------------------------------ CSV export */

/*
 * Excel/WPS evaluate a cell as a formula when its text starts with one of
 * "= + - @ TAB CR".  Record fields come from the network (SNI/Host/QNAME,
 * hostname, app name), so exported CSV must neutralise that: prefix the cell
 * with a single quote, which spreadsheet software treats as "text marker".
 * The BOM, header and column structure stay untouched.
 */
static int csv_needs_formula_guard(const char *s)
{
	unsigned char c;

	if (!s || !*s)
		return 0;
	c = (unsigned char)s[0];
	return c == '=' || c == '+' || c == '-' || c == '@' || c == '\t' ||
	       c == '\r';
}

static void csv_field(FILE *f, const char *s)
{
	const char *p;
	int quote = 0;
	int guard;

	if (!s)
		s = "";
	guard = csv_needs_formula_guard(s);
	for (p = s; *p; p++) {
		if (*p == ',' || *p == '"' || *p == '\r' || *p == '\n') {
			quote = 1;
			break;
		}
	}
	if (!quote && !guard) {
		fputs(s, f);
		return;
	}
	fputc('"', f);
	if (guard)
		fputc('\'', f);
	for (p = s; *p; p++) {
		if (*p == '"')
			fputc('"', f);
		fputc(*p, f);
	}
	fputc('"', f);
}

static void csv_row(FILE *f, const struct zam_rec *rec, const struct zam_enrich *e,
		    const struct zam_cfg *cfg)
{
	char tbuf[32], mac[24], ip[64], rip[64], rport[16], group[16];
	const char *hostname, *app_name;
	const char *app_label;

	zam_format_time(rec->wall_ns, tbuf, sizeof(tbuf));
	zam_format_mac_masked(rec->mac, cfg ? cfg->mask_mac : 0, mac,
			      sizeof(mac));
	zam_format_addr(rec->saddr, rec->family, cfg ? cfg->mask_ip : 0, ip,
			sizeof(ip));
	zam_format_addr(rec->daddr, rec->family, cfg ? cfg->mask_ip : 0, rip,
			sizeof(rip));
	snprintf(rport, sizeof(rport), "%u", rec->dport);
	hostname = zam_enrich_hostname(e, rec->mac);
	app_name = zam_enrich_app_name(e, rec->app_id);
	if (rec->app_id && app_name && *app_name)
		app_label = app_name;
	else
		app_label = zam_cat_name(record_cat_id(e, rec));
	if (rec->group_id)
		snprintf(group, sizeof(group), "G%u", rec->group_id);
	else
		group[0] = '\0';

	csv_field(f, tbuf);
	fputc(',', f);
	csv_field(f, ip);
	fputc(',', f);
	csv_field(f, mac);
	fputc(',', f);
	csv_field(f, hostname ? hostname : "");
	fputc(',', f);
	csv_field(f, zam_proto_name(rec->proto));
	fputc(',', f);
	{
		char peer[96];

		snprintf(peer, sizeof(peer), "%s:%s", rip, rport);
		csv_field(f, peer);
	}
	fputc(',', f);
	csv_field(f, rec->domain);
	fputc(',', f);
	csv_field(f, zam_engine_name(rec->engine));
	fputc(',', f);
	csv_field(f, app_label ? app_label : "");
	fputc(',', f);
	csv_field(f, group);
	fputc(',', f);
	csv_field(f, zam_action_name(rec->action));
	fputc(',', f);
	{
		char bytes[24];

		snprintf(bytes, sizeof(bytes), "%llu",
			 (unsigned long long)rec->bytes);
		fputs(bytes, f);
	}
	fputs("\r\n", f);
}

int zam_csv_export(struct zam_ring *r, const struct zam_enrich *e,
		   const struct zam_cfg *cfg, const struct zam_query *q,
		   const char *path, uint32_t *rows)
{
	struct zam_query all;
	struct zam_selection sel;
	FILE *f;
	uint32_t i;
	int fd;
	int ret = -1;

	if (!r || !q || !path || !rows)
		return -1;
	all = *q;
	all.offset = 0;
	all.limit = 0;
	if (zam_query_select(r, e, &all, &sel) != 0)
		return -1;
	/* CONTRACT-P1 requires root-only 0600 export files; the explicit
	 * fchmod also fixes a pre-existing file created by older builds. */
	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0) {
		zam_selection_free(&sel);
		return -1;
	}
	/* The mode above only applies to newly created files; make sure an
	 * existing 0644 export is tightened as well. */
	(void)fchmod(fd, 0600);
	f = fdopen(fd, "wb");
	if (!f) {
		close(fd);
		zam_selection_free(&sel);
		return -1;
	}
	/* UTF-8 BOM so Excel opens the file as UTF-8 */
	fputs("\xef\xbb\xbf", f);
	fputs(ZAM_CSV_HEADER "\r\n", f);
	for (i = 0; i < sel.returned; i++)
		csv_row(f, &sel.recs[i], e, cfg);
	if (ferror(f))
		goto out;
	*rows = sel.returned;
	ret = 0;
out:
	if (fclose(f) != 0 && ret == 0)
		ret = -1;
	zam_selection_free(&sel);
	return ret;
}

/* -------------------------------------------------- export file management */

int zam_export_path(char *buf, size_t len, const char *dir, unsigned int pid,
		    uint32_t seq, uint64_t realtime_ns)
{
	const char *sep;
	uint64_t ts;
	int n;

	if (!buf || !len || !dir || !*dir)
		return -1;
	sep = dir[strlen(dir) - 1] == '/' ? "" : "/";
	ts = realtime_ns / 1000000000ULL;
	n = snprintf(buf, len, "%s%s%s%u-%u-%" PRIu64 "%s", dir, sep,
		     ZAM_EXPORT_PREFIX, pid, seq, ts, ZAM_EXPORT_SUFFIX);
	if (n < 0 || (size_t)n >= len)
		return -1;
	return 0;
}

struct zam_export_ent {
	char path[512];
	struct timespec mtime;
};

static int export_ent_cmp(const void *a, const void *b)
{
	const struct zam_export_ent *ea = a;
	const struct zam_export_ent *eb = b;

	if (ea->mtime.tv_sec != eb->mtime.tv_sec)
		return ea->mtime.tv_sec < eb->mtime.tv_sec ? 1 : -1;
	if (ea->mtime.tv_nsec != eb->mtime.tv_nsec)
		return ea->mtime.tv_nsec < eb->mtime.tv_nsec ? 1 : -1;
	return strcmp(ea->path, eb->path);
}

int zam_export_cleanup(const char *dir, unsigned int keep)
{
	DIR *dh;
	struct dirent *de;
	struct zam_export_ent *ents = NULL;
	size_t n = 0, cap = 0, i;
	size_t plen = strlen(ZAM_EXPORT_PREFIX);
	size_t slen = strlen(ZAM_EXPORT_SUFFIX);
	int removed = 0;
	char path[512];

	if (!dir)
		return -1;
	dh = opendir(dir);
	if (!dh)
		return -1;
	while ((de = readdir(dh)) != NULL) {
		size_t len = strlen(de->d_name);
		struct stat st;
		struct zam_export_ent *ne;
		size_t newcap;

		if (len <= plen + slen)
			continue;
		if (strncmp(de->d_name, ZAM_EXPORT_PREFIX, plen) != 0)
			continue;
		if (strcmp(de->d_name + len - slen, ZAM_EXPORT_SUFFIX) != 0)
			continue;
		if (snprintf(path, sizeof(path), "%s/%s", dir, de->d_name) >=
		    (int)sizeof(path))
			continue;
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
			continue;
		if (n == cap) {
			newcap = cap ? cap * 2 : 16;
			if (newcap > 4096)
				break; /* defensive: never scan huge directories */
			ne = realloc(ents, newcap * sizeof(*ents));
			if (!ne)
				break;
			ents = ne;
			cap = newcap;
		}
		snprintf(ents[n].path, sizeof(ents[n].path), "%s", path);
		ents[n].mtime = st.st_mtim;
		n++;
	}
	closedir(dh);
	if (n > keep) {
		qsort(ents, n, sizeof(*ents), export_ent_cmp);
		for (i = keep; i < n; i++) {
			if (unlink(ents[i].path) == 0)
				removed++;
		}
	}
	free(ents);
	return removed;
}
