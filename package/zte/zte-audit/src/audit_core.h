/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_core.h - pure C11 core of the ZTE network behaviour audit daemon
 *
 * No libubox/libubus/libuci dependency: the ring, the configuration file
 * parser, the terminal enrichment tables, the filter/pagination engine, the
 * JSON serialisation and the CSV exporter all live here so they can be unit
 * tested on a build host with the package self-test build option.
 *
 * Threading model:
 *   - zam_ring is protected by its own pthread_rwlock: exactly one writer
 *     (the ioctl poll thread) and any number of concurrent readers (ubus).
 *   - struct zam_enrich is protected by the caller (daemon uses a pthread
 *     rwlock) and is only ever swapped/reloaded by the poll thread.
 */
#ifndef ZTE_AUDIT_CORE_H
#define ZTE_AUDIT_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>

#include "zte_audit_uapi.h"

#define ZAM_RING_SIZE_MIN	64U
#define ZAM_RING_SIZE_MAX	ZTE_SQM_AUDIT_RING_MAX
#define ZAM_DOMAIN_MAX		96
#define ZAM_HOST_MAX		48
#define ZAM_NAME_MAX		48
#define ZAM_FILTER_MAX		64
#define ZAM_LIST_LIMIT_MAX	200U
#define ZAM_LIST_LIMIT_DEFAULT	50U
#define ZAM_MAX_APPS		1024U
#define ZAM_MAX_ALIASES		64U
#define ZAM_MAX_LEASES		256U
#define ZAM_MAX_DEVICES		128U
#define ZAM_DEV_TOPS		8U
#define ZAM_ENGINE_BUCKETS	6	/* tls, http, dns, quic_meta, quic_sni, unknown */

/* Effective (default) values, contract CONTRACT-P1.md section 3. */
#define ZAM_DEFAULT_ENABLED		1
#define ZAM_DEFAULT_SAMPLE_LEN		512
#define ZAM_DEFAULT_POLL_MS		1000
#define ZAM_DEFAULT_RING_SIZE		4096
#define ZAM_DEFAULT_MASK_MAC		0
#define ZAM_DEFAULT_MASK_IP		0
#define ZAM_DEFAULT_DNS_DEDUPE_SEC	60
#define ZAM_DEFAULT_HTTP		1
#define ZAM_DEFAULT_TLS			1
#define ZAM_DEFAULT_DNS			1
#define ZAM_DEFAULT_QUIC_META		1
/* QUIC Initial SNI decryption is experimental and defaults to off. */
#define ZAM_DEFAULT_QUIC		0
/* P2 persistence: optional JSONL history on the overlay (default off). */
#define ZAM_DEFAULT_PERSIST		0
#define ZAM_DEFAULT_RETAIN_DAYS		3
#define ZAM_DEFAULT_MAX_MB		16
#define ZAM_RETAIN_DAYS_MIN		1
#define ZAM_RETAIN_DAYS_MAX		30
#define ZAM_MAX_MB_MIN			4
#define ZAM_MAX_MB_MAX			128
/* Internal engine value used for records whose SNI was recovered from a QUIC
 * Initial sample (P2-c).  The ABI v3 uapi adds a matching enum; keeping the
 * value here lets the ring/JSON/pool code be tested before the kernel patch
 * lands (report 13 recommends 5, quic_meta stays 4). */
#define ZAM_ENGINE_QUIC		5

#define ZAM_SAMPLE_LEN_MIN	64
#define ZAM_SAMPLE_LEN_MAX	1472
#define ZAM_POLL_MS_MIN		100
#define ZAM_POLL_MS_MAX		60000
#define ZAM_DNS_DEDUPE_SEC_MAX	86400

/* ------------------------------------------------------------------ config */

struct zam_cfg {
	int enabled;
	int sample_len;
	int poll_ms;
	int ring_size;
	int mask_mac;
	int mask_ip;
	int dns_dedupe_sec;
	int http;
	int tls;
	int dns;
	int quic_meta;
	int quic;		/* P2-c: QUIC Initial SNI decryption (experimental) */
	int persist;		/* P2: append audit history JSONL to disk */
	int retain_days;	/* history retention (1..30 days) */
	int max_mb;		/* history capacity cap (4..128 MiB) */
};

