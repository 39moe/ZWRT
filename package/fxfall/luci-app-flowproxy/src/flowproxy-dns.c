#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "flowproxy_npu.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define MAX_RULES		2048
#define SUFFIX_HASH_BUCKETS	4096U
#define SUFFIX_HASH_MASK	(SUFFIX_HASH_BUCKETS - 1U)
#define MAX_IPS			128
#define MAX_CACHE		8192
#define MAX_CHILDREN		16
#define MAX_UDP_TX		64
#define NFT_DEDUP_SLOTS		1024U
#define UDP_BUF_SIZE		4096
#define DNS_MAX_MSG		65535
#define UDP_TX_TIMEOUT_MS	2200LL

#define CACHE_PATH		"/tmp/flowproxy/domain-cache"
#define READY_PATH		"/tmp/flowproxy/dns.ready"

#ifndef NFT_BIN
#define NFT_BIN			"/usr/sbin/nft"
#endif

static const char *get_cache_path(void)
{
	const char *e = getenv("FP_CACHE_PATH");
	return (e && *e) ? e : CACHE_PATH;
}

static const char *get_ready_path(void)
{
	const char *e = getenv("FP_READY_PATH");
	return (e && *e) ? e : READY_PATH;
}

static const char *get_nft_bin(void)
{
	const char *e = getenv("FP_NFT_BIN");
	return (e && *e) ? e : NFT_BIN;
}

struct endpoint {
	struct sockaddr_storage ss;
	socklen_t               slen;
	int                     af;
};

struct suffix_slot {
	uint64_t hash64;
	uint16_t rule_idx;
	uint16_t len;
};

struct config {
	struct endpoint    upstream;
	struct endpoint    direct;
	struct sockaddr_in listen;
	int                domain_direct;
	int                aaaa_filter;
	int                adblock_enabled;
	int                adblock_zero_ip; /* 0 = NXDOMAIN, 1 = 0.0.0.0 / :: */
	int                ipv6_set;
	char               suffix[MAX_RULES][254];
	char               keyword[MAX_RULES][254];
	size_t             ns;
	size_t             nk;
	struct suffix_slot suffix_ht[SUFFIX_HASH_BUCKETS];
};

struct record {
	char     host[254];
	char     ip[INET6_ADDRSTRLEN];
	int      af;
	uint64_t expiry;
};

struct answer {
	int      af;
	uint8_t  raw[16];
	char     ip[INET6_ADDRSTRLEN];
	uint32_t ttl;
};

struct nft_dedup_slot {
	int      af;
	uint8_t  raw[16];
	int64_t  valid_until_sec;
};

struct ab_runtime {
	struct fp_shm_handle shm;
	int                  has_shm;
	int                  ab_fd;
	void                *ab_map;
	size_t               ab_size;
	uint32_t             loaded_gen;
	time_t               ab_mtime;
	time_t               last_fallback_check;
};

struct udp_tx {
	int                active;
	int                up_fd;
	int                is_direct;
	int                ab_whitelisted;
	uint16_t           client_txid;
	uint16_t           up_txid;
	uint16_t           qtype;
	long long          deadline_ms;
	struct sockaddr_in client_addr;
	socklen_t          client_len;
	char               qname[254];
	size_t             qend;
	size_t             qlen;
	unsigned char      qbuf[UDP_BUF_SIZE];
};

static struct nft_dedup_slot g_nft_dedup[NFT_DEDUP_SLOTS];

/* Built-in high-traffic CN & dual-stack roots preserved in smart aaaa_filter mode */
static const char * const g_builtin_aaaa_roots[] = {
	"cn", "xn--fiqs8s", "xn--fiqz9s",
	"bilibili.com", "hdslb.com", "bilivideo.com",
	"qq.com", "myqcloud.com", "gtimg.cn", "wechat.com",
	"aliyun.com", "aliyuncs.com", "alicdn.com", "taobao.com", "tmall.com",
	"jd.com", "360buyimg.com",
	"baidu.com", "bdstatic.com",
	"163.com", "126.net",
	"douyin.com", "toutiao.com", "bytetos.com", "byteimg.com",
	"apple.com", "icloud.com", "cdn-apple.com", "mzstatic.com",
	"microsoft.com", "office.com", "office365.com", "live.com", "msftconnecttest.com"
};

static void set_cloexec(int fd)
{
	if (fd >= 0) {
		int flags = fcntl(fd, F_GETFD);
		if (flags >= 0)
			(void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
	}
}

static int open_socket_af(int af, int type)
{
#ifdef SOCK_CLOEXEC
	return socket(af, type | SOCK_CLOEXEC, 0);
#else
	int s = socket(af, type, 0);
	set_cloexec(s);
	return s;
#endif
}

static long long mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int64_t mono_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec;
}

static uint16_t be16(const unsigned char *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t be32(const unsigned char *p)
{
	return ((uint32_t)be16(p) << 16) | be16(p + 2);
}

static int parse_addr_v4(struct sockaddr_in *a, const char *ip, unsigned port)
{
	memset(a, 0, sizeof(*a));
	a->sin_family = AF_INET;
	a->sin_port = htons((uint16_t)port);
	return port > 0 && port <= 65535 && inet_pton(AF_INET, ip, &a->sin_addr) == 1;
}

static int parse_endpoint(struct endpoint *ep, const char *ip, unsigned port)
{
	if (port == 0 || port > 65535)
		return 0;
	memset(ep, 0, sizeof(*ep));

	struct sockaddr_in *v4 = (struct sockaddr_in *)&ep->ss;
	if (inet_pton(AF_INET, ip, &v4->sin_addr) == 1) {
		v4->sin_family = AF_INET;
		v4->sin_port = htons((uint16_t)port);
		ep->slen = (socklen_t)sizeof(*v4);
		ep->af = AF_INET;
		return 1;
	}

	char clean[INET6_ADDRSTRLEN + 8];
	size_t n = strlen(ip);
	if (n >= sizeof(clean))
		return 0;
	if (n >= 2 && ip[0] == '[' && ip[n - 1] == ']') {
		memcpy(clean, ip + 1, n - 2);
		clean[n - 2] = '\0';
	} else {
		memcpy(clean, ip, n + 1);
	}
	char *pct = strchr(clean, '%');
	if (pct)
		*pct = '\0';

	struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&ep->ss;
	if (inet_pton(AF_INET6, clean, &v6->sin6_addr) == 1) {
		v6->sin6_family = AF_INET6;
		v6->sin6_port = htons((uint16_t)port);
		ep->slen = (socklen_t)sizeof(*v6);
		ep->af = AF_INET6;
		return 1;
	}
	return 0;
}

static int valid_host(const char *s)
{
	size_t n = strlen(s);
	if (!n || n > 253 || s[0] == '.' || s[n - 1] == '.')
		return 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '-' || c == '_' || c == '.'))
			return 0;
	}
	return strstr(s, "..") == NULL;
}

static int valid_keyword(const char *s)
{
	size_t n = strlen(s);
	if (!n || n > 253)
		return 0;
	for (size_t i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (!(isalnum(c) || c == '-' || c == '_' || c == '.'))
			return 0;
	}
	return 1;
}

static void suffix_ht_add(struct config *c, uint16_t rule_idx)
{
	const char *s = c->suffix[rule_idx];
	size_t len = strlen(s);
	uint64_t h = fp_fnv1a64_lower(s, len);
	uint32_t idx = (uint32_t)h & SUFFIX_HASH_MASK;

	for (uint32_t step = 0; step < SUFFIX_HASH_BUCKETS; step++) {
		struct suffix_slot *sl = &c->suffix_ht[idx];
		if (sl->hash64 == 0ULL) {
			sl->hash64 = h;
			sl->rule_idx = rule_idx;
			sl->len = (uint16_t)len;
			return;
		}
		if (sl->hash64 == h && sl->len == len &&
		    !strcmp(c->suffix[sl->rule_idx], s))
			return;
		idx = (idx + 1U) & SUFFIX_HASH_MASK;
	}
}

static int endpoint_loops_to_listen(const struct endpoint *ep, const struct sockaddr_in *listen_v4)
{
	if (ep->af == AF_INET) {
		const struct sockaddr_in *v4 = (const struct sockaddr_in *)&ep->ss;
		return v4->sin_addr.s_addr == listen_v4->sin_addr.s_addr &&
		       v4->sin_port == listen_v4->sin_port;
	}
	if (ep->af == AF_INET6) {
		const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)&ep->ss;
		return IN6_IS_ADDR_LOOPBACK(&v6->sin6_addr) &&
		       v6->sin6_port == listen_v4->sin_port;
	}
	return 0;
}

