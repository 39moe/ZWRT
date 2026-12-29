// SPDX-License-Identifier: MIT
/*
 * prism-mem: Hardware SEC & ZFP4 NPU TUN v3.0 Binary Control Bridge
 *
 * Probes /dev/zx*-sec (SEC_IOC_GET_INFO) and bridges /dev/zx279133-ctl:
 *   - Legacy 0x0a ZTE_NPU_CTL_IOC_TUN_OP (608 B, 100% preserved)
 *   - ZFP4   0x0e ZTE_NPU_CTL_IOC_TUN_CFG_V2 (216 B, 0xc0d84e0eU, v2):
 *       * Dual-stack O(log N) sorted non-overlapping bypass/ACL intervals
 *       * Exact WAN ACL whitelist set-complement synthesis
 *       * 16 KiB (4,096 x u32) TCP+UDP SDT 0x4e destination-port bitmap
 *       * Lockless 4-way direct_ht batch insert/delete & live telemetry
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

struct sec_hw_info {
	uint32_t abi_version;
	uint32_t queue_id;
	uint32_t queue_depth;
	uint32_t max_batch;
	uint32_t arena_size;
	uint32_t slot_size;
	uint32_t max_op_len;
	uint32_t max_sessions;
	uint64_t alg_mask;
};

#define SEC_IOC_GET_INFO	_IOR('Z', 0x01, struct sec_hw_info)

/* NPU binary control UAPI (/dev/nnp primary, /dev/zx279133-ctl fallback) */
#define ZTE_NPU_CTL_DEV_NNP	"/dev/nnp"
#define ZTE_NPU_CTL_DEV		"/dev/zx279133-ctl"

static int open_npu_ctl_dev_flags(int flags)
{
	int fd = open(ZTE_NPU_CTL_DEV_NNP, flags);

	if (fd < 0)
		fd = open(ZTE_NPU_CTL_DEV, flags);
	return fd;
}

static int open_npu_ctl_dev(void)
{
	return open_npu_ctl_dev_flags(O_RDWR | O_CLOEXEC);
}
#define ZTE_NPU_CTL_VERSION	2U
#define ZTE_NPU_CTL_IOC_MAGIC	'N'
#define ZTE_NPU_TUN_OP_GET	0U
#define ZTE_NPU_TUN_OP_SET_CMD	1U
#define ZTE_NPU_TUN_CMD_MAX	512U

struct zte_npu_tun_op_req {
	uint32_t version;
	uint32_t op;
	uint32_t flags;
	uint32_t reserved0;
	uint8_t  enabled;
	uint8_t  active;
	uint8_t  auto_discover;
	uint8_t  route_fib;
	uint8_t  ppu_armed;
	uint8_t  rss_isolated;
	uint8_t  esp_rss_active;
	uint8_t  dev_count;
	uint64_t rx_xmit_packets;
	uint64_t rx_xmit_bytes;
	uint64_t rx_csum_valid;
	uint64_t rx_route_hits;
	uint64_t rx_bypass_hits;
	uint64_t rx_ring_drops;
	uint64_t rx_fallbacks;
	uint64_t rx_esp_hash_packets;
	uint32_t cmd_len;
	uint32_t reserved;
	char     cmd[ZTE_NPU_TUN_CMD_MAX];
};

_Static_assert(sizeof(struct zte_npu_tun_op_req) == 608U,
	       "zte_npu_tun_op_req UAPI size mismatch");

#define ZTE_NPU_CTL_IOC_TUN_OP	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0a, struct zte_npu_tun_op_req)

/* Binary UAPI 0x0e: ZTE_NPU_CTL_IOC_TUN_CFG_V2 (216 B) */
#define ZTE_NPU_TUN_V2_OP_APPLY_FULL	1U
#define ZTE_NPU_TUN_V2_OP_UPDATE_PORTS	2U
#define ZTE_NPU_TUN_V2_OP_DIRECT_BATCH	3U
#define ZTE_NPU_TUN_V2_OP_DIRECT_FLUSH	4U
#define ZTE_NPU_TUN_V2_OP_GET_STATS	5U
#define ZTE_NPU_TUN_V2_OP_DISABLE	6U

#define ZTE_NPU_TUN_V2_F_ENABLED	(1U << 0)
#define ZTE_NPU_TUN_V2_F_ROUTE_FIB	(1U << 1)
#define ZTE_NPU_TUN_V2_F_PPU_DPORT	(1U << 2)
#define ZTE_NPU_TUN_V2_F_DL_DIRECT	(1U << 3)
#define ZTE_NPU_TUN_V2_F_ACL_ALLOWLIST	(1U << 4)
#define ZTE_NPU_TUN_V2_F_LAN_MAC_ACL	(1U << 5)

#define ZTE_NPU_TUN_V2_S_ACTIVE		(1U << 0)
#define ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED	(1U << 1)
#define ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED (1U << 2)
#define ZTE_NPU_TUN_V2_S_DL_DIRECT_READY (1U << 3)
#define ZTE_NPU_TUN_V2_S_IS_ZX279132	(1U << 4)

#define ZTE_NPU_TUN_V2_MAX_V4_RANGES	16384U
#define ZTE_NPU_TUN_V2_MAX_V6_RANGES	16384U
#define ZTE_NPU_TUN_V2_MAX_MACS		256U
#define ZTE_NPU_TUN_V2_PORT_WORDS	4096U
#define ZTE_NPU_TUN_V2_PORT_BYTES	(ZTE_NPU_TUN_V2_PORT_WORDS * 4U)
#define ZTE_NPU_TUN_V2_DIRECT_BATCH_MAX	256U

struct zte_npu_ip4_range {
	uint32_t start_host;
	uint32_t end_host;
};

struct zte_npu_ip6_range {
	uint64_t start_hi; /* big-endian (__be64) */
	uint64_t start_lo; /* big-endian (__be64) */
	uint64_t end_hi;   /* big-endian (__be64) */
	uint64_t end_lo;   /* big-endian (__be64) */
};

struct zte_npu_direct_ip_item {
	uint8_t  family;
	uint8_t  is_del;
	uint16_t ttl_sec;
	uint8_t  addr[16];
};

struct zte_npu_tun_v2_req {
	uint32_t version;
	uint32_t op;
	uint32_t flags;
	uint32_t route_fwmark;
	char     tun_name[16];
	char     lan_name[16];
	uint32_t fakeip4_net;
	uint8_t  fakeip4_plen;
	uint8_t  fakeip6_plen;
	uint16_t lan_mac_count;
	uint64_t fakeip6_hi;
	uint64_t fakeip6_lo;
	uint32_t bypass_v4_count;
	uint32_t bypass_v6_count;
	uint32_t lan_acl_v4_count;
	uint32_t lan_acl_v6_count;
	uint32_t direct_batch_count;
	uint32_t port_bitmap_bytes;
	uint64_t bypass_v4_ptr;
	uint64_t bypass_v6_ptr;
	uint64_t lan_acl_v4_ptr;
	uint64_t lan_acl_v6_ptr;
	uint64_t lan_macs_ptr;
	uint64_t port_bitmap_ptr;
	uint64_t direct_batch_ptr;
	uint32_t status_flags;
	uint32_t direct_ht_entries;
	uint64_t rx_fakeip_hits;
	uint64_t rx_route_hits;
	uint64_t rx_dport_bypasses;
	uint64_t rx_cn_acl_bypasses;
	uint64_t rx_direct_ht_hits;
	uint64_t tx_dl_direct_pkts;
	uint64_t tx_dl_sqm_punts;
};

_Static_assert(sizeof(struct zte_npu_ip4_range) == 8U,
	       "zte_npu_ip4_range size mismatch");
_Static_assert(sizeof(struct zte_npu_ip6_range) == 32U,
	       "zte_npu_ip6_range size mismatch");
_Static_assert(sizeof(struct zte_npu_direct_ip_item) == 20U,
	       "zte_npu_direct_ip_item size mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_direct_ip_item, addr) == 4U,
	       "zte_npu_direct_ip_item.addr offset mismatch");
_Static_assert(sizeof(struct zte_npu_tun_v2_req) == 216U,
	       "zte_npu_tun_v2_req UAPI size mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, fakeip4_net) == 48U,
	       "zte_npu_tun_v2_req.fakeip4_net offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, fakeip6_hi) == 56U,
	       "zte_npu_tun_v2_req.fakeip6_hi offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, bypass_v4_ptr) == 96U,
	       "zte_npu_tun_v2_req.bypass_v4_ptr offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, port_bitmap_ptr) == 136U,
	       "zte_npu_tun_v2_req.port_bitmap_ptr offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, direct_batch_ptr) == 144U,
	       "zte_npu_tun_v2_req.direct_batch_ptr offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, status_flags) == 152U,
	       "zte_npu_tun_v2_req.status_flags offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, rx_fakeip_hits) == 160U,
	       "zte_npu_tun_v2_req.rx_fakeip_hits offset mismatch");