struct zam_alias {
	uint8_t mac[6];
	char name[ZAM_NAME_MAX];
};

struct zam_alias_table {
	struct zam_alias items[ZAM_MAX_ALIASES];
	uint32_t count;
};

void zam_cfg_defaults(struct zam_cfg *cfg);
void zam_cfg_sanitize(struct zam_cfg *cfg);
uint32_t zam_cfg_engine_mask(const struct zam_cfg *cfg);

/*
 * Parse the UCI file /etc/config/zte-audit.  Missing file is not an error
 * (defaults are kept).  "config device_alias" sections are appended to
 * aliases (may be NULL).  Returns 0 on success, -1 on hard I/O errors.
 */
int zam_cfg_load(struct zam_cfg *cfg, struct zam_alias_table *aliases,
		 const char *path);

/* -------------------------------------------------------- enriched records */

struct zam_rec {
	uint64_t seq;			/* kernel seq */
	uint64_t mono_ns;		/* kernel monotonic timestamp */
	uint64_t wall_ns;		/* mono_ns + wall/mono offset (0 = unknown) */
	uint8_t saddr[16];		/* uapi v2 address, family selects 4/6 */
	uint8_t daddr[16];		/* remote address (network order) */
	uint16_t sport;
	uint16_t dport;
	uint16_t domain_len;
	uint16_t app_id;
	uint16_t group_id;
	uint16_t vlan;
	uint8_t mac[6];
	uint8_t proto;
	uint8_t family;
	uint8_t flags;
	uint8_t engine;
	uint8_t action;
	uint8_t truncated;		/* domain was cut to fit the internal buffer */
	uint8_t bytes_src;		/* 0=none, 1=SQM connections, 2=ABI v4 UPDATE */
	uint64_t bytes;			/* per-flow bytes joined from SQM connections */
	uint64_t pkts;			/* per-flow packets joined from SQM */
	char domain[ZAM_DOMAIN_MAX];
};

/*
 * Convert one kernel uapi record into the enriched in-memory form.
 * wall_offset_ns is CLOCK_REALTIME - CLOCK_MONOTONIC in nanoseconds (the
 * kernel timestamps are monotonic, the UI wants wall clock).  Returns 0 on
 * success, -1 if the record is unusable.
 */
int zam_rec_from_uapi(struct zam_rec *out, const struct zte_sqm_audit_rec *in,
		      uint64_t wall_offset_ns);

void zam_format_time(uint64_t wall_ns, char *buf, size_t len);
/* CLOCK_REALTIME in ns (used by rank "generated_ns"). */
uint64_t zam_real_ns_now(void);
void zam_format_mac(const uint8_t mac[6], char *buf, size_t len);
void zam_format_mac_masked(const uint8_t mac[6], int mask, char *buf, size_t len);
void zam_format_ipv4(uint32_t addr_be, char *buf, size_t len);
/* Format a raw uapi v2 address (family 4 or 6).  IPv4 honours mask_ip
 * (1..4 bytes); IPv6 is printed verbatim (mask_ip is IPv4-only). */
void zam_format_addr(const uint8_t addr[16], uint8_t family, int mask,
		     char *buf, size_t len);
void zam_format_ipv4_masked(uint32_t addr_be, int mask, char *buf, size_t len);
/* Parse a MAC or MAC prefix ("02:00:00", "000729...", "00-07-29-55-35-57").
 * Returns 0 on success and stores the number of parsed octets in *count. */
int zam_parse_mac_prefix(const char *str, uint8_t mac[6], size_t *count);
/* Parse a complete 6-octet MAC address. */
int zam_parse_mac(const char *str, uint8_t mac[6]);
const char *zam_engine_name(uint8_t engine);
const char *zam_engine_filter_name(uint8_t engine);
int zam_engine_parse(const char *name);
const char *zam_proto_name(uint8_t proto);
const char *zam_action_name(uint8_t action);
const char *zam_cat_name(uint32_t cat_id);
const char *zam_family_name(uint8_t family);