static int load_config(const char *path, struct config *c)
{
	memset(c, 0, sizeof(*c));
	parse_addr_v4(&c->listen, "127.0.0.1", 5533);
	c->domain_direct = -1;

	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	set_cloexec(fileno(f));

	char line[1024], type[48], value[300], extra[2];
	unsigned port = 0;
	int up = 0, direct = 0, bad = 0;

	while (fgets(line, sizeof(line), f)) {
		if (line[0] == '#' || line[0] == '\n' || line[0] == '\r')
			continue;
		if (sscanf(line, "%47s", type) != 1)
			continue;

		if (!strcmp(type, "listen")) {
			if (sscanf(line, "%47s %299s %u %1s", type, value, &port, extra) != 3 ||
			    !parse_addr_v4(&c->listen, value, port)) {
				bad = 1;
				break;
			}
		} else if (!strcmp(type, "upstream") || !strcmp(type, "direct")) {
			if (sscanf(line, "%47s %299s %u %1s", type, value, &port, extra) != 3) {
				bad = 1;
				break;
			}
			struct endpoint *ep = !strcmp(type, "upstream") ? &c->upstream : &c->direct;
			if (!parse_endpoint(ep, value, port)) {
				bad = 1;
				break;
			}
			if (!strcmp(type, "upstream"))
				up = 1;
			else
				direct = 1;
		} else if (!strcmp(type, "suffix") || !strcmp(type, "keyword")) {
			if (sscanf(line, "%47s %299s %1s", type, value, extra) != 2 ||
			    (!strcmp(type, "suffix") ? !valid_host(value) : !valid_keyword(value))) {
				bad = 1;
				break;
			}
			for (char *p = value; *p; p++)
				*p = (char)tolower((unsigned char)*p);
			if (!strcmp(type, "suffix")) {
				if (c->ns >= MAX_RULES) {
					bad = 1;
					break;
				}
				uint16_t idx = (uint16_t)c->ns++;
				strcpy(c->suffix[idx], value);
				suffix_ht_add(c, idx);
			} else {
				if (c->nk >= MAX_RULES) {
					bad = 1;
					break;
				}
				strcpy(c->keyword[c->nk++], value);
			}
		} else if (!strcmp(type, "domain_direct") || !strcmp(type, "aaaa_filter") ||
			   !strcmp(type, "adblock") || !strcmp(type, "seddr") ||
			   !strcmp(type, "ipv6_set")) {
			unsigned flag = 0;
			if (sscanf(line, "%47s %u %1s", type, &flag, extra) != 2 || flag > 1U) {
				bad = 1;
				break;
			}
			if (!strcmp(type, "domain_direct"))
				c->domain_direct = (int)flag;
			else if (!strcmp(type, "aaaa_filter"))
				c->aaaa_filter = (int)flag;
			else if (!strcmp(type, "adblock"))
				c->adblock_enabled = (int)flag;
			else if (!strcmp(type, "seddr"))
				(void)flag; /* Legacy directive accepted as harmless no-op */
			else if (!strcmp(type, "ipv6_set"))
				c->ipv6_set = (int)flag;
		} else if (!strcmp(type, "adblock_response")) {
			if (sscanf(line, "%47s %299s %1s", type, value, extra) != 2) {
				bad = 1;
				break;
			}
			if (!strcmp(value, "zero_ip"))
				c->adblock_zero_ip = 1;
			else if (!strcmp(value, "nxdomain"))
				c->adblock_zero_ip = 0;
			else {
				bad = 1;
				break;
			}
		} else {
			bad = 1;
			break;
		}
	}
	fclose(f);

	if (c->domain_direct < 0)
		c->domain_direct = (c->ns > 0 || c->nk > 0) ? 1 : 0;

	if (ntohl(c->listen.sin_addr.s_addr) != INADDR_LOOPBACK ||
	    endpoint_loops_to_listen(&c->upstream, &c->listen) ||
	    endpoint_loops_to_listen(&c->direct, &c->listen))
		bad = 1;

	return (!bad && up && direct) ? 0 : -1;
}

/* O(1) label-walk suffix hash match + keyword scan */
static int matches_direct(const struct config *c, const char *host)
{
	if (!c->domain_direct)
		return 0;
	size_t n = strlen(host);
	if (!n)
		return 0;

	if (c->ns > 0) {
		const char *cur = host;
		size_t cur_len = n;
		for (;;) {
			uint64_t h = fp_fnv1a64_lower(cur, cur_len);
			uint32_t idx = (uint32_t)h & SUFFIX_HASH_MASK;
			for (uint32_t step = 0; step < SUFFIX_HASH_BUCKETS; step++) {
				const struct suffix_slot *sl = &c->suffix_ht[idx];
				if (sl->hash64 == 0ULL)
					break;
				if (sl->hash64 == h && sl->len == cur_len &&
				    !strncmp(c->suffix[sl->rule_idx], cur, cur_len))
					return 1;
				idx = (idx + 1U) & SUFFIX_HASH_MASK;
			}
			const char *dot = memchr(cur, '.', cur_len);
			if (!dot)
				break;
			size_t adv = (size_t)(dot - cur) + 1U;
			if (adv >= cur_len)
				break;
			cur += adv;
			cur_len -= adv;
		}
	}

	for (size_t i = 0; i < c->nk; i++) {
		if (strstr(host, c->keyword[i]))
			return 1;
	}
	return 0;
}

/* Built-in domestic dual-stack suffix check for smart aaaa_filter mode (G-050) */
static int matches_builtin_aaaa_keep(const char *host)
{
	size_t n = strlen(host);
	for (size_t i = 0; i < sizeof(g_builtin_aaaa_roots) / sizeof(g_builtin_aaaa_roots[0]); i++) {
		const char *root = g_builtin_aaaa_roots[i];
		size_t m = strlen(root);
		if (n >= m && !strcmp(host + n - m, root) &&
		    (n == m || host[n - m - 1] == '.'))
			return 1;
	}
	return 0;
}

/* =========================================================================
 * FPSM v4 Shared-Memory Telemetry & Dynamic WB-Cached AdBlock Attachment
 * ========================================================================= */

static void ab_runtime_close_ab(struct ab_runtime *ab)
{
	if (ab->ab_map && ab->ab_map != MAP_FAILED)
		munmap(ab->ab_map, ab->ab_size);
	if (ab->ab_fd >= 0)
		close(ab->ab_fd);
	ab->ab_map = NULL;
	ab->ab_size = 0;
	ab->ab_fd = -1;
	ab->ab_mtime = 0;
}

static void ab_runtime_close(struct ab_runtime *ab)
{
	ab_runtime_close_ab(ab);
	if (ab->has_shm) {
		fp_shm_close(&ab->shm);
		ab->has_shm = 0;
	}
	ab->loaded_gen = 0;
}

static void ab_runtime_open_ab_file(struct ab_runtime *ab)
{
	char ab_path[512];
	fp_adblock_bin_path(ab_path, sizeof(ab_path));

	int fd = open(ab_path, O_RDONLY);
	if (fd < 0)
		return;
	set_cloexec(fd);

	struct stat st;
	if (fstat(fd, &st) != 0 ||
	    st.st_size < (off_t)sizeof(struct fp_ab_header) ||
	    (uint64_t)st.st_size > FP_AB_MAX_IMAGE_BYTES) {
		close(fd);
		return;
	}

	size_t map_sz = (size_t)st.st_size;
	void *m = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) {
		close(fd);
		return;
	}

	if (fp_ab_validate_image(m, map_sz, 1, NULL) == 0) {
		ab->ab_fd = fd;
		ab->ab_map = m;
		ab->ab_size = map_sz;
		ab->ab_mtime = st.st_mtime;
	} else {
		munmap(m, map_sz);
		close(fd);
	}
}

static void ab_runtime_sync_gen(struct ab_runtime *ab)
{
	if (ab->has_shm && ab->shm.ctrl) {
		uint32_t cur_gen = __atomic_load_n(&ab->shm.ctrl->gen_seq, __ATOMIC_ACQUIRE);
		if (cur_gen != ab->loaded_gen) {
			ab_runtime_close_ab(ab);
			/* FG-SEDDR-18: latch loaded_gen even when adblock_active==0 or ENOENT! */
			if (__atomic_load_n(&ab->shm.ctrl->adblock_active, __ATOMIC_ACQUIRE))
				ab_runtime_open_ab_file(ab);
			ab->loaded_gen = cur_gen;
		}
		return;
	}

	/* Fallback only if telemetry.shm could not be opened */
	time_t now = time(NULL);
	if (now - ab->last_fallback_check < 5)
		return;
	ab->last_fallback_check = now;

	char ab_path[512];
	fp_adblock_bin_path(ab_path, sizeof(ab_path));
	struct stat st;
	if (stat(ab_path, &st) == 0 && st.st_size >= (off_t)sizeof(struct fp_ab_header)) {
		if (ab->ab_fd < 0 || st.st_mtime != ab->ab_mtime || (size_t)st.st_size != ab->ab_size) {
			ab_runtime_close_ab(ab);
			ab_runtime_open_ab_file(ab);
		}
	} else if (ab->ab_fd >= 0) {
		ab_runtime_close_ab(ab);
	}
}