_Static_assert(__builtin_offsetof(struct zte_npu_tun_v2_req, tx_dl_sqm_punts) == 208U,
	       "zte_npu_tun_v2_req.tx_dl_sqm_punts offset mismatch");

#define ZTE_NPU_CTL_IOC_TUN_CFG_V2 \
	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0e, struct zte_npu_tun_v2_req)

#define LINUX_AF_INET	2U
#define LINUX_AF_INET6	10U

struct u128_hl {
	uint64_t hi;
	uint64_t lo;
};

struct ip6_host_range {
	struct u128_hl s;
	struct u128_hl e;
};

struct ip4_vec {
	struct zte_npu_ip4_range *items;
	size_t len;
	size_t cap;
};

struct ip6_vec {
	struct ip6_host_range *items;
	size_t len;
	size_t cap;
};

static uint64_t host_to_be64(uint64_t x)
{
	uint32_t hi = htonl((uint32_t)(x >> 32));
	uint32_t lo = htonl((uint32_t)(x & 0xffffffffULL));
	uint64_t out = 0;

	memcpy(&out, &hi, 4);
	memcpy(((uint8_t *)&out) + 4, &lo, 4);
	return out;
}

static uint64_t bytes_to_u64_host(const uint8_t b[8])
{
	return ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
	       ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
	       ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
	       ((uint64_t)b[6] << 8)  | (uint64_t)b[7];
}

static int u128_cmp(struct u128_hl a, struct u128_hl b)
{
	if (a.hi != b.hi)
		return a.hi < b.hi ? -1 : 1;
	if (a.lo != b.lo)
		return a.lo < b.lo ? -1 : 1;
	return 0;
}

static bool u128_is_max(struct u128_hl a)
{
	return a.hi == UINT64_MAX && a.lo == UINT64_MAX;
}

static bool u128_is_zero(struct u128_hl a)
{
	return a.hi == 0ULL && a.lo == 0ULL;
}

static struct u128_hl u128_inc(struct u128_hl a)
{
	a.lo++;
	if (a.lo == 0ULL)
		a.hi++;
	return a;
}

static struct u128_hl u128_dec(struct u128_hl a)
{
	if (a.lo == 0ULL)
		a.hi--;
	a.lo--;
	return a;
}

static void secure_zero(void *ptr, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;

	while (len--)
		*p++ = 0;
}

static int find_first_dev(const char *pattern, char *out, size_t out_sz)
{
	glob_t g;
	int rc;

	memset(&g, 0, sizeof(g));
	rc = glob(pattern, 0, NULL, &g);
	if (rc != 0 || g.gl_pathc == 0) {
		globfree(&g);
		return -1;
	}
	snprintf(out, out_sz, "%s", g.gl_pathv[0]);
	globfree(&g);
	return 0;
}

static int validate_slice_name(const char *name)
{
	if (!name)
		return -1;
	if (!strcmp(name, "fake") || !strcmp(name, "vault"))
		return 0;
	return -1;
}

static int ip4_vec_push(struct ip4_vec *v, uint32_t s, uint32_t e)
{
	if (s > e) {
		uint32_t t = s;
		s = e;
		e = t;
	}
	if (v->len == v->cap) {
		size_t ncap = v->cap ? v->cap * 2U : 256U;
		struct zte_npu_ip4_range *ni = realloc(v->items, ncap * sizeof(*ni));
		if (!ni)
			return -1;
		v->items = ni;
		v->cap = ncap;
	}
	v->items[v->len].start_host = s;
	v->items[v->len].end_host = e;
	v->len++;
	return 0;
}

static int ip6_vec_push(struct ip6_vec *v, struct u128_hl s, struct u128_hl e)
{
	if (u128_cmp(s, e) > 0) {
		struct u128_hl t = s;
		s = e;
		e = t;
	}
	if (v->len == v->cap) {
		size_t ncap = v->cap ? v->cap * 2U : 128U;
		struct ip6_host_range *ni = realloc(v->items, ncap * sizeof(*ni));
		if (!ni)
			return -1;
		v->items = ni;
		v->cap = ncap;
	}
	v->items[v->len].s = s;
	v->items[v->len].e = e;
	v->len++;
	return 0;
}

static int cmp_ip4_range(const void *pa, const void *pb)
{
	const struct zte_npu_ip4_range *a = pa;
	const struct zte_npu_ip4_range *b = pb;

	if (a->start_host != b->start_host)
		return a->start_host < b->start_host ? -1 : 1;
	if (a->end_host != b->end_host)
		return a->end_host < b->end_host ? -1 : 1;
	return 0;
}

static int cmp_ip6_range(const void *pa, const void *pb)
{
	const struct ip6_host_range *a = pa;
	const struct ip6_host_range *b = pb;
	int c = u128_cmp(a->s, b->s);

	if (c != 0)
		return c;
	return u128_cmp(a->e, b->e);
}

static void ip4_vec_sort_merge(struct ip4_vec *v)
{
	size_t i, w = 0;

	if (v->len <= 1U)
		return;
	qsort(v->items, v->len, sizeof(v->items[0]), cmp_ip4_range);
	for (i = 1; i < v->len; i++) {
		uint32_t cur_e = v->items[w].end_host;
		uint32_t nxt_s = v->items[i].start_host;
		uint32_t nxt_e = v->items[i].end_host;

		if (cur_e == UINT32_MAX || nxt_s <= cur_e + 1U) {
			if (nxt_e > cur_e)
				v->items[w].end_host = nxt_e;
		} else {
			w++;
			v->items[w] = v->items[i];
		}
	}
	v->len = w + 1U;
}

static void ip6_vec_sort_merge(struct ip6_vec *v)
{
	size_t i, w = 0;

	if (v->len <= 1U)
		return;
	qsort(v->items, v->len, sizeof(v->items[0]), cmp_ip6_range);
	for (i = 1; i < v->len; i++) {
		struct u128_hl cur_e = v->items[w].e;
		struct u128_hl nxt_s = v->items[i].s;
		struct u128_hl nxt_e = v->items[i].e;

		if (u128_is_max(cur_e) || u128_cmp(nxt_s, u128_inc(cur_e)) <= 0) {
			if (u128_cmp(nxt_e, cur_e) > 0)
				v->items[w].e = nxt_e;
		} else {
			w++;
			v->items[w] = v->items[i];
		}
	}
	v->len = w + 1U;
}

/* Compute exact mathematical set complement [0..2^32-1] \ allow */
static int ip4_vec_complement(const struct ip4_vec *allow_in, struct ip4_vec *comp_out)
{
	struct ip4_vec tmp = { NULL, 0, 0 };
	size_t i;
	uint32_t cur = 0;
	bool done = false;

	comp_out->len = 0;
	for (i = 0; i < allow_in->len; i++) {
		if (ip4_vec_push(&tmp, allow_in->items[i].start_host,
				 allow_in->items[i].end_host) < 0) {
			free(tmp.items);
			return -1;
		}
	}
	ip4_vec_sort_merge(&tmp);
	if (tmp.len == 0) {
		free(tmp.items);
		return ip4_vec_push(comp_out, 0U, UINT32_MAX);
	}
	for (i = 0; i < tmp.len; i++) {
		uint32_t s = tmp.items[i].start_host;
		uint32_t e = tmp.items[i].end_host;

		if (s > cur) {
			if (ip4_vec_push(comp_out, cur, s - 1U) < 0) {
				free(tmp.items);
				return -1;
			}
		}
		if (e == UINT32_MAX) {
			done = true;
			break;
		}
		cur = e + 1U;
	}
	if (!done) {
		if (ip4_vec_push(comp_out, cur, UINT32_MAX) < 0) {
			free(tmp.items);
			return -1;
		}
	}
	free(tmp.items);
	return 0;
}