/* ------------------------------------------------------------ enrich tables */

struct zam_app {
	uint16_t app_id;
	uint16_t cat_id;
	char name[ZAM_NAME_MAX];
};

struct zam_lease {
	uint8_t mac[6];
	uint32_t ip_be;
	char hostname[ZAM_HOST_MAX];
};

struct zam_enrich {
	struct zam_app apps[ZAM_MAX_APPS];
	uint32_t n_apps;
	struct zam_lease leases[ZAM_MAX_LEASES];
	uint32_t n_leases;
	struct zam_alias_table aliases;
};

void zam_enrich_init(struct zam_enrich *e);
/* Reload helpers used by the poll thread; each returns the number of parsed
 * entries (>= 0) or -1 when the file cannot be opened.  Existing entries of
 * that kind are replaced atomically from the caller's point of view. */
int zam_enrich_load_apps(struct zam_enrich *e, const char *path);
int zam_enrich_load_leases(struct zam_enrich *e, const char *path);
const char *zam_enrich_app_name(const struct zam_enrich *e, uint32_t app_id);
uint32_t zam_enrich_app_cat(const struct zam_enrich *e, uint32_t app_id);
const char *zam_enrich_alias(const struct zam_enrich *e, const uint8_t mac[6]);
/* alias first, DHCP lease second, NULL when the terminal is unknown */
const char *zam_enrich_hostname(const struct zam_enrich *e, const uint8_t mac[6]);
int zam_enrich_set_alias(struct zam_enrich *e, const uint8_t mac[6],
			 const char *name);

/* ------------------------------------------------- persistence helpers */

/*
 * Copy src into dst (NUL terminated) without splitting a UTF-8 sequence:
 * only complete code points are kept, invalid bytes stop the copy.  Returns
 * the number of bytes copied (excluding the terminating NUL).  Used for the
 * rename alias so a Chinese name is never cut in the middle of a character.
 */
size_t zam_utf8_truncate(char *dst, size_t dstlen, const char *src);

/*
 * Format a single uci set argument "<key>=<value>" (the CLI accepts exactly
 * one argument in that form).  Returns 0 on success, -1 when it does not fit
 * or an argument is NULL.
 */
int zam_uci_set_arg(char *buf, size_t len, const char *key, const char *value);

/* Device alias persistence file ("/etc/zte-audit.aliases", one "mac name"
 * line per alias).  rename writes it atomically (tmp + rename + 0600) and the
 * daemon loads it on startup, so aliases survive a reboot without relying on
 * UCI named sections.  load returns the number of loaded aliases, or -1 on a
 * hard open/read error (a missing file yields 0). */
#define ZAM_ALIAS_FILE_PATH "/etc/zte-audit.aliases"
int zam_alias_table_save(const struct zam_alias_table *a, const char *path);
int zam_alias_table_load(struct zam_alias_table *a, const char *path);

/* ------------------------------------------------------------------- ring */

struct zam_ring {
	pthread_rwlock_t lock;
	struct zam_rec *recs;		/* cap entries, slot = push_index % cap */
	uint64_t *seq_window;		/* cap entries, seq of push_index, push_index % cap */
	uint32_t cap;
	uint32_t used;
	uint64_t written;		/* cumulative pushes since init/clear */
	uint64_t head_seq;		/* seq of the newest record (used > 0) */
	uint64_t first_seq;		/* seq of the oldest record (used > 0) */
	uint64_t sampled;		/* cumulative ingested records */
	uint64_t overwritten;		/* records evicted because the ring was full */
	uint64_t hw_seen;		/* records that carried the hw_offload flag */
	uint64_t with_domain;		/* records that ever carried a non-empty domain */
	uint64_t kernel_dropped;	/* last value reported by ZTE_SQM_AUDIT_INFO */
	uint64_t engine_counts[ZAM_ENGINE_BUCKETS];
	uint64_t update_hits;		/* ABI v4 UPDATE records merged into ring */
	uint64_t update_missed;		/* UPDATE ref_seq not in ring (evicted) */
	uint64_t last_update_ns;	/* wall clock of the last ingested record */
};