static void ab_runtime_refresh(struct ab_runtime *ab, const struct config *c)
{
	(void)c;
	if (!ab->has_shm) {
		if (fp_shm_open(&ab->shm, 1) == 0)
			ab->has_shm = 1;
	}
	/* Force generation re-sync on startup / SIGHUP */
	ab->loaded_gen = 0;
	ab->last_fallback_check = 0;
	ab_runtime_sync_gen(ab);
}

static void ab_runtime_maybe_refresh(struct ab_runtime *ab, const struct config *c)
{
	if (!ab || !c->adblock_enabled)
		return;
	ab_runtime_sync_gen(ab);
}

static void ab_telemetry_bump(struct ab_runtime *ab, int is_ab_hit, int is_direct,
			      int is_aaaa_filt, const char *blocked_host)
{
	if (!ab || !ab->has_shm || !ab->shm.ctrl)
		return;
	struct fp_shm_ctrl *ctrl = ab->shm.ctrl;
	if (__atomic_load_n(&ctrl->magic, __ATOMIC_RELAXED) != FP_SHM_CTRL_MAGIC)
		return;

	(void)__atomic_fetch_add(&ctrl->queries_total, 1ULL, __ATOMIC_RELAXED);
	if (is_ab_hit) {
		(void)__atomic_fetch_add(&ctrl->adblock_hits, 1ULL, __ATOMIC_RELAXED);
		fp_shm_record_blocked(ctrl, blocked_host);
	}
	if (is_direct)
		(void)__atomic_fetch_add(&ctrl->direct_hits, 1ULL, __ATOMIC_RELAXED);
	if (is_aaaa_filt)
		(void)__atomic_fetch_add(&ctrl->aaaa_filtered, 1ULL, __ATOMIC_RELAXED);
}

static void ab_telemetry_bump_cname_hit(struct ab_runtime *ab, const char *blocked_host)
{
	if (!ab || !ab->has_shm || !ab->shm.ctrl)
		return;
	struct fp_shm_ctrl *ctrl = ab->shm.ctrl;
	if (__atomic_load_n(&ctrl->magic, __ATOMIC_RELAXED) != FP_SHM_CTRL_MAGIC)
		return;

	(void)__atomic_fetch_add(&ctrl->adblock_hits, 1ULL, __ATOMIC_RELAXED);
	fp_shm_record_blocked(ctrl, blocked_host);
}

/*
 * Returns:
 *   1 = blocked
 *   0 = not matched / disabled
 *  -1 = explicitly whitelisted (skip CNAME cloaking block)
 */
static int ab_lookup_domain(struct ab_runtime *ab, const struct config *c, const char *host)
{
	if (!ab || !c->adblock_enabled)
		return 0;
	ab_runtime_sync_gen(ab);
	if (ab->ab_map && ab->ab_size >= sizeof(struct fp_ab_header)) {
		return fp_ab_lookup_view((const uint8_t *)ab->ab_map,
					 ab->ab_size, host, NULL, 0);
	}
	return 0;
}

/* =========================================================================
 * DNS Packet Parsing & Fast Synthetic Responses (NXDOMAIN / 0.0.0.0 / NODATA)
 * ========================================================================= */

static int name_at(const unsigned char *b, size_t len, size_t *offset, char out[254])
{
	size_t p = *offset, used = 0, resume = 0, hops = 0;
	int jumped = 0;

	while (p < len && hops++ < 128) {
		unsigned v = b[p++];
		if ((v & 0xc0) == 0xc0) {
			if (p >= len)
				return -1;
			size_t target = ((size_t)(v & 0x3f) << 8) | b[p++];
			if (target >= len)
				return -1;
			if (!jumped)
				resume = p;
			jumped = 1;
			p = target;
			continue;
		}
		if ((v & 0xc0) || v > 63 || p + v > len)
			return -1;
		if (!v) {
			out[used] = 0;
			*offset = jumped ? resume : p;
			return 0;
		}
		if (used) {
			if (used >= 253)
				return -1;
			out[used++] = '.';
		}
		if (used + v > 253)
			return -1;
		for (unsigned i = 0; i < v; i++) {
			unsigned ch = b[p++];
			if (ch <= 0x20 || ch >= 0x7f)
				return -1;
			out[used++] = (char)tolower((int)ch);
		}
	}
	return -1;
}

static int parse_question(const unsigned char *b, size_t n, char host[254],
			  uint16_t *qtype_out, size_t *qend_out)
{
	size_t p = 12;
	if (n < 12 || be16(b + 4) != 1 || name_at(b, n, &p, host) != 0 || p + 4 > n)
		return -1;
	if (qtype_out)
		*qtype_out = be16(b + p);
	if (qend_out)
		*qend_out = p + 4;
	return 0;
}

static size_t synth_servfail(const unsigned char *q, size_t n, unsigned char *r, size_t rcap)
{
	if (n < 12 || rcap < 12)
		return 0;
	char dummy_host[254];
	size_t qend = 0;
	if (parse_question(q, n, dummy_host, NULL, &qend) == 0 && qend <= rcap) {
		memcpy(r, q, qend);
		r[2] = (unsigned char)((q[2] & 0x79U) | 0x80U);
		r[3] = (unsigned char)(0x82U | (q[3] & 0x10U)); /* RA=1, preserve CD, SERVFAIL */
		r[4] = 0;
		r[5] = 1;
		memset(r + 6, 0, 6);
		return qend;
	}
	memcpy(r, q, 12);
	r[2] = (unsigned char)((q[2] & 0x79U) | 0x80U);
	r[3] = (unsigned char)(0x82U | (q[3] & 0x10U));
	memset(r + 4, 0, 8);
	return 12;
}

/* RFC 2308 / RFC 8020 compliant NODATA (NOERROR, ANCOUNT=0) for AAAA/HTTPS filter */
static size_t synth_nodata(const unsigned char *q, size_t qend, unsigned char *r, size_t rcap)
{
	if (qend < 12 || qend > rcap)
		return 0;
	memcpy(r, q, qend);
	r[2] = (unsigned char)((q[2] & 0x79U) | 0x80U); /* QR=1, preserve RD/OPCODE */
	r[3] = (unsigned char)(0x80U | (q[3] & 0x10U)); /* RA=1, preserve CD, NOERROR */
	r[4] = 0;
	r[5] = 1; /* QDCOUNT=1 */
	memset(r + 6, 0, 6); /* AN=0, NS=0, AR=0 */
	return qend;
}

static int ab_check_reply_cname(struct ab_runtime *ab, const struct config *c,
				const unsigned char *b, size_t len, char blocked_out[254])
{
	if (!ab || !c->adblock_enabled || !ab->ab_map || ab->ab_size < sizeof(struct fp_ab_header))
		return 0;
	if (len < 12 || (b[3] & 15) != 0 || (b[2] & 2))
		return 0;

	size_t p = 12;
	char name[254];
	unsigned q = be16(b + 4), nr = be16(b + 6);
	for (unsigned i = 0; i < q; i++) {
		if (name_at(b, len, &p, name) != 0 || p + 4 > len)
			return 0;
		p += 4;
	}
	for (unsigned i = 0; i < nr; i++) {
		if (name_at(b, len, &p, name) != 0 || p + 10 > len)
			return 0;
		uint16_t type = be16(b + p), cls = be16(b + p + 2), size = be16(b + p + 8);
		if (p + 10 + size > len)
			return 0;
		if (type == 5U && cls == 1U && size > 0) {
			size_t cp = p + 10;
			char cname[254];
			if (name_at(b, len, &cp, cname) == 0 && cname[0]) {
				int res = fp_ab_lookup_view((const uint8_t *)ab->ab_map,
							    ab->ab_size, cname, NULL, 0);
				if (res > 0) {
					if (blocked_out)
						snprintf(blocked_out, 254, "%s", cname);
					return 1;
				}
			}
		}
		p += 10 + size;
	}
	return 0;
}