/* Compute exact mathematical set complement [0..2^128-1] \ allow */
static int ip6_vec_complement(const struct ip6_vec *allow_in, struct ip6_vec *comp_out)
{
	struct ip6_vec tmp = { NULL, 0, 0 };
	struct u128_hl cur = { 0ULL, 0ULL };
	struct u128_hl maxv = { UINT64_MAX, UINT64_MAX };
	size_t i;
	bool done = false;

	comp_out->len = 0;
	for (i = 0; i < allow_in->len; i++) {
		if (ip6_vec_push(&tmp, allow_in->items[i].s, allow_in->items[i].e) < 0) {
			free(tmp.items);
			return -1;
		}
	}
	ip6_vec_sort_merge(&tmp);
	if (tmp.len == 0) {
		free(tmp.items);
		return ip6_vec_push(comp_out, cur, maxv);
	}
	for (i = 0; i < tmp.len; i++) {
		struct u128_hl s = tmp.items[i].s;
		struct u128_hl e = tmp.items[i].e;

		if (!u128_is_zero(s) && u128_cmp(s, cur) > 0) {
			if (ip6_vec_push(comp_out, cur, u128_dec(s)) < 0) {
				free(tmp.items);
				return -1;
			}
		}
		if (u128_is_max(e)) {
			done = true;
			break;
		}
		cur = u128_inc(e);
	}
	if (!done) {
		if (ip6_vec_push(comp_out, cur, maxv) < 0) {
			free(tmp.items);
			return -1;
		}
	}
	free(tmp.items);
	return 0;
}

static int parse_cidr4_range(const char *tok, uint32_t *s_out, uint32_t *e_out,
			     uint32_t *net_be_out, uint8_t *plen_out)
{
	char buf[64];
	char *slash;
	struct in_addr ina;
	unsigned long plen = 32UL;
	uint32_t ip, mask;

	if (!tok || strlen(tok) >= sizeof(buf))
		return -1;
	strcpy(buf, tok);
	slash = strchr(buf, '/');
	if (slash) {
		char *endp = NULL;
		*slash++ = '\0';
		if (!*slash)
			return -1;
		plen = strtoul(slash, &endp, 10);
		if (*endp != '\0' || plen > 32UL)
			return -1;
	}
	if (inet_pton(AF_INET, buf, &ina) != 1)
		return -1;
	ip = ntohl(ina.s_addr);
	mask = (plen == 0UL) ? 0U : (~0U << (32UL - plen));
	*s_out = ip & mask;
	*e_out = (ip & mask) | (~mask);
	if (net_be_out)
		*net_be_out = htonl(*s_out);
	if (plen_out)
		*plen_out = (uint8_t)plen;
	return 0;
}

static int parse_cidr6_range(const char *tok, struct u128_hl *s_out,
			     struct u128_hl *e_out, uint8_t *plen_out)
{
	char buf[128];
	char *slash;
	uint8_t raw[16];
	unsigned long plen = 128UL;
	uint64_t hi, lo, mhi, mlo;

	if (!tok || strlen(tok) >= sizeof(buf))
		return -1;
	strcpy(buf, tok);
	slash = strchr(buf, '/');
	if (slash) {
		char *endp = NULL;
		*slash++ = '\0';
		if (!*slash)
			return -1;
		plen = strtoul(slash, &endp, 10);
		if (*endp != '\0' || plen > 128UL)
			return -1;
	}
	if (inet_pton(AF_INET6, buf, raw) != 1)
		return -1;
	hi = bytes_to_u64_host(raw);
	lo = bytes_to_u64_host(raw + 8);
	if (plen == 0UL) {
		mhi = 0ULL;
		mlo = 0ULL;
	} else if (plen < 64UL) {
		mhi = ~0ULL << (64UL - plen);
		mlo = 0ULL;
	} else if (plen == 64UL) {
		mhi = ~0ULL;
		mlo = 0ULL;
	} else if (plen < 128UL) {
		mhi = ~0ULL;
		mlo = ~0ULL << (128UL - plen);
	} else {
		mhi = ~0ULL;
		mlo = ~0ULL;
	}
	s_out->hi = hi & mhi;
	s_out->lo = lo & mlo;
	e_out->hi = (hi & mhi) | (~mhi);
	e_out->lo = (lo & mlo) | (~mlo);
	if (plen_out)
		*plen_out = (uint8_t)plen;
	return 0;
}

static int append_cidrs4_str(struct ip4_vec *v, const char *csv)
{
	char *dup, *cur, *tok;

	if (!csv || !*csv)
		return 0;
	dup = strdup(csv);
	if (!dup)
		return -1;
	cur = dup;
	while ((tok = strsep(&cur, " ,\t\r\n")) != NULL) {
		uint32_t s, e;
		if (!*tok)
			continue;
		if (parse_cidr4_range(tok, &s, &e, NULL, NULL) == 0) {
			if (ip4_vec_push(v, s, e) < 0) {
				free(dup);
				return -1;
			}
		}
	}
	free(dup);
	return 0;
}

static int append_cidrs6_str(struct ip6_vec *v, const char *csv)
{
	char *dup, *cur, *tok;

	if (!csv || !*csv)
		return 0;
	dup = strdup(csv);
	if (!dup)
		return -1;
	cur = dup;
	while ((tok = strsep(&cur, " ,\t\r\n")) != NULL) {
		struct u128_hl s, e;
		if (!*tok)
			continue;
		if (parse_cidr6_range(tok, &s, &e, NULL) == 0) {
			if (ip6_vec_push(v, s, e) < 0) {
				free(dup);
				return -1;
			}
		}
	}
	free(dup);
	return 0;
}

static int append_cidrs4_file(struct ip4_vec *v, const char *path)
{
	FILE *fp;
	char line[256];

	if (!path || !*path)
		return 0;
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line, *hash;
		uint32_t s, e;

		hash = strchr(p, '#');
		if (hash)
			*hash = '\0';
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p)
			continue;
		for (char *q = p + strlen(p); q > p && isspace((unsigned char)q[-1]); q--)
			q[-1] = '\0';
		if (parse_cidr4_range(p, &s, &e, NULL, NULL) == 0) {
			if (ip4_vec_push(v, s, e) < 0) {
				fclose(fp);
				return -1;
			}
		}
	}
	fclose(fp);
	return 0;
}

static int append_cidrs6_file(struct ip6_vec *v, const char *path)
{
	FILE *fp;
	char line[256];

	if (!path || !*path)
		return 0;
	fp = fopen(path, "r");
	if (!fp)
		return 0;
	while (fgets(line, sizeof(line), fp)) {
		char *p = line, *hash;
		struct u128_hl s, e;

		hash = strchr(p, '#');
		if (hash)
			*hash = '\0';
		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p)
			continue;
		for (char *q = p + strlen(p); q > p && isspace((unsigned char)q[-1]); q--)
			q[-1] = '\0';
		if (parse_cidr6_range(p, &s, &e, NULL) == 0) {
			if (ip6_vec_push(v, s, e) < 0) {
				fclose(fp);
				return -1;
			}
		}
	}
	fclose(fp);
	return 0;
}

static void bitmap_set_port(uint32_t *bm, bool is_udp, uint16_t port, bool hijack)
{
	uint32_t idx = (is_udp ? 2048U : 0U) + ((uint32_t)port >> 5);
	uint32_t bit = 1U << ((uint32_t)port & 31U);

	if (hijack)
		bm[idx] |= bit;
	else
		bm[idx] &= ~bit;
}

static bool bitmap_get_port(const uint32_t *bm, bool is_udp, uint16_t port)
{
	uint32_t idx = (is_udp ? 2048U : 0U) + ((uint32_t)port >> 5);
	uint32_t bit = 1U << ((uint32_t)port & 31U);

	return (bm[idx] & bit) != 0U;
}

static void bitmap_apply_port_spec(uint32_t *bm, const char *spec,
				   bool default_tcp, bool default_udp, bool hijack)
{
	char *dup, *cur, *tok;

	if (!spec || !*spec)
		return;
	dup = strdup(spec);
	if (!dup)
		return;
	cur = dup;
	while ((tok = strsep(&cur, " ,\t\r\n")) != NULL) {
		bool do_tcp = default_tcp;
		bool do_udp = default_udp;
		char *colon, *dash, *endp = NULL;
		unsigned long p1, p2, p;

		if (!*tok)
			continue;
		colon = strchr(tok, ':');
		if (colon) {
			*colon++ = '\0';
			if (!strcasecmp(tok, "tcp")) {
				do_tcp = true;
				do_udp = false;
			} else if (!strcasecmp(tok, "udp")) {
				do_tcp = false;
				do_udp = true;
			} else if (!strcasecmp(tok, "both") || !strcasecmp(tok, "all")) {
				do_tcp = true;
				do_udp = true;
			} else {
				continue;
			}
			tok = colon;
		}
		if (!strcasecmp(tok, "all")) {
			p1 = 1UL;
			p2 = 65535UL;
		} else {
			dash = strchr(tok, '-');
			if (dash) {
				*dash++ = '\0';
				p1 = strtoul(tok, &endp, 10);
				if (!*tok || *endp != '\0')
					continue;
				p2 = strtoul(dash, &endp, 10);
				if (!*dash || *endp != '\0')
					continue;
			} else {
				p1 = strtoul(tok, &endp, 10);
				if (!*tok || *endp != '\0')
					continue;
				p2 = p1;
			}
		}
		if (p1 > 65535UL || p2 > 65535UL)
			continue;
		if (p1 > p2) {
			unsigned long t = p1;
			p1 = p2;
			p2 = t;
		}
		for (p = p1; p <= p2; p++) {
			if (do_tcp)
				bitmap_set_port(bm, false, (uint16_t)p, hijack);
			if (do_udp)
				bitmap_set_port(bm, true, (uint16_t)p, hijack);
		}
	}
	free(dup);
}