struct zam_ring_stats {
	uint32_t size;
	uint32_t used;
	uint64_t head_seq;
	uint64_t first_seq;
	uint64_t sampled;
	uint64_t overwritten;
	uint64_t kernel_dropped;
	uint64_t hw_seen;
	uint64_t engine_counts[ZAM_ENGINE_BUCKETS];
	uint64_t update_hits;		/* ABI v4 UPDATE records merged into ring */
	uint64_t update_missed;		/* UPDATE ref_seq not in ring (evicted) */
	uint64_t last_update_ns;
	uint64_t with_domain;		/* records that ever carried a domain */
	uint64_t evicted;		/* normal sliding-window evictions */
	uint64_t missed;		/* records lost because polling fell behind */
	/* Filled by the daemon (not by zam_ring_stats_get): QUIC sampler. */
	uint64_t quic_samples;
	uint64_t quic_decoded;
	uint64_t quic_failed;
};

int zam_ring_init(struct zam_ring *r, uint32_t cap);
void zam_ring_destroy(struct zam_ring *r);
int zam_ring_resize(struct zam_ring *r, uint32_t cap);
/* push one record; requires seq to be strictly larger than the newest one.
 * Returns 0 on success, -1 on invalid arguments, -2 for a stale/duplicate seq,
 * -3 on allocation failure (grow) - the record itself is copied. */
int zam_ring_push(struct zam_ring *r, const struct zam_rec *rec);
int zam_ring_clear(struct zam_ring *r, uint32_t *cleared);
void zam_ring_set_kernel_dropped(struct zam_ring *r, uint64_t dropped);
/*
 * Update the per-flow byte/packet counters of an already queued record (flow
 * stats are joined from "sqm-npu-ctl connections" and may become available a
 * few seconds after the audit record was ingested).  Returns 1 when the seq is
 * still in the ring and was updated, 0 otherwise (already evicted/cleared).
 */
int zam_ring_update_flow(struct zam_ring *r, uint64_t seq, uint64_t bytes,
			 uint64_t pkts);
/* ABI v4 flow-end UPDATE: find the record whose seq == ref_seq and overwrite
 * bytes/pkts with the true flow totals (UPDATE.ts_ns carries total bytes).
 * Connections-join results must never overwrite these values afterwards.
 * Returns 1 on hit, 0 when the original record was already evicted. */
int zam_ring_apply_update(struct zam_ring *r, uint32_t ref_seq, uint64_t bytes,
			  uint64_t pkts);
/* TRUE when the kernel INFO abi_version is the one this daemon implements. */
int zam_audit_abi_compatible(uint32_t abi_version);
/* Rewrite the domain/engine of a queued record after QUIC Initial decryption
 * recovered the SNI (P2-c): lower-cased domain (UTF-8 safe, truncated to the
 * record buffer), engine = ZAM_ENGINE_QUIC.  Returns 1 when the seq is still
 * in the ring, 0 otherwise (evicted/cleared: stale samples are ignored). */
int zam_ring_update_quic(struct zam_ring *r, uint64_t seq, const char *domain);

/* Copy up to "max" records with seq >= since_seq from the ring, oldest first
 * (used by the optional JSONL history writer).  *last_seq receives the last
 * copied seq (or since_seq when nothing matched); *first_seq receives the
 * ring's oldest queued seq (0 when empty).  Returns the copied count. */
uint32_t zam_ring_copy_since(struct zam_ring *r, uint64_t since_seq,
			     struct zam_rec *out, uint32_t max,
			     uint64_t *last_seq, uint64_t *first_seq);

/* Snapshot the ring's oldest/newest seq under its lock (0/0 when empty).
 * The history writer uses the newest seq to distinguish "caught up" (no new
 * records, cursor == head) from a ring reset/clear (cursor > head), instead of
 * replaying the whole window on every idle poll. */