static size_t synth_adblock_reply(const struct config *c, const unsigned char *q,
				  size_t qend, uint16_t qtype, unsigned char *r, size_t rcap)
{
	/* RFC 2308 minimal SOA (60s negative cache TTL) for NXDOMAIN */
	static const unsigned char nx_soa_rr[62] = {
		0x00,                   /* NAME: root . */
		0x00, 0x06,             /* TYPE: SOA */
		0x00, 0x01,             /* CLASS: IN */
		0x00, 0x00, 0x00, 0x3c, /* TTL: 60s */
		0x00, 0x33,             /* RDLENGTH: 51 */
		7, 'a','d','b','l','o','c','k', 7, 'i','n','v','a','l','i','d', 0, /* MNAME (17B) */
		4, 'n','o','n','e', 7, 'i','n','v','a','l','i','d', 0,             /* RNAME (14B) */
		0x00, 0x00, 0x00, 0x01, /* SERIAL: 1 */
		0x00, 0x00, 0x00, 0x3c, /* REFRESH: 60 */
		0x00, 0x00, 0x00, 0x3c, /* RETRY: 60 */
		0x00, 0x00, 0x00, 0x3c, /* EXPIRE: 60 */
		0x00, 0x00, 0x00, 0x3c  /* MINIMUM: 60 */
	};

	if (qend < 12 || qend > rcap)
		return 0;

	if (!c->adblock_zero_ip) {
		memcpy(r, q, qend);
		r[2] = (unsigned char)((q[2] & 0x79U) | 0x80U);
		r[3] = (unsigned char)(0x83U | (q[3] & 0x10U)); /* RA=1, preserve CD, NXDOMAIN */
		r[4] = 0;
		r[5] = 1;
		memset(r + 6, 0, 6);
		if (qend + sizeof(nx_soa_rr) <= rcap) {
			r[9] = 1; /* NSCOUNT=1 */
			memcpy(r + qend, nx_soa_rr, sizeof(nx_soa_rr));
			return qend + sizeof(nx_soa_rr);
		}
		return qend;
	}

	/* zero_ip mode: 0.0.0.0 for A (1), :: for AAAA (28), NODATA for others */
	if (qtype != 1U && qtype != 28U)
		return synth_nodata(q, qend, r, rcap);

	size_t rdata_len = (qtype == 1U) ? 4U : 16U;
	if (qend + 12U + rdata_len > rcap)
		return synth_nodata(q, qend, r, rcap);

	memcpy(r, q, qend);
	r[2] = (unsigned char)((q[2] & 0x79U) | 0x80U);
	r[3] = (unsigned char)(0x80U | (q[3] & 0x10U)); /* RA=1, preserve CD, NOERROR */
	r[4] = 0;
	r[5] = 1;
	r[6] = 0;
	r[7] = 1; /* ANCOUNT=1 */
	memset(r + 8, 0, 4);

	size_t p = qend;
	r[p++] = 0xc0U;
	r[p++] = 0x0cU; /* Pointer to QNAME @ offset 12 */
	r[p++] = (unsigned char)(qtype >> 8);
	r[p++] = (unsigned char)qtype;
	r[p++] = 0x00U;
	r[p++] = 0x01U; /* CLASS IN */
	r[p++] = 0x00U;
	r[p++] = 0x00U;
	r[p++] = 0x00U;
	r[p++] = 0x3cU; /* TTL = 60s */
	r[p++] = 0x00U;
	r[p++] = (unsigned char)rdata_len;
	memset(r + p, 0, rdata_len);
	return p + rdata_len;
}

static int extract_answers(unsigned char *b, size_t len, struct answer *a, size_t *count)
{
	size_t p = 12;
	char name[254];
	*count = 0;

	if (len < 12 || (b[3] & 15) || (b[2] & 2))
		return 0;

	unsigned q = be16(b + 4), nr = be16(b + 6);
	for (unsigned i = 0; i < q; i++) {
		if (name_at(b, len, &p, name) || p + 4 > len)
			return -1;
		p += 4;
	}
	for (unsigned i = 0; i < nr; i++) {
		if (name_at(b, len, &p, name) || p + 10 > len)
			return -1;
		uint16_t type = be16(b + p), cls = be16(b + p + 2), size = be16(b + p + 8);
		uint32_t ttl = be32(b + p + 4);
		if (p + 10 + size > len)
			return -1;

		int af = (type == 1 && cls == 1 && size == 4) ? AF_INET :
			 (type == 28 && cls == 1 && size == 16) ? AF_INET6 : 0;
		if (af && *count < MAX_IPS) {
			if (ttl > 604800U) {
				ttl = 604800U;
				b[p + 4] = 0;
				b[p + 5] = 9;
				b[p + 6] = 0x3a;
				b[p + 7] = 0x80;
			}
			char ip[INET6_ADDRSTRLEN];
			if (inet_ntop(af, b + p + 10, ip, sizeof(ip))) {
				size_t idx;
				for (idx = 0; idx < *count; idx++) {
					if (a[idx].af == af && !strcmp(a[idx].ip, ip))
						break;
				}
				if (idx == *count) {
					a[idx].af = af;
					memset(a[idx].raw, 0, sizeof(a[idx].raw));
					memcpy(a[idx].raw, b + p + 10, size);
					strcpy(a[idx].ip, ip);
					a[idx].ttl = 0;
					(*count)++;
				}
				uint32_t eff_ttl = ttl + 30U;
				if (a[idx].ttl < eff_ttl)
					a[idx].ttl = eff_ttl;
			}
		}
		p += 10 + size;
	}
	return 0;
}

/* =========================================================================
 * Dual-Stack Domain Cache & NFT TTL Deduplicated Batch Installer
 * ========================================================================= */

static int cache_lock(void)
{
	char lpath[512];
	snprintf(lpath, sizeof(lpath), "%s.lock", get_cache_path());
#ifdef O_CLOEXEC
	int f = open(lpath, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
#else
	int f = open(lpath, O_CREAT | O_RDWR, 0600);
	set_cloexec(f);
#endif
	if (f < 0 || flock(f, LOCK_EX)) {
		if (f >= 0)
			close(f);
		return -1;
	}
	return f;
}

static struct record *cache_read(const struct config *c, size_t *count)
{
	struct record *r = calloc(MAX_CACHE, sizeof(*r));
	*count = 0;
	if (!r)
		return NULL;

	FILE *f = fopen(get_cache_path(), "r");
	if (!f)
		return r;
	set_cloexec(fileno(f));

	unsigned long long exp;
	char host[254], ip[INET6_ADDRSTRLEN], line[512];
	uint64_t now = (uint64_t)time(NULL);

	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "%llu %253s %45s", &exp, host, ip) != 3 ||
		    exp <= now || exp > now + 604830ULL ||
		    !valid_host(host) || !matches_direct(c, host))
			continue;

		struct in_addr v4;
		struct in6_addr v6;
		int af = (inet_pton(AF_INET, ip, &v4) == 1) ? AF_INET :
			 (inet_pton(AF_INET6, ip, &v6) == 1) ? AF_INET6 : 0;
		if (!af)
			continue;

		size_t i;
		for (i = 0; i < *count; i++) {
			if (r[i].af == af && !strcmp(r[i].host, host) && !strcmp(r[i].ip, ip))
				break;
		}
		if (i == MAX_CACHE)
			continue;
		if (i == *count) {
			strcpy(r[i].host, host);
			strcpy(r[i].ip, ip);
			r[i].af = af;
			(*count)++;
		}
		if (r[i].expiry < exp)
			r[i].expiry = exp;
	}
	fclose(f);
	return r;
}

static int restore_family(const struct config *c, int target_af)
{
	int lock = cache_lock();
	if (lock < 0)
		return -1;
	size_t count = 0;
	struct record *r = cache_read(c, &count);
	if (!r) {
		close(lock);
		return -1;
	}
	uint64_t now = (uint64_t)time(NULL);
	int first = 1;
	for (size_t i = 0; i < count; i++) {
		if (!r[i].ip[0] || r[i].af != target_af)
			continue;
		for (size_t j = i + 1; j < count; j++) {
			if (r[j].af == target_af && !strcmp(r[i].ip, r[j].ip)) {
				if (r[i].expiry < r[j].expiry)
					r[i].expiry = r[j].expiry;
				r[j].ip[0] = 0;
			}
		}
		if (r[i].expiry <= now)
			continue;
		if (first) {
			printf("\t\telements = { ");
			first = 0;
		} else {
			printf(", ");
		}
		printf("%s timeout %llus", r[i].ip, (unsigned long long)(r[i].expiry - now));
	}
	if (!first)
		puts(" }");
	free(r);
	close(lock);
	return 0;
}

static uint32_t dedup_slot_for(int af, const uint8_t raw[16])
{
	size_t n = (af == AF_INET) ? 4U : 16U;
	uint32_t h = fp_crc32_update((uint32_t)af, raw, n);
	return h & (NFT_DEDUP_SLOTS - 1U);
}