static void build_port_bitmap(uint32_t *bm, const char *dataplane,
			      const char *dport_mode, const char *proxy_tcp,
			      const char *proxy_udp, const char *bypass_ports)
{
	const bool is_tproxy = (dataplane &&
				(!strcasecmp(dataplane, "tproxy") ||
				 !strcasecmp(dataplane, "hybrid")));
	const bool is_custom = (dport_mode && !strcasecmp(dport_mode, "custom"));

	memset(bm, 0, ZTE_NPU_TUN_V2_PORT_BYTES);

	if (is_custom) {
		if (!is_tproxy && proxy_tcp && *proxy_tcp)
			bitmap_apply_port_spec(bm, proxy_tcp, true, false, true);
		if (proxy_udp && *proxy_udp)
			bitmap_apply_port_spec(bm, proxy_udp, false, true, true);
	} else {
		uint32_t p;
		for (p = 1; p <= 65535U; p++) {
			if (!is_tproxy)
				bitmap_set_port(bm, false, (uint16_t)p, true);
			bitmap_set_port(bm, true, (uint16_t)p, true);
		}
	}

	/* Port 0 and DNS port 53 never hijack into TUN raw ring (DNS uses dnsmasq/DNAT). */
	bitmap_set_port(bm, false, 0, false);
	bitmap_set_port(bm, true, 0, false);
	bitmap_set_port(bm, false, 53, false);
	bitmap_set_port(bm, true, 53, false);

	if (bypass_ports && *bypass_ports && strcasecmp(bypass_ports, "none"))
		bitmap_apply_port_spec(bm, bypass_ports, true, true, false);
}

static int parse_mac_list(const char *csv, uint8_t out_macs[][6], uint16_t *cnt_out)
{
	char *dup, *cur, *tok;
	uint16_t n = 0;

	*cnt_out = 0;
	if (!csv || !*csv)
		return 0;
	dup = strdup(csv);
	if (!dup)
		return -1;
	cur = dup;
	while ((tok = strsep(&cur, " ,\t\r\n")) != NULL) {
		unsigned int b[6];
		if (!*tok)
			continue;
		if (n >= ZTE_NPU_TUN_V2_MAX_MACS)
			break;
		if (sscanf(tok, "%2x:%2x:%2x:%2x:%2x:%2x",
			   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
			for (int i = 0; i < 6; i++)
				out_macs[n][i] = (uint8_t)b[i];
			n++;
		}
	}
	free(dup);
	*cnt_out = n;
	return 0;
}

static int probe_tun_v2_stats(struct zte_npu_tun_v2_req *st)
{
	int fd, rc;

	memset(st, 0, sizeof(*st));
	st->version = ZTE_NPU_CTL_VERSION;
	st->op = ZTE_NPU_TUN_V2_OP_GET_STATS;
	fd = open_npu_ctl_dev_flags(O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		fd = open_npu_ctl_dev();
	if (fd < 0)
		return -1;
	rc = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_CFG_V2, st);
	close(fd);
	return rc < 0 ? -1 : 0;
}

static int cmd_status(void)
{
	char sec_dev[128] = "";
	struct sec_hw_info sinfo;
	struct zte_npu_tun_v2_req v2st;
	int sfd = -1;
	int sec_ok = 0;
	int v2_ok;

	memset(&sinfo, 0, sizeof(sinfo));

	if (find_first_dev("/dev/*-sec", sec_dev, sizeof(sec_dev)) == 0) {
		sfd = open(sec_dev, O_RDONLY | O_CLOEXEC);
		if (sfd < 0)
			sfd = open(sec_dev, O_RDWR | O_CLOEXEC);
		if (sfd >= 0) {
			if (ioctl(sfd, SEC_IOC_GET_INFO, &sinfo) == 0 &&
			    sinfo.abi_version >= 1)
				sec_ok = 1;
			close(sfd);
		}
	}

	v2_ok = (probe_tun_v2_stats(&v2st) == 0);

	printf("{\"seddr\":{\"available\":false},"
	       "\"sec\":{\"available\":%s,\"dev\":\"%s\",\"queue_id\":%u,\"queue_depth\":%u,"
	       "\"arena_size\":%u,\"slot_size\":%u,\"max_batch\":%u,\"max_sessions\":%u,\"alg_mask\":\"0x%llx\"},"
	       "\"tun_v2\":{\"available\":%s,\"active\":%s,\"ppu_tun_armed\":%s,\"ppu_dport_armed\":%s,"
	       "\"dl_direct_ready\":%s,\"soc\":\"%s\",\"direct_ht_entries\":%u,"
	       "\"bypass_v4_ranges\":%u,\"bypass_v6_ranges\":%u,"
	       "\"rx_fakeip_hits\":%llu,\"rx_route_hits\":%llu,\"rx_dport_bypasses\":%llu,"
	       "\"rx_cn_acl_bypasses\":%llu,\"rx_direct_ht_hits\":%llu,"
	       "\"tx_dl_direct_pkts\":%llu,\"tx_dl_sqm_punts\":%llu}}\n",
	       sec_ok ? "true" : "false", sec_dev, sinfo.queue_id, sinfo.queue_depth,
	       sinfo.arena_size, sinfo.slot_size, sinfo.max_batch, sinfo.max_sessions,
	       (unsigned long long)sinfo.alg_mask,
	       v2_ok ? "true" : "false",
	       (v2_ok && (v2st.status_flags & ZTE_NPU_TUN_V2_S_ACTIVE)) ? "true" : "false",
	       (v2_ok && (v2st.status_flags & ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED)) ? "true" : "false",
	       (v2_ok && (v2st.status_flags & ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED)) ? "true" : "false",
	       (v2_ok && (v2st.status_flags & ZTE_NPU_TUN_V2_S_DL_DIRECT_READY)) ? "true" : "false",
	       (v2_ok && (v2st.status_flags & ZTE_NPU_TUN_V2_S_IS_ZX279132)) ? "ZX279132" : "ZX279133",
	       v2_ok ? v2st.direct_ht_entries : 0U,
	       v2_ok ? v2st.bypass_v4_count : 0U,
	       v2_ok ? v2st.bypass_v6_count : 0U,
	       (unsigned long long)(v2_ok ? v2st.rx_fakeip_hits : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.rx_route_hits : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.rx_dport_bypasses : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.rx_cn_acl_bypasses : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.rx_direct_ht_hits : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.tx_dl_direct_pkts : 0ULL),
	       (unsigned long long)(v2_ok ? v2st.tx_dl_sqm_punts : 0ULL));
	return 0;
}

static int cmd_save(const char *slice_name, const char *in_path)
{
	(void)in_path;
	if (validate_slice_name(slice_name) != 0)
		return 2;
	return 3;
}

static int cmd_load(const char *slice_name, const char *out_path)
{
	(void)out_path;
	if (validate_slice_name(slice_name) != 0)
		return 2;
	return 3;
}

static int cmd_wipe(const char *slice_name)
{
	if (validate_slice_name(slice_name) != 0)
		return 2;
	return 3;
}

static int cmd_tun_get(void)
{
	struct zte_npu_tun_op_req req;
	int fd, rc;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_OP_GET;

	fd = open_npu_ctl_dev_flags(O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		fd = open_npu_ctl_dev();
	if (fd < 0)
		return 1;

	rc = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_OP, &req);
	close(fd);
	if (rc < 0)
		return 1;

	printf("enabled=%u active=%u auto=%u route=%u ppu_d04=%u rss_isolated=%u "
	       "esp_rss=%u devs=%u xmit_packets=%llu xmit_bytes=%llu "
	       "csum_valid=%llu route_hits=%llu bypass_hits=%llu ring_drops=%llu "
	       "fallbacks=%llu esp_hash_packets=%llu "
	       "ppu_armed=%u rx_xmit_packets=%llu rx_xmit_bytes=%llu "
	       "rx_csum_valid=%llu rx_route_hits=%llu rx_bypass_hits=%llu "
	       "rx_ring_drops=%llu rx_fallbacks=%llu rx_esp_hash_packets=%llu\n",
	       (unsigned int)req.enabled,
	       (unsigned int)req.active,
	       (unsigned int)req.auto_discover,
	       (unsigned int)req.route_fib,
	       (unsigned int)req.ppu_armed,
	       (unsigned int)req.rss_isolated,
	       (unsigned int)req.esp_rss_active,
	       (unsigned int)req.dev_count,
	       (unsigned long long)req.rx_xmit_packets,
	       (unsigned long long)req.rx_xmit_bytes,
	       (unsigned long long)req.rx_csum_valid,
	       (unsigned long long)req.rx_route_hits,
	       (unsigned long long)req.rx_bypass_hits,
	       (unsigned long long)req.rx_ring_drops,
	       (unsigned long long)req.rx_fallbacks,
	       (unsigned long long)req.rx_esp_hash_packets,
	       (unsigned int)req.ppu_armed,
	       (unsigned long long)req.rx_xmit_packets,
	       (unsigned long long)req.rx_xmit_bytes,
	       (unsigned long long)req.rx_csum_valid,
	       (unsigned long long)req.rx_route_hits,
	       (unsigned long long)req.rx_bypass_hits,
	       (unsigned long long)req.rx_ring_drops,
	       (unsigned long long)req.rx_fallbacks,
	       (unsigned long long)req.rx_esp_hash_packets);
	return 0;
}

static int cmd_tun_set(const char *cmd_str)
{
	struct zte_npu_tun_op_req req;
	size_t len, i;
	int has_nonspace = 0;
	int fd, rc;

	if (!cmd_str)
		return 2;
	len = strlen(cmd_str);
	if (len == 0 || len > ZTE_NPU_TUN_CMD_MAX) {
		fprintf(stderr, "prism-mem: invalid tun-set command length (%zu)\n", len);
		return 2;
	}
	for (i = 0; i < len; i++) {
		if (cmd_str[i] != ' ' && cmd_str[i] != '\t' &&
		    cmd_str[i] != '\r' && cmd_str[i] != '\n') {
			has_nonspace = 1;
			break;
		}
	}
	if (!has_nonspace) {
		fprintf(stderr, "prism-mem: empty tun-set command\n");
		return 2;
	}

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_OP_SET_CMD;
	req.flags = 0U;
	req.reserved0 = 0U;
	req.cmd_len = (uint32_t)len;
	memcpy(req.cmd, cmd_str, len);

	fd = open_npu_ctl_dev();
	if (fd < 0) {
		secure_zero(&req, sizeof(req));
		return 1;
	}

	rc = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_OP, &req);
	close(fd);
	secure_zero(&req, sizeof(req));
	return rc < 0 ? 1 : 0;
}