void zam_ring_seq_bounds(struct zam_ring *r, uint64_t *first_seq,
			 uint64_t *head_seq);

/* Format one record as a single JSON object (no trailing newline) using the
 * same field set as list/CSV, for the JSONL history files.  Caller frees. */
char *zam_json_record_line(const struct zam_rec *rec,
			   const struct zam_enrich *e,
			   const struct zam_cfg *cfg);
void zam_ring_stats_get(struct zam_ring *r, struct zam_ring_stats *st);

/* ------------------------------------------------ kernel ring resync policy */

/*
 * The kernel audit ring is lazy allocated/freed by ZTE_SQM_AUDIT_SET: with
 * enable_mask=0 the ring is released and a later re-enable starts a brand new
 * ring whose sequence restarts at 1.  These two helpers implement the daemon
 * side of "enable -> disable -> enable" recovery (V3 F1):
 *
 * - zam_kernel_ring_restarted(): the newest sequence went backwards (new head
 *   < last head, or an empty ring after a non-empty one), i.e. the kernel
 *   ring was recreated.  Uses a signed u32 difference so normal increments and
 *   the u32 wrap-around are not misdetected.
 * - zam_audit_cursor_sync(): reconcile the user space since_seq cursor with a
 *   fresh ZTE_SQM_AUDIT_INFO snapshot.  When *resync is returned as 1 the
 *   caller MUST clear its cached ring before using the returned cursor,
 *   otherwise the stale-seq guard would reject every record of the new
 *   generation (the F1 permanent freeze).  *missed reports records lost
 *   because the cursor fell behind info->min_seq.
 */
int zam_kernel_ring_restarted(uint32_t last_head_seq, uint32_t head_seq);
uint32_t zam_audit_cursor_sync(uint32_t cursor, uint32_t last_kernel_head,
			       const struct zte_sqm_audit_info *info,
			       int *resync, uint32_t *missed);

/* ------------------------------------------------------- filter/selection */

struct zam_query {
	uint64_t since_seq;
	uint32_t offset;
	uint32_t limit;			/* 0 = no limit (export), else <= 200 */
	char q[ZAM_FILTER_MAX];		/* substring, domain */
	char mac[ZAM_FILTER_MAX];	/* MAC or MAC prefix, ':' '-' '.' ignored */
	char ip[ZAM_FILTER_MAX];	/* substring of terminal or remote IP */
	char app[ZAM_FILTER_MAX];	/* app_id digits or app/cat name substring */
	char group[ZAM_FILTER_MAX];	/* group id digits or "G<id>" */
	char engine[ZAM_FILTER_MAX];	/* tls/http/dns/quic/unknown/none or digits */
	uint64_t from_sec;		/* wall clock seconds, 0 = unbounded */
	uint64_t to_sec;
};

struct zam_selection {
	struct zam_rec *recs;		/* malloc'ed copy of the returned slice */
	uint32_t total;			/* total records matching the filter */
	uint32_t returned;		/* records stored in recs (<= limit) */
	uint32_t offset;
	uint64_t next_seq;		/* last matched seq + 1 (or since_seq) */
	int has_more;
};

int zam_query_select(struct zam_ring *r, const struct zam_enrich *e,
		     const struct zam_query *q, struct zam_selection *out);
void zam_selection_free(struct zam_selection *s);

/* --------------------------------------------------------------- CSV export */

#define ZAM_CSV_HEADER \
	"时间,终端IP,MAC,主机名,协议,远端IP:端口,域名,引擎,应用,分组,动作,字节"

/* Write every record matching q (ignores offset/limit) to path as UTF-8 with
 * BOM.  The file is created (or tightened) as 0600 as required by
 * CONTRACT-P1.  Text cells starting with "= + - @ TAB CR" are prefixed with a
 * single quote so Excel/WPS cannot execute them as formulas (CSV injection
 * hardening); the BOM, header and column layout are unchanged.
 * Returns 0 on success, -1 on argument/IO error. */