static int nft_dedup_is_fresh(int af, const uint8_t raw[16], uint32_t ttl, int64_t now_m)
{
	uint32_t idx = dedup_slot_for(af, raw);
	const struct nft_dedup_slot *s = &g_nft_dedup[idx];
	size_t n = (af == AF_INET) ? 4U : 16U;
	if (s->af != af || memcmp(s->raw, raw, n) != 0)
		return 0;
	int64_t rem = s->valid_until_sec - now_m;
	int64_t min_keep = (int64_t)(ttl / 2U);
	if (min_keep < 45)
		min_keep = (ttl > 45U) ? 45 : (int64_t)(ttl / 2U);
	return rem > min_keep;
}

static void nft_dedup_record(int af, const uint8_t raw[16], uint32_t ttl, int64_t now_m)
{
	uint32_t idx = dedup_slot_for(af, raw);
	struct nft_dedup_slot *s = &g_nft_dedup[idx];
	s->af = af;
	memset(s->raw, 0, sizeof(s->raw));
	memcpy(s->raw, raw, (af == AF_INET) ? 4U : 16U);
	s->valid_until_sec = now_m + (int64_t)ttl;
}

static void emit_nft_family_cmds(FILE *f, const char *set_name,
				 const struct answer *a, size_t n,
				 int target_af, int use_destroy)
{
	size_t cnt = 0;
	for (size_t i = 0; i < n; i++) {
		if (a[i].af == target_af)
			cnt++;
	}
	if (!cnt)
		return;

	if (use_destroy) {
		fprintf(f, "destroy element inet flowproxy %s { ", set_name);
		int first = 1;
		for (size_t i = 0; i < n; i++) {
			if (a[i].af != target_af)
				continue;
			fprintf(f, "%s%s", first ? "" : ", ", a[i].ip);
			first = 0;
		}
		fprintf(f, " }\n");
	}

	fprintf(f, "add element inet flowproxy %s { ", set_name);
	int first = 1;
	for (size_t i = 0; i < n; i++) {
		if (a[i].af != target_af)
			continue;
		fprintf(f, "%s%s timeout %us", first ? "" : ", ", a[i].ip, a[i].ttl);
		first = 0;
	}
	fprintf(f, " }\n");
}