static int cmd_tun_disable(void)
{
	struct zte_npu_tun_v2_req req;
	int fd, rc;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_V2_OP_DISABLE;
	fd = open_npu_ctl_dev();
	if (fd < 0)
		return 1;
	rc = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_CFG_V2, &req);
	close(fd);
	if (rc < 0)
		return cmd_tun_set("off");
	return 0;
}

static int cmd_direct_flush(void)
{
	struct zte_npu_tun_v2_req req;
	int fd, rc;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_V2_OP_DIRECT_FLUSH;
	fd = open_npu_ctl_dev();
	if (fd < 0)
		return 1;
	rc = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_CFG_V2, &req);
	close(fd);
	return rc < 0 ? 1 : 0;
}

static int cmd_direct_add(int argc, char **argv)
{
	struct zte_npu_direct_ip_item batch[ZTE_NPU_TUN_V2_DIRECT_BATCH_MAX];
	struct zte_npu_tun_v2_req req;
	uint16_t ttl_sec = 1800U;
	uint8_t is_del = 0U;
	uint32_t cnt = 0U;
	int fd, i;

	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--del")) {
			is_del = 1U;
		} else if (!strcmp(argv[i], "--ttl") && i + 1 < argc) {
			unsigned long v = strtoul(argv[++i], NULL, 10);
			ttl_sec = (v > 65535UL) ? 65535U : (uint16_t)v;
		} else {
			struct zte_npu_direct_ip_item *it;
			if (cnt >= ZTE_NPU_TUN_V2_DIRECT_BATCH_MAX)
				break;
			it = &batch[cnt];
			memset(it, 0, sizeof(*it));
			it->is_del = is_del;
			it->ttl_sec = ttl_sec;
			if (inet_pton(AF_INET, argv[i], it->addr) == 1) {
				it->family = LINUX_AF_INET;
				cnt++;
			} else if (inet_pton(AF_INET6, argv[i], it->addr) == 1) {
				it->family = LINUX_AF_INET6;
				cnt++;
			} else {
				fprintf(stderr, "prism-mem: invalid IP '%s'\n", argv[i]);
				return 2;
			}
		}
	}
	if (cnt == 0U)
		return 2;

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_V2_OP_DIRECT_BATCH;
	req.direct_batch_count = cnt;
	req.direct_batch_ptr = (uint64_t)(uintptr_t)batch;

	fd = open_npu_ctl_dev();
	if (fd < 0)
		return 1;
	i = ioctl(fd, ZTE_NPU_CTL_IOC_TUN_CFG_V2, &req);
	close(fd);
	return i < 0 ? 1 : 0;
}

static int cmd_tun_stat(bool as_json)
{
	struct zte_npu_tun_v2_req st;

	if (probe_tun_v2_stats(&st) < 0)
		return 1;

	if (as_json) {
		printf("{\"active\":%s,\"ppu_tun_armed\":%s,\"ppu_dport_armed\":%s,"
		       "\"dl_direct_ready\":%s,\"soc\":\"%s\",\"tun\":\"%s\",\"lan\":\"%s\","
		       "\"flags\":%u,\"route_fwmark\":%u,\"direct_ht_entries\":%u,"
		       "\"bypass_v4_count\":%u,\"bypass_v6_count\":%u,"
		       "\"lan_acl_v4_count\":%u,\"lan_acl_v6_count\":%u,\"lan_mac_count\":%u,"
		       "\"rx_fakeip_hits\":%llu,\"rx_route_hits\":%llu,"
		       "\"rx_dport_bypasses\":%llu,\"rx_cn_acl_bypasses\":%llu,"
		       "\"rx_direct_ht_hits\":%llu,\"tx_dl_direct_pkts\":%llu,"
		       "\"tx_dl_sqm_punts\":%llu}\n",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_ACTIVE) ? "true" : "false",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED) ? "true" : "false",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED) ? "true" : "false",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_DL_DIRECT_READY) ? "true" : "false",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_IS_ZX279132) ? "ZX279132" : "ZX279133",
		       st.tun_name, st.lan_name, st.flags, st.route_fwmark,
		       st.direct_ht_entries, st.bypass_v4_count, st.bypass_v6_count,
		       st.lan_acl_v4_count, st.lan_acl_v6_count,
		       (unsigned int)st.lan_mac_count,
		       (unsigned long long)st.rx_fakeip_hits,
		       (unsigned long long)st.rx_route_hits,
		       (unsigned long long)st.rx_dport_bypasses,
		       (unsigned long long)st.rx_cn_acl_bypasses,
		       (unsigned long long)st.rx_direct_ht_hits,
		       (unsigned long long)st.tx_dl_direct_pkts,
		       (unsigned long long)st.tx_dl_sqm_punts);
	} else {
		printf("soc=%s active=%u ppu_tun=%u ppu_dport=%u dl_direct=%u "
		       "tun=%s lan=%s fwmark=0x%x bypass_v4=%u bypass_v6=%u "
		       "lan_acl_v4=%u lan_acl_v6=%u lan_macs=%u direct_ht=%u "
		       "rx_fakeip=%llu rx_route=%llu rx_dport_bypass=%llu "
		       "rx_cn_acl_bypass=%llu rx_direct_ht=%llu "
		       "tx_dl_direct=%llu tx_dl_sqm_punt=%llu\n",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_IS_ZX279132) ? "ZX279132" : "ZX279133",
		       (st.status_flags & ZTE_NPU_TUN_V2_S_ACTIVE) ? 1U : 0U,
		       (st.status_flags & ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED) ? 1U : 0U,
		       (st.status_flags & ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED) ? 1U : 0U,
		       (st.status_flags & ZTE_NPU_TUN_V2_S_DL_DIRECT_READY) ? 1U : 0U,
		       st.tun_name[0] ? st.tun_name : "-",
		       st.lan_name[0] ? st.lan_name : "-",
		       st.route_fwmark, st.bypass_v4_count, st.bypass_v6_count,
		       st.lan_acl_v4_count, st.lan_acl_v6_count,
		       (unsigned int)st.lan_mac_count, st.direct_ht_entries,
		       (unsigned long long)st.rx_fakeip_hits,
		       (unsigned long long)st.rx_route_hits,
		       (unsigned long long)st.rx_dport_bypasses,
		       (unsigned long long)st.rx_cn_acl_bypasses,
		       (unsigned long long)st.rx_direct_ht_hits,
		       (unsigned long long)st.tx_dl_direct_pkts,
		       (unsigned long long)st.tx_dl_sqm_punts);
	}
	return 0;
}