int zam_csv_export(struct zam_ring *r, const struct zam_enrich *e,
		   const struct zam_cfg *cfg, const struct zam_query *q,
		   const char *path, uint32_t *rows);

/*
 * Export file naming / retention.
 *
 * Every export gets a unique file so two concurrent ubus export requests can
 * never overwrite each other's download:
 *   <dir>/zte-audit-export-<pid>-<seq>-<unix_ts>.csv
 * The rpcd ACL wildcard "/tmp/zte-audit-export-*.csv" keeps matching.
 */
#define ZAM_EXPORT_PREFIX	"zte-audit-export-"
#define ZAM_EXPORT_SUFFIX	".csv"
#define ZAM_EXPORT_PATH_MAX	128
#define ZAM_EXPORT_KEEP_DEFAULT	8

/* Build one unique export path.  Returns 0 on success, -1 on bad args/too
 * long.  realtime_ns is CLOCK_REALTIME (the file name uses its seconds). */
int zam_export_path(char *buf, size_t len, const char *dir, unsigned int pid,
		    uint32_t seq, uint64_t realtime_ns);

/* Remove all but the newest `keep` zte-audit-export-*.csv files from dir.
 * Returns the number of removed files (>= 0) or -1 when dir is unreadable. */
int zam_export_cleanup(const char *dir, unsigned int keep);

/* ------------------------------------------------------------ JSON replies */

/* All functions return a malloc'ed NUL terminated JSON object string; the
 * caller frees it.  NULL means out of memory. */
/* Snapshot of the optional history writer for status/metrics. */
struct zam_persist_status {
	int enabled;
	uint32_t retain_days;
	uint32_t max_mb;
	uint64_t records;	/* records appended since start */
	uint64_t files;		/* history files currently kept */
	uint64_t bytes;		/* total bytes of kept files */
	uint64_t dropped;	/* records discarded (capacity/gap/IO) */
	uint64_t errors;	/* failed write attempts */
	uint64_t last_write_ns;	/* wall clock of last successful append */
	char last_error[128];	/* last error message ("" = none) */
	char dir[128];		/* history directory in use */
};

char *zam_json_status(const struct zam_ring_stats *st, const struct zam_cfg *cfg,
		      int available, const struct zam_persist_status *persist);
char *zam_json_list(const struct zam_selection *sel, const struct zam_enrich *e,
		    const struct zam_cfg *cfg);
/* Plain audit-ring device view (legacy): no SQM hardware counters. */
char *zam_json_devices(struct zam_ring *r, const struct zam_enrich *e,
		       const struct zam_cfg *cfg);
/*
 * Device view merged with the read-only SQM statistics (audit_sqm.h).
 * sqm may be NULL or invalid: then this degrades to the audit-only view
 * (rx_bytes/tx_bytes/rx_pkts/tx_pkts = 0, apps without hits/bytes/queue).
 */
struct zam_sqm_snapshot;
char *zam_json_devices_sqm(struct zam_ring *r, const struct zam_enrich *e,
			   const struct zam_cfg *cfg,
			   const struct zam_sqm_snapshot *sqm);
/* Cross-device Top applications (by SQM bytes) + per-queue aggregation
 * ("POL2 hardware ranking").  from/to are optional "YYYY-MM-DD" bounds (NULL or
 * empty = today's snapshot); they are echoed in the response together with
 * window:"today"/"range", generated_ns and updated_ns.
 * NULL/empty snapshot yields empty arrays (degraded, never NULL unless OOM). */
char *zam_json_rank(const struct zam_sqm_snapshot *sqm, uint32_t limit,
		    const char *from, const char *to);

/* Strict "YYYY-MM-DD" calendar date validation (1970-01-01..2100-12-31). */
int zam_date_valid(const char *ymd);
char *zam_json_config(const struct zam_cfg *cfg);
char *zam_json_export(const char *path, uint32_t rows);
char *zam_json_clear_result(uint32_t cleared);
char *zam_json_rename_result(const char *mac, const char *name);
char *zam_json_ok(void);
char *zam_json_err(const char *msg);

#endif /* ZTE_AUDIT_CORE_H */