static int run_nft_batch(const struct config *c, const struct answer *a, size_t n, int use_destroy)
{
	size_t v4_cnt = 0, v6_cnt = 0;
	for (size_t i = 0; i < n; i++) {
		if (a[i].af == AF_INET)
			v4_cnt++;
		else if (a[i].af == AF_INET6 && c->ipv6_set)
			v6_cnt++;
	}
	if (!v4_cnt && !v6_cnt)
		return 0;

	int fd[2];
	if (pipe(fd))
		return -1;
	set_cloexec(fd[0]);
	set_cloexec(fd[1]);

	pid_t p = fork();
	if (p < 0) {
		close(fd[0]);
		close(fd[1]);
		return -1;
	}
	if (!p) {
		if (dup2(fd[0], STDIN_FILENO) < 0)
			_exit(127);
		close(fd[0]);
		close(fd[1]);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			(void)dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO)
				close(devnull);
		}
		execl(get_nft_bin(), "nft", "-f", "-", (char *)NULL);
		_exit(127);
	}
	close(fd[0]);
	FILE *f = fdopen(fd[1], "w");
	if (!f) {
		close(fd[1]);
		kill(p, SIGTERM);
		while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}
		return -1;
	}

	if (v4_cnt)
		emit_nft_family_cmds(f, "fp_direct_domains", a, n, AF_INET, use_destroy);
	if (v6_cnt)
		emit_nft_family_cmds(f, "fp_direct_domains_v6", a, n, AF_INET6, use_destroy);

	int write_err = ferror(f);
	int close_err = fclose(f);
	int status = 0;
	while (waitpid(p, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	return (!write_err && !close_err && WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int apply_answers(const struct config *c, const struct answer *a, size_t n)
{
	if (!n)
		return 0;
	if (run_nft_batch(c, a, n, 1) == 0)
		return 0;
	return run_nft_batch(c, a, n, 0);
}

static int install_answers(const struct config *c, const char *host,
			   const struct answer *a, size_t n, int allow_dedup)
{
	if (!n || !valid_host(host))
		return 0;

	int64_t now_m = mono_sec();
	if (allow_dedup) {
		int all_fresh = 1;
		for (size_t i = 0; i < n; i++) {
			if (a[i].af == AF_INET6 && !c->ipv6_set)
				continue;
			if (!nft_dedup_is_fresh(a[i].af, a[i].raw, a[i].ttl, now_m)) {
				all_fresh = 0;
				break;
			}
		}
		if (all_fresh)
			return 0;
	}

	int lock = cache_lock();
	if (lock < 0)
		return -1;

	size_t count = 0;
	struct record *cached = cache_read(c, &count);
	if (!cached) {
		close(lock);
		return -1;
	}

	uint64_t now = (uint64_t)time(NULL);
	struct answer effective[MAX_IPS];
	memcpy(effective, a, n * sizeof(*a));

	for (size_t i = 0; i < n; i++) {
		uint64_t new_exp = now + effective[i].ttl;
		size_t match_idx = count;
		for (size_t j = 0; j < count; j++) {
			if (cached[j].af == effective[i].af && !strcmp(cached[j].ip, effective[i].ip)) {
				if (cached[j].expiry > now + effective[i].ttl)
					effective[i].ttl = (uint32_t)(cached[j].expiry - now);
				if (!strcmp(cached[j].host, host))
					match_idx = j;
			}
		}
		if (match_idx < count) {
			if (cached[match_idx].expiry < new_exp)
				cached[match_idx].expiry = new_exp;
		} else if (count < MAX_CACHE) {
			strcpy(cached[count].host, host);
			strcpy(cached[count].ip, effective[i].ip);
			cached[count].af = effective[i].af;
			cached[count].expiry = new_exp;
			count++;
		}
	}

	struct stat st;
	int rc = -1;
	const char *cpath = get_cache_path();
	char cnew[512];
	snprintf(cnew, sizeof(cnew), "%s.new", cpath);
	if ((!stat(cpath, &st) && st.st_size > 1048576) || count >= MAX_CACHE) {
		FILE *f = fopen(cnew, "w");
		if (f) {
			set_cloexec(fileno(f));
			for (size_t i = 0; i < count; i++)
				fprintf(f, "%llu %s %s\n", (unsigned long long)cached[i].expiry, cached[i].host, cached[i].ip);
			int err = ferror(f);
			if (fclose(f) == 0 && !err && rename(cnew, cpath) == 0)
				rc = 0;
			else
				unlink(cnew);
		}
	} else {
		FILE *f = fopen(cpath, "a");
		if (f) {
			set_cloexec(fileno(f));
			for (size_t i = 0; i < n; i++)
				fprintf(f, "%llu %s %s\n", (unsigned long long)(now + a[i].ttl), host, a[i].ip);
			int err = ferror(f);
			if (fclose(f) == 0 && !err)
				rc = 0;
		}
	}

	if (rc == 0)
		rc = apply_answers(c, effective, n);

	if (rc == 0 && allow_dedup) {
		for (size_t i = 0; i < n; i++) {
			if (effective[i].af == AF_INET6 && !c->ipv6_set)
				continue;
			nft_dedup_record(effective[i].af, effective[i].raw, effective[i].ttl, now_m);
		}
	}

	free(cached);
	close(lock);
	return rc;
}

/* =========================================================================
 * Blocking Exchange Helper (used ONLY for TCP / TC=1 retry & --warm)
 * ========================================================================= */

static void io_timeout(int s)
{
	struct timeval tv = { 2, 0 };
	(void)setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	(void)setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int full_io(int s, void *buf, size_t n, int writing)
{
	size_t p = 0;
	while (p < n) {
		ssize_t r = writing ? send(s, (char *)buf + p, n - p, MSG_NOSIGNAL)
				    : recv(s, (char *)buf + p, n - p, 0);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return -1;
		p += (size_t)r;
	}
	return 0;
}

static ssize_t exchange_ep(const struct endpoint *target, int tcp,
			   const unsigned char *q, size_t qlen,
			   unsigned char *r, size_t rcap)
{
	int s = open_socket_af(target->af, tcp ? SOCK_STREAM : SOCK_DGRAM);
	if (s < 0)
		return -1;
	io_timeout(s);

	int flags = fcntl(s, F_GETFL, 0);
	if (flags < 0 || fcntl(s, F_SETFL, flags | O_NONBLOCK) < 0) {
		close(s);
		return -1;
	}

	int connected = connect(s, (const struct sockaddr *)&target->ss, target->slen);
	if (connected < 0 && errno == EINPROGRESS) {
		struct pollfd p = { s, POLLOUT, 0 };
		int err = 0;
		socklen_t size = sizeof(err);
		connected = (poll(&p, 1, 2000) > 0 && (p.revents & POLLOUT) &&
			     !getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &size) && !err) ? 0 : -1;
	}
	if (connected != 0 || fcntl(s, F_SETFL, flags) < 0) {
		close(s);
		return -1;
	}

	ssize_t n = -1;
	if (tcp) {
		unsigned char prefix[2] = { (unsigned char)(qlen >> 8), (unsigned char)qlen };
		if (!full_io(s, prefix, 2, 1) && !full_io(s, (void *)q, qlen, 1) && !full_io(s, prefix, 2, 0)) {
			size_t z = be16(prefix);
			if (z >= 12 && z <= rcap && !full_io(s, r, z, 0))
				n = (ssize_t)z;
		}
	} else if (send(s, q, qlen, MSG_NOSIGNAL) == (ssize_t)qlen) {
		n = recv(s, r, rcap, 0);
	}

	close(s);
	return n;
}

static ssize_t resolve_blocking_query(const struct config *c, struct ab_runtime *ab,
				      int tcp, int bump_stats, const unsigned char *q, size_t qlen,
				      unsigned char *r, size_t rcap)
{
	char host[254], response_host[254];
	uint16_t qtype = 0;
	size_t qend = 0;
	if (qlen < 12 || (q[2] & 0x80))
		return -1;

	int parsed = (parse_question(q, qlen, host, &qtype, &qend) == 0);
	int ab_res = (parsed && ab) ? ab_lookup_domain(ab, c, host) : 0;
	if (ab_res > 0) {
		if (bump_stats)
			ab_telemetry_bump(ab, 1, 0, 0, host);
		size_t sn = synth_adblock_reply(c, q, qend, qtype, r, rcap);
		return sn > 0 ? (ssize_t)sn : -1;
	}

	int direct = parsed && matches_direct(c, host);
	if (parsed && c->aaaa_filter && !direct && !matches_builtin_aaaa_keep(host) &&
	    (qtype == 28U || qtype == 64U || qtype == 65U)) {
		if (bump_stats)
			ab_telemetry_bump(ab, 0, 0, 1, NULL);
		size_t sn = synth_nodata(q, qend, r, rcap);
		return sn > 0 ? (ssize_t)sn : -1;
	}

	if (bump_stats && ab)
		ab_telemetry_bump(ab, 0, direct, 0, NULL);

	const struct endpoint *upstream = direct ? &c->direct : &c->upstream;
	ssize_t n = exchange_ep(upstream, tcp, q, qlen, r, rcap);
	if (!tcp && n >= 12 && (r[2] & 2)) {
		ssize_t tn = exchange_ep(upstream, 1, q, qlen, r, rcap);
		if (tn >= 12)
			n = tn;
	}
	if (n < 12 || r[0] != q[0] || r[1] != q[1] || !(r[2] & 0x80) ||
	    (parsed && (parse_question(r, (size_t)n, response_host, NULL, NULL) != 0 ||
			strcmp(host, response_host) != 0)))
		return -1;

	if (parsed && ab && ab_res == 0) {
		char cname_hit[254];
		if (ab_check_reply_cname(ab, c, r, (size_t)n, cname_hit)) {
			if (bump_stats)
				ab_telemetry_bump_cname_hit(ab, cname_hit);
			size_t sn = synth_adblock_reply(c, q, qend, qtype, r, rcap);
			return sn > 0 ? (ssize_t)sn : -1;
		}
	}

	if (direct) {
		struct answer a[MAX_IPS];
		size_t count = 0;
		if (extract_answers(r, (size_t)n, a, &count) != 0)
			return -1;
		/* Cache/nft install is best-effort: never turn a valid direct
		 * upstream answer into SERVFAIL if nftables is temporarily busy. */
		(void)install_answers(c, host, a, count, 0);
	}
	return n;
}

#ifndef UNIT_TEST
static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_reload_req = 0;

static void on_stop_sig(int sig)
{
	(void)sig;
	g_running = 0;
}

static void on_hup_sig(int sig)
{
	(void)sig;
	g_reload_req = 1;
}

static void tcp_fallback_udp_worker(const struct config *c, struct ab_runtime *ab,
				    int udp_listen_fd, const unsigned char *q, size_t qlen,
				    const struct sockaddr_in *client, socklen_t cl)
{
	unsigned char *r = malloc(DNS_MAX_MSG);
	if (!r)
		return;
	ssize_t n = resolve_blocking_query(c, ab, 1, 0, q, qlen, r, DNS_MAX_MSG);
	if (n < 0)
		n = (ssize_t)synth_servfail(q, qlen, r, DNS_MAX_MSG);
	if (n > 0) {
		if (n > UDP_BUF_SIZE) {
			char dummy_host[254];
			size_t qend = 0;
			if (parse_question(q, qlen, dummy_host, NULL, &qend) == 0 && qend <= UDP_BUF_SIZE) {
				memcpy(r, q, qend);
				r[2] = (unsigned char)((q[2] & 0x79U) | 0x82U); /* QR=1, TC=1 */
				r[3] = (unsigned char)(0x80U | (q[3] & 0x10U));
				r[4] = 0;
				r[5] = 1;
				memset(r + 6, 0, 6);
				n = (ssize_t)qend;
			} else {
				memcpy(r, q, 12);
				r[2] = (unsigned char)((q[2] & 0x79U) | 0x82U);
				r[3] = (unsigned char)(0x80U | (q[3] & 0x10U));
				memset(r + 4, 0, 8);
				n = 12;
			}
		}
		(void)sendto(udp_listen_fd, r, (size_t)n, MSG_NOSIGNAL, (const struct sockaddr *)client, cl);
	}
	free(r);
}

static void tcp_stream_worker(const struct config *c, struct ab_runtime *ab, int s)
{
	unsigned char *q = malloc(DNS_MAX_MSG);
	unsigned char *r = malloc(DNS_MAX_MSG);
	if (!q || !r) {
		free(q);
		free(r);
		return;
	}
	unsigned char prefix[2];
	io_timeout(s);

	for (unsigned i = 0; i < 16; i++) {
		if (full_io(s, prefix, 2, 0))
			break;
		size_t len = be16(prefix);
		if (len < 12 || full_io(s, q, len, 0))
			break;
		ssize_t n = resolve_blocking_query(c, ab, 1, 1, q, len, r, DNS_MAX_MSG);
		if (n < 0)
			n = (ssize_t)synth_servfail(q, len, r, DNS_MAX_MSG);
		if (n <= 0)
			break;
		prefix[0] = (unsigned char)((unsigned)n >> 8);
		prefix[1] = (unsigned char)n;
		if (full_io(s, prefix, 2, 1) || full_io(s, r, (size_t)n, 1))
			break;
	}
	free(q);
	free(r);
}

static int listener_v4(const struct sockaddr_in *a, int type)
{
	int s = open_socket_af(AF_INET, type);
	if (s < 0)
		return -1;
	int one = 1;
	(void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (bind(s, (const struct sockaddr *)a, sizeof(*a)) != 0 ||
	    (type == SOCK_STREAM && listen(s, 32) != 0)) {
		close(s);
		return -1;
	}
	if (type == SOCK_DGRAM) {
		int fl = fcntl(s, F_GETFL, 0);
		if (fl >= 0)
			(void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
	}
	return s;
}

static int warm(const struct config *c)
{
	unsigned char *r = malloc(DNS_MAX_MSG);
	if (!r)
		return 1;

	struct endpoint listen_ep;
	memset(&listen_ep, 0, sizeof(listen_ep));
	memcpy(&listen_ep.ss, &c->listen, sizeof(c->listen));
	listen_ep.slen = (socklen_t)sizeof(c->listen);
	listen_ep.af = AF_INET;

	int failed = 0;
	uint16_t qtypes[2] = { 1U, (uint16_t)(c->ipv6_set ? 28U : 0U) };

	for (size_t i = 0; i < c->ns; i++) {
		for (int qt_i = 0; qt_i < 2; qt_i++) {
			uint16_t qt = qtypes[qt_i];
			if (!qt)
				continue;

			unsigned char q[512] = { 0 };
			uint16_t id = (uint16_t)((unsigned)getpid() + i * 2U + (unsigned)qt_i);
			q[0] = (unsigned char)(id >> 8);
			q[1] = (unsigned char)id;
			q[2] = 1;
			q[5] = 1;
			size_t offset = 12;
			const char *label = c->suffix[i];
			int invalid = 0;
			while (*label) {
				const char *dot = strchr(label, '.');
				size_t len = dot ? (size_t)(dot - label) : strlen(label);
				if (!len || len > 63 || offset + len + 6 > sizeof(q)) {
					invalid = 1;
					break;
				}
				q[offset++] = (unsigned char)len;
				memcpy(q + offset, label, len);
				offset += len;
				if (!dot)
					break;
				label = dot + 1;
			}
			if (invalid) {
				failed = 1;
				continue;
			}
			q[offset++] = 0;
			q[offset++] = (unsigned char)(qt >> 8);
			q[offset++] = (unsigned char)qt;
			q[offset++] = 0;
			q[offset++] = 1;

			ssize_t n = exchange_ep(&listen_ep, 0, q, offset, r, DNS_MAX_MSG);
			if (n >= 12 && (r[2] & 2))
				n = exchange_ep(&listen_ep, 1, q, offset, r, DNS_MAX_MSG);
			if (n < 12 || r[0] != q[0] || r[1] != q[1] || (r[3] & 15) == 2)
				failed = 1;
		}
	}
	free(r);
	return failed;
}

static void reap_children(pid_t children[MAX_CHILDREN])
{
	for (size_t i = 0; i < MAX_CHILDREN; i++) {
		if (!children[i])
			continue;
		pid_t w = waitpid(children[i], NULL, WNOHANG);
		if (w == children[i] || (w < 0 && errno == ECHILD))
			children[i] = 0;
	}
}

static void udp_tx_close(struct udp_tx *tx)
{
	if (tx->up_fd >= 0)
		close(tx->up_fd);
	tx->up_fd = -1;
	tx->active = 0;
}

static int spawn_limited_worker(pid_t children[MAX_CHILDREN])
{
	size_t slot;
	for (slot = 0; slot < MAX_CHILDREN; slot++) {
		if (!children[slot])
			break;
	}
	if (slot == MAX_CHILDREN)
		return -2;
	pid_t p = fork();
	if (p < 0)
		return -1;
	if (p > 0) {
		children[slot] = p;
		return 1;
	}
	signal(SIGTERM, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	alarm(6);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: flowproxy-dns CONFIG [--check|--restore|--restore-v6|--warm]\n");
		return 2;
	}

	struct config *c = calloc(1, sizeof(*c));
	if (!c || load_config(argv[1], c) != 0) {
		fprintf(stderr, "flowproxy-dns: invalid configuration\n");
		free(c);
		return 2;
	}

	if (argc == 3) {
		int rc = !strcmp(argv[2], "--check") ? 0 :
			 !strcmp(argv[2], "--restore") ? restore_family(c, AF_INET) :
			 !strcmp(argv[2], "--restore-v6") ? restore_family(c, AF_INET6) :
			 !strcmp(argv[2], "--warm") ? warm(c) : 2;
		free(c);
		return rc ? 2 : 0;
	}

	umask(077);
	signal(SIGPIPE, SIG_IGN);
	signal(SIGTERM, on_stop_sig);
	signal(SIGINT, on_stop_sig);
	signal(SIGHUP, on_hup_sig);

	int udp = -1, tcp = -1, ret = 1;
	struct ab_runtime ab;
	memset(&ab, 0, sizeof(ab));
	ab.shm.fd = -1;
	ab.ab_fd = -1;

	struct udp_tx *tx_pool = calloc(MAX_UDP_TX, sizeof(*tx_pool));
	unsigned char *pkt_buf = malloc(UDP_BUF_SIZE);
	unsigned char *rep_buf = malloc(UDP_BUF_SIZE);
	if (!tx_pool || !pkt_buf || !rep_buf)
		goto out;
	for (size_t i = 0; i < MAX_UDP_TX; i++)
		tx_pool[i].up_fd = -1;

	ab_runtime_refresh(&ab, c);

	udp = listener_v4(&c->listen, SOCK_DGRAM);
	tcp = listener_v4(&c->listen, SOCK_STREAM);
	if (udp < 0 || tcp < 0) {
		perror("flowproxy-dns: bind");
		goto out;
	}

	const char *rpath = get_ready_path();
	char rtmp[512];
	snprintf(rtmp, sizeof(rtmp), "%s.tmp", rpath);
	FILE *ready = fopen(rtmp, "w");
	if (!ready)
		goto out;
	set_cloexec(fileno(ready));
	fprintf(ready, "%ld\n", (long)getpid());
	int ready_err = ferror(ready);
	if (fclose(ready) != 0 || ready_err || rename(rtmp, rpath) != 0) {
		unlink(rtmp);
		goto out;
	}

	pid_t children[MAX_CHILDREN] = { 0 };
	uint16_t tx_seq = (uint16_t)(getpid() ^ time(NULL));
	ret = 0;

	while (g_running) {
		if (g_reload_req) {
			g_reload_req = 0;
			struct config *next_c = calloc(1, sizeof(*next_c));
			if (next_c) {
				if (load_config(argv[1], next_c) == 0) {
					free(c);
					c = next_c;
				} else {
					free(next_c);
				}
			}
			ab_runtime_refresh(&ab, c);
		}

		ab_runtime_maybe_refresh(&ab, c);
		reap_children(children);

		/* Expire timed-out in-flight UDP transactions */
		long long now = mono_ms();
		long long next_exp = now + 500LL;
		struct pollfd pfds[2 + MAX_UDP_TX];
		int tx_map[2 + MAX_UDP_TX];
		nfds_t nfds = 0;

		pfds[nfds].fd = udp;
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		tx_map[nfds++] = -1;

		pfds[nfds].fd = tcp;
		pfds[nfds].events = POLLIN;
		pfds[nfds].revents = 0;
		tx_map[nfds++] = -2;

		for (size_t i = 0; i < MAX_UDP_TX; i++) {
			if (!tx_pool[i].active)
				continue;
			if (now >= tx_pool[i].deadline_ms) {
				size_t slen = synth_servfail(tx_pool[i].qbuf, tx_pool[i].qlen, rep_buf, UDP_BUF_SIZE);
				if (slen > 0)
					(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
						     (struct sockaddr *)&tx_pool[i].client_addr,
						     tx_pool[i].client_len);
				udp_tx_close(&tx_pool[i]);
				continue;
			}
			if (tx_pool[i].deadline_ms < next_exp)
				next_exp = tx_pool[i].deadline_ms;
			pfds[nfds].fd = tx_pool[i].up_fd;
			pfds[nfds].events = POLLIN;
			pfds[nfds].revents = 0;
			tx_map[nfds++] = (int)i;
		}

		int wait_ms = (int)(next_exp - now);
		if (wait_ms < 5)
			wait_ms = 5;
		if (poll(pfds, nfds, wait_ms) <= 0)
			continue;

		/* 1. Handle upstream UDP responses first to free transaction slots */
		for (nfds_t k = 2; k < nfds; k++) {
			if (!(pfds[k].revents & (POLLIN | POLLERR | POLLHUP)))
				continue;
			struct udp_tx *tx = &tx_pool[tx_map[k]];
			if (!tx->active)
				continue;

			ssize_t rn = recv(tx->up_fd, rep_buf, UDP_BUF_SIZE, 0);
			if (rn < 12) {
				size_t slen = synth_servfail(tx->qbuf, tx->qlen, rep_buf, UDP_BUF_SIZE);
				if (slen > 0)
					(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
						     (struct sockaddr *)&tx->client_addr, tx->client_len);
				udp_tx_close(tx);
				continue;
			}

			uint16_t r_txid = be16(rep_buf);
			if (r_txid != tx->up_txid || !(rep_buf[2] & 0x80U))
				continue;

			/* Header-only upstream error reply (e.g. QDCOUNT=0 SERVFAIL/REFUSED/FORMERR) */
			if (be16(rep_buf + 4) == 0 && (rep_buf[3] & 0x0fU) != 0U) {
				size_t slen = synth_servfail(tx->qbuf, tx->qlen, rep_buf, UDP_BUF_SIZE);
				if (slen > 0)
					(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
						     (struct sockaddr *)&tx->client_addr, tx->client_len);
				udp_tx_close(tx);
				continue;
			}

			char r_host[254];
			if (tx->qname[0] && (parse_question(rep_buf, (size_t)rn, r_host, NULL, NULL) != 0 ||
					     strcmp(r_host, tx->qname) != 0))
				continue;

			/* Restore client's original transaction ID */
			rep_buf[0] = (unsigned char)(tx->client_txid >> 8);
			rep_buf[1] = (unsigned char)tx->client_txid;

			/* Truncated UDP response -> hand off to bounded TCP retry worker */
			if (rep_buf[2] & 0x02U) {
				int w = spawn_limited_worker(children);
				if (w == 0) {
					close(tcp);
					for (size_t j = 0; j < MAX_UDP_TX; j++)
						udp_tx_close(&tx_pool[j]);
					tcp_fallback_udp_worker(c, &ab, udp, tx->qbuf, tx->qlen,
								&tx->client_addr, tx->client_len);
					close(udp);
					ab_runtime_close(&ab);
					free(tx_pool);
					free(pkt_buf);
					free(rep_buf);
					free(c);
					_exit(0);
				}
				if (w < 0)
					(void)sendto(udp, rep_buf, (size_t)rn, MSG_NOSIGNAL,
						     (struct sockaddr *)&tx->client_addr, tx->client_len);
				udp_tx_close(tx);
				continue;
			}

			/* CNAME cloaking check against CPU O(1) AdBlock table before nft install or reply */
			if (!tx->ab_whitelisted && tx->qend >= 12) {
				char cname_hit[254];
				if (ab_check_reply_cname(&ab, c, rep_buf, (size_t)rn, cname_hit)) {
					ab_telemetry_bump_cname_hit(&ab, cname_hit);
					size_t sn = synth_adblock_reply(c, tx->qbuf, tx->qend, tx->qtype,
									rep_buf, UDP_BUF_SIZE);
					if (sn > 0)
						(void)sendto(udp, rep_buf, sn, MSG_NOSIGNAL,
							     (struct sockaddr *)&tx->client_addr, tx->client_len);
					udp_tx_close(tx);
					continue;
				}
			}

			int ok = 1;
			if (tx->is_direct) {
				struct answer ans[MAX_IPS];
				size_t acnt = 0;
				if (extract_answers(rep_buf, (size_t)rn, ans, &acnt) != 0)
					ok = 0;
				else if (install_answers(c, tx->qname, ans, acnt, 1) != 0) {
					static time_t last_nft_warn;
					time_t now_warn = time(NULL);
					if (now_warn - last_nft_warn >= 30) {
						last_nft_warn = now_warn;
						fprintf(stderr,
							"flowproxy-dns: nft set update failed for %s (serving DNS answer)\n",
							tx->qname[0] ? tx->qname : "<unknown>");
					}
				}
			}

			if (!ok) {
				size_t slen = synth_servfail(tx->qbuf, tx->qlen, rep_buf, UDP_BUF_SIZE);
				if (slen > 0)
					(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
						     (struct sockaddr *)&tx->client_addr, tx->client_len);
			} else {
				(void)sendto(udp, rep_buf, (size_t)rn, MSG_NOSIGNAL,
					     (struct sockaddr *)&tx->client_addr, tx->client_len);
			}
			udp_tx_close(tx);
		}

		/* 2. Drain inbound UDP DNS queries in zero-fork non-blocking loop */
		if (pfds[0].revents & POLLIN) {
			for (int burst = 0; burst < 32; burst++) {
				struct sockaddr_in client;
				socklen_t cl = sizeof(client);
				ssize_t qn = recvfrom(udp, pkt_buf, UDP_BUF_SIZE, 0,
						      (struct sockaddr *)&client, &cl);
				if (qn < 0) {
					if (errno == EINTR)
						continue;
					break;
				}
				if (qn < 12 || (pkt_buf[2] & 0x80U))
					continue;

				char host[254] = { 0 };
				uint16_t qtype = 0;
				size_t qend = 0;
				int parsed = (parse_question(pkt_buf, (size_t)qn, host, &qtype, &qend) == 0);

				/* ~30 ns O(1) CPU RAM (tmpfs) AdBlock check: 0 fork, 0 socket, instant reply! */
				int ab_res = parsed ? ab_lookup_domain(&ab, c, host) : 0;
				if (ab_res > 0) {
					ab_telemetry_bump(&ab, 1, 0, 0, host);
					size_t sn = synth_adblock_reply(c, pkt_buf, qend, qtype, rep_buf, UDP_BUF_SIZE);
					if (sn > 0)
						(void)sendto(udp, rep_buf, sn, MSG_NOSIGNAL,
							     (struct sockaddr *)&client, cl);
					continue;
				}

				int direct = parsed && matches_direct(c, host);

				/* Smart IPv6 AAAA + HTTPS/SVCB ipv6hint NODATA shield (G-050..G-052) */
				if (parsed && c->aaaa_filter && !direct && !matches_builtin_aaaa_keep(host) &&
				    (qtype == 28U || qtype == 64U || qtype == 65U)) {
					ab_telemetry_bump(&ab, 0, 0, 1, NULL);
					size_t sn = synth_nodata(pkt_buf, qend, rep_buf, UDP_BUF_SIZE);
					if (sn > 0)
						(void)sendto(udp, rep_buf, sn, MSG_NOSIGNAL,
							     (struct sockaddr *)&client, cl);
					continue;
				}

				ab_telemetry_bump(&ab, 0, direct, 0, NULL);

				/* Find free UDP transaction slot */
				size_t slot;
				for (slot = 0; slot < MAX_UDP_TX; slot++) {
					if (!tx_pool[slot].active)
						break;
				}
				if (slot == MAX_UDP_TX) {
					size_t slen = synth_servfail(pkt_buf, (size_t)qn, rep_buf, UDP_BUF_SIZE);
					if (slen > 0)
						(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
							     (struct sockaddr *)&client, cl);
					continue;
				}

				const struct endpoint *target = direct ? &c->direct : &c->upstream;
				int ufd = open_socket_af(target->af, SOCK_DGRAM);
				if (ufd < 0)
					continue;
				int fl = fcntl(ufd, F_GETFL, 0);
				if (fl < 0 || fcntl(ufd, F_SETFL, fl | O_NONBLOCK) < 0 ||
				    connect(ufd, (const struct sockaddr *)&target->ss, target->slen) != 0) {
					close(ufd);
					size_t slen = synth_servfail(pkt_buf, (size_t)qn, rep_buf, UDP_BUF_SIZE);
					if (slen > 0)
						(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
							     (struct sockaddr *)&client, cl);
					continue;
				}

				struct udp_tx *tx = &tx_pool[slot];
				tx->client_txid = be16(pkt_buf);
				tx->up_txid = ++tx_seq;
				tx->qtype = qtype;
				tx->is_direct = direct;
				tx->ab_whitelisted = (ab_res < 0);
				tx->client_addr = client;
				tx->client_len = cl;
				tx->qend = parsed ? qend : 0;
				tx->qlen = (size_t)qn;
				memcpy(tx->qbuf, pkt_buf, (size_t)qn);
				if (parsed)
					strcpy(tx->qname, host);
				else
					tx->qname[0] = '\0';

				/* Rewrite upstream TXID */
				pkt_buf[0] = (unsigned char)(tx->up_txid >> 8);
				pkt_buf[1] = (unsigned char)tx->up_txid;

				if (send(ufd, pkt_buf, (size_t)qn, MSG_NOSIGNAL) != qn) {
					close(ufd);
					size_t slen = synth_servfail(tx->qbuf, tx->qlen, rep_buf, UDP_BUF_SIZE);
					if (slen > 0)
						(void)sendto(udp, rep_buf, slen, MSG_NOSIGNAL,
							     (struct sockaddr *)&client, cl);
					continue;
				}

				tx->up_fd = ufd;
				tx->deadline_ms = mono_ms() + UDP_TX_TIMEOUT_MS;
				tx->active = 1;
			}
		}

		/* 3. Handle inbound TCP DNS connections */
		if (pfds[1].revents & POLLIN) {
			int cs = accept(tcp, NULL, NULL);
			if (cs >= 0) {
				set_cloexec(cs);
				int w = spawn_limited_worker(children);
				if (w == 0) {
					close(udp);
					close(tcp);
					for (size_t j = 0; j < MAX_UDP_TX; j++)
						udp_tx_close(&tx_pool[j]);
					tcp_stream_worker(c, &ab, cs);
					close(cs);
					ab_runtime_close(&ab);
					free(tx_pool);
					free(pkt_buf);
					free(rep_buf);
					free(c);
					_exit(0);
				}
				close(cs);
			}
		}
	}

	unlink(get_ready_path());
	for (size_t i = 0; i < MAX_UDP_TX; i++)
		udp_tx_close(&tx_pool[i]);
	for (size_t i = 0; i < MAX_CHILDREN; i++) {
		if (children[i])
			kill(children[i], SIGTERM);
	}
	while (waitpid(-1, NULL, 0) > 0 || errno == EINTR) {}

out:
	if (udp >= 0)
		close(udp);
	if (tcp >= 0)
		close(tcp);
	ab_runtime_close(&ab);
	free(tx_pool);
	free(pkt_buf);
	free(rep_buf);
	free(c);
	return ret;
}
#endif