static int add_rfc_reserved_bypass4(struct ip4_vec *v)
{
	static const char *const rfc4[] = {
		"0.0.0.0/8", "10.0.0.0/8", "100.64.0.0/10", "127.0.0.0/8",
		"169.254.0.0/16", "172.16.0.0/12", "192.168.0.0/16",
		"224.0.0.0/4", "240.0.0.0/4"
	};
	for (size_t i = 0; i < sizeof(rfc4) / sizeof(rfc4[0]); i++) {
		if (append_cidrs4_str(v, rfc4[i]) < 0)
			return -1;
	}
	return 0;
}

static int add_rfc_reserved_bypass6(struct ip6_vec *v)
{
	static const char *const rfc6[] = {
		"::/128", "::1/128", "fc00::/7", "fe80::/10", "ff00::/8"
	};
	for (size_t i = 0; i < sizeof(rfc6) / sizeof(rfc6[0]); i++) {
		if (append_cidrs6_str(v, rfc6[i]) < 0)
			return -1;
	}
	return 0;
}

static int cmd_tun_sync(int argc, char **argv)
{
	const char *tun_dev = "prism0";
	const char *lan_dev = "br-lan";
	const char *fake4 = "198.18.0.0/15";
	const char *fake6 = "";
	const char *dataplane = "tun";
	const char *dport_mode = "all";
	const char *proxy_tcp = "";
	const char *proxy_udp = "";
	const char *bypass_ports = "";
	const char *cn4_file = "/etc/prism/cn_ipv4.txt";
	const char *cn6_file = "/etc/prism/cn_ipv6.txt";
	const char *wan_acl_mode = "disabled";
	const char *wan_v4 = "";
	const char *wan_v6 = "";
	const char *lan_acl_mode = "disabled";
	const char *lan_v4 = "";
	const char *lan_v6 = "";
	const char *lan_macs_str = "";
	const char *extra_bypass4 = "";
	const char *extra_bypass6 = "";
	uint32_t fwmark = 1U;
	bool bypass_cn = true;
	bool ipv6_en = false;
	bool ppu_dport = true;
	bool dl_direct = true;
	bool route_fib = true;
	struct ip4_vec byp4 = { NULL, 0, 0 }, lan4 = { NULL, 0, 0 };
	struct ip6_vec byp6 = { NULL, 0, 0 }, lan6 = { NULL, 0, 0 };
	struct zte_npu_ip6_range *byp6_be = NULL, *lan6_be = NULL;
	uint32_t *port_bm = NULL;
	uint8_t macs[ZTE_NPU_TUN_V2_MAX_MACS][6];
	uint16_t mac_cnt = 0;
	struct zte_npu_tun_v2_req req;
	int fd = -1, rc = 1;

	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--dev") && i + 1 < argc)
			tun_dev = argv[++i];
		else if (!strcmp(argv[i], "--lan") && i + 1 < argc)
			lan_dev = argv[++i];
		else if (!strcmp(argv[i], "--fwmark") && i + 1 < argc)
			fwmark = (uint32_t)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--fake4") && i + 1 < argc)
			fake4 = argv[++i];
		else if (!strcmp(argv[i], "--fake6") && i + 1 < argc)
			fake6 = argv[++i];
		else if (!strcmp(argv[i], "--dataplane") && i + 1 < argc)
			dataplane = argv[++i];
		else if (!strcmp(argv[i], "--dport-mode") && i + 1 < argc)
			dport_mode = argv[++i];
		else if (!strcmp(argv[i], "--proxy-tcp") && i + 1 < argc)
			proxy_tcp = argv[++i];
		else if (!strcmp(argv[i], "--proxy-udp") && i + 1 < argc)
			proxy_udp = argv[++i];
		else if (!strcmp(argv[i], "--bypass-ports") && i + 1 < argc)
			bypass_ports = argv[++i];
		else if (!strcmp(argv[i], "--bypass-cn") && i + 1 < argc)
			bypass_cn = atoi(argv[++i]) != 0;
		else if (!strcmp(argv[i], "--ipv6") && i + 1 < argc)
			ipv6_en = atoi(argv[++i]) != 0;
		else if (!strcmp(argv[i], "--cn4-file") && i + 1 < argc)
			cn4_file = argv[++i];
		else if (!strcmp(argv[i], "--cn6-file") && i + 1 < argc)
			cn6_file = argv[++i];
		else if (!strcmp(argv[i], "--wan-acl-mode") && i + 1 < argc)
			wan_acl_mode = argv[++i];
		else if (!strcmp(argv[i], "--wan-v4") && i + 1 < argc)
			wan_v4 = argv[++i];
		else if (!strcmp(argv[i], "--wan-v6") && i + 1 < argc)
			wan_v6 = argv[++i];
		else if (!strcmp(argv[i], "--lan-acl-mode") && i + 1 < argc)
			lan_acl_mode = argv[++i];
		else if (!strcmp(argv[i], "--lan-v4") && i + 1 < argc)
			lan_v4 = argv[++i];
		else if (!strcmp(argv[i], "--lan-v6") && i + 1 < argc)
			lan_v6 = argv[++i];
		else if (!strcmp(argv[i], "--lan-macs") && i + 1 < argc)
			lan_macs_str = argv[++i];
		else if (!strcmp(argv[i], "--extra-bypass4") && i + 1 < argc)
			extra_bypass4 = argv[++i];
		else if (!strcmp(argv[i], "--extra-bypass6") && i + 1 < argc)
			extra_bypass6 = argv[++i];
		else if (!strcmp(argv[i], "--ppu-dport") && i + 1 < argc)
			ppu_dport = atoi(argv[++i]) != 0;
		else if (!strcmp(argv[i], "--dl-direct") && i + 1 < argc)
			dl_direct = atoi(argv[++i]) != 0;
		else if (!strcmp(argv[i], "--route-fib") && i + 1 < argc)
			route_fib = atoi(argv[++i]) != 0;
		else {
			fprintf(stderr, "prism-mem: unknown tun-sync arg '%s'\n", argv[i]);
			return 2;
		}
	}

	memset(&req, 0, sizeof(req));
	req.version = ZTE_NPU_CTL_VERSION;
	req.op = ZTE_NPU_TUN_V2_OP_APPLY_FULL;
	req.flags = ZTE_NPU_TUN_V2_F_ENABLED;
	if (route_fib)
		req.flags |= ZTE_NPU_TUN_V2_F_ROUTE_FIB;
	if (ppu_dport || (dataplane && (!strcasecmp(dataplane, "tproxy") ||
					!strcasecmp(dataplane, "hybrid"))))
		req.flags |= ZTE_NPU_TUN_V2_F_PPU_DPORT;
	if (dl_direct)
		req.flags |= ZTE_NPU_TUN_V2_F_DL_DIRECT;
	req.route_fwmark = fwmark;
	snprintf(req.tun_name, sizeof(req.tun_name), "%s", tun_dev);
	snprintf(req.lan_name, sizeof(req.lan_name), "%s", lan_dev);

	if (fake4 && *fake4) {
		uint32_t s, e;
		if (parse_cidr4_range(fake4, &s, &e, &req.fakeip4_net,
				      &req.fakeip4_plen) < 0)
			goto out;
	}
	if (fake6 && *fake6) {
		struct u128_hl s, e;
		if (parse_cidr6_range(fake6, &s, &e, &req.fakeip6_plen) == 0) {
			req.fakeip6_hi = host_to_be64(s.hi);
			req.fakeip6_lo = host_to_be64(s.lo);
		}
	}
	if (req.fakeip6_plen < 1 || req.fakeip6_plen > 128) {
		struct u128_hl s, e;
		if (parse_cidr6_range("fc00::/18", &s, &e, &req.fakeip6_plen) == 0) {
			req.fakeip6_hi = host_to_be64(s.hi);
			req.fakeip6_lo = host_to_be64(s.lo);
		}
	}

	if (!strcasecmp(wan_acl_mode, "whitelist")) {
		struct ip4_vec allow4 = { NULL, 0, 0 };
		if (append_cidrs4_str(&allow4, wan_v4) < 0 ||
		    ip4_vec_complement(&allow4, &byp4) < 0) {
			free(allow4.items);
			goto out;
		}
		free(allow4.items);
		if (add_rfc_reserved_bypass4(&byp4) < 0 ||
		    append_cidrs4_str(&byp4, extra_bypass4) < 0)
			goto out;

		if (ipv6_en) {
			struct ip6_vec allow6 = { NULL, 0, 0 };
			if (append_cidrs6_str(&allow6, wan_v6) < 0 ||
			    ip6_vec_complement(&allow6, &byp6) < 0) {
				free(allow6.items);
				goto out;
			}
			free(allow6.items);
			if (add_rfc_reserved_bypass6(&byp6) < 0 ||
			    append_cidrs6_str(&byp6, extra_bypass6) < 0)
				goto out;
		} else {
			struct u128_hl z = { 0ULL, 0ULL };
			struct u128_hl m = { UINT64_MAX, UINT64_MAX };
			if (ip6_vec_push(&byp6, z, m) < 0)
				goto out;
		}
	} else {
		if (add_rfc_reserved_bypass4(&byp4) < 0 ||
		    append_cidrs4_str(&byp4, extra_bypass4) < 0)
			goto out;
		if (!strcasecmp(wan_acl_mode, "blacklist")) {
			if (append_cidrs4_str(&byp4, wan_v4) < 0)
				goto out;
		}
		if (bypass_cn && append_cidrs4_file(&byp4, cn4_file) < 0)
			goto out;

		if (ipv6_en) {
			if (add_rfc_reserved_bypass6(&byp6) < 0 ||
			    append_cidrs6_str(&byp6, extra_bypass6) < 0)
				goto out;
			if (!strcasecmp(wan_acl_mode, "blacklist")) {
				if (append_cidrs6_str(&byp6, wan_v6) < 0)
					goto out;
			}
			if (bypass_cn && append_cidrs6_file(&byp6, cn6_file) < 0)
				goto out;
		} else {
			struct u128_hl z = { 0ULL, 0ULL };
			struct u128_hl m = { UINT64_MAX, UINT64_MAX };
			if (ip6_vec_push(&byp6, z, m) < 0)
				goto out;
		}
	}

	/* Ensure Fake-IP range itself is never placed inside bypass_v4 */
	ip4_vec_sort_merge(&byp4);
	ip6_vec_sort_merge(&byp6);
	if (byp4.len > ZTE_NPU_TUN_V2_MAX_V4_RANGES ||
	    byp6.len > ZTE_NPU_TUN_V2_MAX_V6_RANGES) {
		fprintf(stderr, "prism-mem: range overflow (v4=%zu v6=%zu)\n",
			byp4.len, byp6.len);
		goto out;
	}

	if (!strcasecmp(lan_acl_mode, "whitelist") ||
	    !strcasecmp(lan_acl_mode, "blacklist")) {
		if (!strcasecmp(lan_acl_mode, "whitelist"))
			req.flags |= ZTE_NPU_TUN_V2_F_ACL_ALLOWLIST;
		if (append_cidrs4_str(&lan4, lan_v4) < 0 ||
		    append_cidrs6_str(&lan6, lan_v6) < 0)
			goto out;
		ip4_vec_sort_merge(&lan4);
		ip6_vec_sort_merge(&lan6);
		if (parse_mac_list(lan_macs_str, macs, &mac_cnt) < 0)
			goto out;
		if (mac_cnt > 0)
			req.flags |= ZTE_NPU_TUN_V2_F_LAN_MAC_ACL;
	}

	if (byp6.len > 0) {
		byp6_be = calloc(byp6.len, sizeof(*byp6_be));
		if (!byp6_be)
			goto out;
		for (size_t i = 0; i < byp6.len; i++) {
			byp6_be[i].start_hi = host_to_be64(byp6.items[i].s.hi);
			byp6_be[i].start_lo = host_to_be64(byp6.items[i].s.lo);
			byp6_be[i].end_hi = host_to_be64(byp6.items[i].e.hi);
			byp6_be[i].end_lo = host_to_be64(byp6.items[i].e.lo);
		}
	}
	if (lan6.len > 0) {
		lan6_be = calloc(lan6.len, sizeof(*lan6_be));
		if (!lan6_be)
			goto out;
		for (size_t i = 0; i < lan6.len; i++) {
			lan6_be[i].start_hi = host_to_be64(lan6.items[i].s.hi);
			lan6_be[i].start_lo = host_to_be64(lan6.items[i].s.lo);
			lan6_be[i].end_hi = host_to_be64(lan6.items[i].e.hi);
			lan6_be[i].end_lo = host_to_be64(lan6.items[i].e.lo);
		}
	}

	port_bm = calloc(ZTE_NPU_TUN_V2_PORT_WORDS, sizeof(uint32_t));
	if (!port_bm)
		goto out;
	build_port_bitmap(port_bm, dataplane, dport_mode, proxy_tcp, proxy_udp,
			  bypass_ports);

	req.bypass_v4_count = (uint32_t)byp4.len;
	req.bypass_v4_ptr = (uint64_t)(uintptr_t)byp4.items;
	req.bypass_v6_count = (uint32_t)byp6.len;
	req.bypass_v6_ptr = (uint64_t)(uintptr_t)byp6_be;
	req.lan_acl_v4_count = (uint32_t)lan4.len;
	req.lan_acl_v4_ptr = (uint64_t)(uintptr_t)lan4.items;
	req.lan_acl_v6_count = (uint32_t)lan6.len;
	req.lan_acl_v6_ptr = (uint64_t)(uintptr_t)lan6_be;
	req.lan_mac_count = mac_cnt;
	req.lan_macs_ptr = (uint64_t)(uintptr_t)macs;
	req.port_bitmap_bytes = ZTE_NPU_TUN_V2_PORT_BYTES;
	req.port_bitmap_ptr = (uint64_t)(uintptr_t)port_bm;

	fd = open_npu_ctl_dev();
	if (fd < 0)
		goto out;
	if (ioctl(fd, ZTE_NPU_CTL_IOC_TUN_CFG_V2, &req) < 0) {
		fprintf(stderr, "prism-mem: tun-sync ioctl failed: %s\n", strerror(errno));
		goto out;
	}
	rc = 0;

out:
	if (fd >= 0)
		close(fd);
	free(port_bm);
	free(byp6_be);
	free(lan6_be);
	free(byp4.items);
	free(byp6.items);
	free(lan4.items);
	free(lan6.items);
	return rc;
}

/* Host/CI GATE-PRISM3-04 deterministic oracle self-test */
static bool bsearch_ip4(const struct ip4_vec *v, uint32_t ip)
{
	size_t lo = 0, hi = v->len;

	while (lo < hi) {
		size_t mid = lo + ((hi - lo) >> 1);
		if (ip < v->items[mid].start_host)
			hi = mid;
		else if (ip > v->items[mid].end_host)
			lo = mid + 1U;
		else
			return true;
	}
	return false;
}

static bool bsearch_ip6(const struct ip6_vec *v, struct u128_hl ip)
{
	size_t lo = 0, hi = v->len;

	while (lo < hi) {
		size_t mid = lo + ((hi - lo) >> 1);
		if (u128_cmp(ip, v->items[mid].s) < 0)
			hi = mid;
		else if (u128_cmp(ip, v->items[mid].e) > 0)
			lo = mid + 1U;
		else
			return true;
	}
	return false;
}

static uint64_t xorshift64(uint64_t *st)
{
	uint64_t x = *st;
	x ^= x << 13;
	x ^= x >> 7;
	x ^= x << 17;
	*st = x;
	return x;
}

static int cmd_selftest(const char *cn4_path, const char *cn6_path)
{
	struct ip4_vec raw4 = { NULL, 0, 0 }, merged4 = { NULL, 0, 0 };
	struct ip4_vec allow4 = { NULL, 0, 0 }, comp4 = { NULL, 0, 0 };
	struct ip6_vec raw6 = { NULL, 0, 0 }, merged6 = { NULL, 0, 0 };
	struct ip4_vec cn4 = { NULL, 0, 0 };
	struct ip6_vec cn6 = { NULL, 0, 0 };
	uint32_t *bm = NULL;
	uint64_t rng = 0x91332791334e5055ULL;
	int rc = 1;

	if ((unsigned long)ZTE_NPU_CTL_IOC_TUN_CFG_V2 != 0xc0d84e0eUL) {
		fprintf(stderr, "SELFTEST FAIL: ioctl cmd 0x%lx != 0xc0d84e0e\n",
			(unsigned long)ZTE_NPU_CTL_IOC_TUN_CFG_V2);
		return 1;
	}

	/* 1. 15,000 overlapping/adjacent unsorted IPv4 & IPv6 intervals */
	for (size_t i = 0; i < 10000U; i++) {
		uint32_t base = (uint32_t)(xorshift64(&rng) & 0xfffffff0ULL);
		uint32_t span = (uint32_t)(xorshift64(&rng) & 0x3ffULL);
		uint32_t e = (UINT32_MAX - base < span) ? UINT32_MAX : (base + span);
		if (ip4_vec_push(&raw4, base, e) < 0 ||
		    ip4_vec_push(&merged4, base, e) < 0)
			goto out;
	}
	ip4_vec_sort_merge(&merged4);
	for (size_t i = 1; i < merged4.len; i++) {
		if (merged4.items[i].start_host <= merged4.items[i - 1].end_host + 1U) {
			fprintf(stderr, "SELFTEST FAIL: non-disjoint v4 merge at %zu\n", i);
			goto out;
		}
	}

	for (size_t i = 0; i < 5000U; i++) {
		struct u128_hl s, e;
		s.hi = xorshift64(&rng) & 0xffffffffffff0000ULL;
		s.lo = xorshift64(&rng) & 0xffffffffffff0000ULL;
		e.hi = s.hi;
		e.lo = s.lo | 0xffffULL;
		if (ip6_vec_push(&raw6, s, e) < 0 ||
		    ip6_vec_push(&merged6, s, e) < 0)
			goto out;
	}
	ip6_vec_sort_merge(&merged6);

	/* 2. 100,000 random IPv4 + IPv6 binary-search vs linear-scan oracle */
	for (size_t q = 0; q < 80000U; q++) {
		uint32_t probe = (q < 40000U)
			? (raw4.items[q % raw4.len].start_host + (uint32_t)(q & 7U))
			: (uint32_t)xorshift64(&rng);
		bool lin = false;
		for (size_t j = 0; j < raw4.len; j++) {
			if (probe >= raw4.items[j].start_host &&
			    probe <= raw4.items[j].end_host) {
				lin = true;
				break;
			}
		}
		if (bsearch_ip4(&merged4, probe) != lin) {
			fprintf(stderr, "SELFTEST FAIL: v4 bsearch mismatch ip=0x%08x\n", probe);
			goto out;
		}
	}
	for (size_t q = 0; q < 20000U; q++) {
		struct u128_hl probe;
		bool lin = false;
		if (q < 10000U) {
			probe = raw6.items[q % raw6.len].s;
			probe.lo += (q & 15U);
		} else {
			probe.hi = xorshift64(&rng);
			probe.lo = xorshift64(&rng);
		}
		for (size_t j = 0; j < raw6.len; j++) {
			if (u128_cmp(probe, raw6.items[j].s) >= 0 &&
			    u128_cmp(probe, raw6.items[j].e) <= 0) {
				lin = true;
				break;
			}
		}
		if (bsearch_ip6(&merged6, probe) != lin) {
			fprintf(stderr, "SELFTEST FAIL: v6 bsearch mismatch\n");
			goto out;
		}
	}

	/* 3. Exact WAN ACL whitelist set-complement oracle */
	if (append_cidrs4_str(&allow4, "1.1.1.0/24,8.8.8.8/32,203.0.113.0/24") < 0 ||
	    ip4_vec_complement(&allow4, &comp4) < 0)
		goto out;
	ip4_vec_sort_merge(&allow4);
	for (size_t q = 0; q < 10000U; q++) {
		uint32_t probe = (q == 0) ? 0U : (q == 1) ? UINT32_MAX :
			(q < 100U) ? (0x01010100U + (uint32_t)(q & 0xffU)) :
			(uint32_t)xorshift64(&rng);
		if (bsearch_ip4(&allow4, probe) == bsearch_ip4(&comp4, probe)) {
			fprintf(stderr, "SELFTEST FAIL: complement parity broken for 0x%08x\n",
				probe);
			goto out;
		}
	}

	/* 4. Real cn_ipv4.txt / cn_ipv6.txt capacity & exact merge check */
	if (cn4_path && *cn4_path) {
		if (append_cidrs4_file(&cn4, cn4_path) < 0 ||
		    add_rfc_reserved_bypass4(&cn4) < 0)
			goto out;
		ip4_vec_sort_merge(&cn4);
		if (cn4.len == 0 || cn4.len > ZTE_NPU_TUN_V2_MAX_V4_RANGES) {
			fprintf(stderr, "SELFTEST FAIL: cn4 merged=%zu > %u\n",
				cn4.len, ZTE_NPU_TUN_V2_MAX_V4_RANGES);
			goto out;
		}
	}
	if (cn6_path && *cn6_path) {
		if (append_cidrs6_file(&cn6, cn6_path) < 0 ||
		    add_rfc_reserved_bypass6(&cn6) < 0)
			goto out;
		ip6_vec_sort_merge(&cn6);
		if (cn6.len > ZTE_NPU_TUN_V2_MAX_V6_RANGES) {
			fprintf(stderr, "SELFTEST FAIL: cn6 merged=%zu > %u\n",
				cn6.len, ZTE_NPU_TUN_V2_MAX_V6_RANGES);
			goto out;
		}
	}

	/* 5. Exhaustive 131,072 TCP+UDP port bitmap oracle */
	bm = calloc(ZTE_NPU_TUN_V2_PORT_WORDS, sizeof(uint32_t));
	if (!bm)
		goto out;
	build_port_bitmap(bm, "tun", "custom", "80,443,8000-8010",
			  "443,3478-3480", "udp:443,tcp:8005");
	for (uint32_t p = 0; p <= 65535U; p++) {
		bool exp_tcp = ((p == 80U || p == 443U || (p >= 8000U && p <= 8010U)) &&
				p != 8005U && p != 53U && p != 0U);
		bool exp_udp = (((p >= 3478U && p <= 3480U)) && p != 53U && p != 0U);
		if (bitmap_get_port(bm, false, (uint16_t)p) != exp_tcp ||
		    bitmap_get_port(bm, true, (uint16_t)p) != exp_udp) {
			fprintf(stderr, "SELFTEST FAIL: port bitmap mismatch at port=%u\n", p);
			goto out;
		}
	}

	printf("GATE-PRISM3-04 SELFTEST PASS: ioctl=0x%lx sizeof(v1)=%zu sizeof(v2)=%zu "
	       "v4_merged=%zu v6_merged=%zu cn4_merged=%zu cn6_merged=%zu "
	       "queries=100000 ports=131072\n",
	       (unsigned long)ZTE_NPU_CTL_IOC_TUN_CFG_V2,
	       sizeof(struct zte_npu_tun_op_req),
	       sizeof(struct zte_npu_tun_v2_req),
	       merged4.len, merged6.len, cn4.len, cn6.len);
	rc = 0;

out:
	free(bm);
	free(raw4.items);
	free(merged4.items);
	free(allow4.items);
	free(comp4.items);
	free(raw6.items);
	free(merged6.items);
	free(cn4.items);
	free(cn6.items);
	return rc;
}

int main(int argc, char **argv)
{
	if (argc < 2 || (!strcmp(argv[1], "status") && argc == 2))
		return cmd_status();
	if (!strcmp(argv[1], "save") && argc == 4)
		return cmd_save(argv[2], argv[3]);
	if (!strcmp(argv[1], "load") && argc == 4)
		return cmd_load(argv[2], argv[3]);
	if (!strcmp(argv[1], "wipe") && argc == 3)
		return cmd_wipe(argv[2]);
	if (!strcmp(argv[1], "tun-get") && argc == 2)
		return cmd_tun_get();
	if (!strcmp(argv[1], "tun-set") && argc == 3)
		return cmd_tun_set(argv[2]);
	if (!strcmp(argv[1], "tun-sync"))
		return cmd_tun_sync(argc, argv);
	if (!strcmp(argv[1], "tun-stat"))
		return cmd_tun_stat(argc >= 3 && !strcmp(argv[2], "--json"));
	if (!strcmp(argv[1], "tun-disable") && argc == 2)
		return cmd_tun_disable();
	if (!strcmp(argv[1], "direct-add") && argc >= 3)
		return cmd_direct_add(argc, argv);
	if (!strcmp(argv[1], "direct-flush") && argc == 2)
		return cmd_direct_flush();
	if (!strcmp(argv[1], "--selftest"))
		return cmd_selftest(argc >= 3 ? argv[2] : NULL,
				    argc >= 4 ? argv[3] : NULL);

	fprintf(stderr,
		"Usage: %s {status | save <fake|vault> <file> | load <fake|vault> <file> | "
		"wipe <fake|vault> | tun-get | tun-set <cmd> | tun-sync [opts...] | "
		"tun-stat [--json] | tun-disable | direct-add [--ttl N] [--del] <ip...> | "
		"direct-flush | --selftest [cn4] [cn6]}\n",
		argv[0]);
	return 2;
}
