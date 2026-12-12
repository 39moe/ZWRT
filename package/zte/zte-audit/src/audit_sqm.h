/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_sqm.h - read-only adapter for the SQM (sqm-npu-ctl) statistics
 *
 * The audit UI needs device profile / hardware ranking data even when SQM is
 * switched off.  Instead of duplicating SQM accounting in the audit daemon
 * (task-26 decision: do not re-implement), the daemon periodically runs
 *
 *     sqm-npu-ctl mac-snap      (clients + apps + bytes, still updated with
 *                                SQM config.enabled=0)
 *     sqm-npu-ctl status        (config.enabled / experimental_sqm, slow path)
 *
 * and only reads/aggregates the JSON.  Nothing is written to SQM.
 *
 * This file is libubox/libubus free (only json-c), so the parser can be unit
 * tested on a build host with mocked JSON files (ZTE_AUDIT_SQM_MAC_SNAP_JSON /
 * ZTE_AUDIT_SQM_STATUS_JSON).
 */
#ifndef ZTE_AUDIT_SQM_H
#define ZTE_AUDIT_SQM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ZAM_SQM_MAX_CLIENTS	128
#define ZAM_SQM_APPS_PER_CLIENT	24
#define ZAM_SQM_MAX_APP_NAMES	256
#define ZAM_SQM_NAME_MAX	48
#define ZAM_SQM_IP_MAX		48
#define ZAM_SQM_JSON_MAX	(512U * 1024U)

#define ZAM_SQM_CTL_DEFAULT	"/usr/sbin/sqm-npu-ctl"

struct zam_sqm_app {
	uint16_t app_id;
	uint16_t cat_id;
	uint8_t queue;
	uint8_t reserved;
	uint32_t hits;
	uint32_t active_sec;
	uint64_t bytes;
};

struct zam_sqm_client {
	uint8_t mac[6];
	uint8_t n_apps;
	char ip[ZAM_SQM_IP_MAX];
	char hostname[ZAM_SQM_NAME_MAX];
	uint64_t rx_bytes;
	uint64_t tx_bytes;
	uint64_t rx_pkts;
	uint64_t tx_pkts;
	uint32_t idle_sec;
	struct zam_sqm_app apps[ZAM_SQM_APPS_PER_CLIENT];
};

struct zam_sqm_app_name {
	uint16_t app_id;
	uint16_t cat_id;
	char name[ZAM_SQM_NAME_MAX];
	char cat[ZAM_SQM_NAME_MAX];
};

struct zam_sqm_snapshot {
	int valid;		/* mac-snap parsed successfully at least once */
	int available;		/* mac-snap "available" */
	int sqm_enabled;	/* status: config.enabled / experimental_sqm */
	int sqm_enabled_known;
	uint32_t n_clients;
	uint32_t n_names;
	uint64_t updated_ns;	/* wall clock of the last successful mac-snap */
	struct zam_sqm_client clients[ZAM_SQM_MAX_CLIENTS];
	struct zam_sqm_app_name names[ZAM_SQM_MAX_APP_NAMES];
};

void zam_sqm_snapshot_init(struct zam_sqm_snapshot *s);

/* Parse "sqm-npu-ctl mac-snap" output.  Returns 0 on success (zeros the
 * snapshot first), -1 for invalid/truncated JSON.  Missing optional fields
 * are tolerated. */
int zam_sqm_parse_macsnap(const char *json, struct zam_sqm_snapshot *s);

/* Parse "sqm-npu-ctl status", only updates the enabled/known flags.
 * Returns 0 on success, -1 on invalid JSON. */
int zam_sqm_parse_status(const char *json, struct zam_sqm_snapshot *s);

const struct zam_sqm_client *zam_sqm_client_by_mac(
	const struct zam_sqm_snapshot *s, const uint8_t mac[6]);
const struct zam_sqm_app_name *zam_sqm_find_app(
	const struct zam_sqm_snapshot *s, uint16_t app_id, uint16_t cat_id);

/*
 * Read one JSON command result into buf (NUL terminated).
 * - mock_env (e.g. "ZTE_AUDIT_SQM_MAC_SNAP_JSON"): when set and non-empty,
 *   read that file instead of executing anything (unit tests / offline mock).
 * - cmd_env ("ZTE_AUDIT_SQM_CTL"): override the binary path.
 * Returns the number of bytes read (>= 0) or -1 on exec/read/timeout error.
 * Never uses a shell.
 */
int zam_sqm_read_json(const char *mock_env, const char *cmd_env,
		      const char *default_cmd, const char *arg, char *buf,
		      size_t len);
/* Same, but executes "<cmd> <arg1> <arg2>" (nil args are omitted).  Used for
 * "sqm-npu-ctl mac-snap <from> <to>" time-range queries (P2-4). */
int zam_sqm_read_json2(const char *mock_env, const char *cmd_env,
		       const char *default_cmd, const char *arg1,
		       const char *arg2, char *buf, size_t len);
/* Execute "<cmd> <args[0]> <args[1]> ..." read-only and capture stdout.
 * args is NULL-terminated (at most 8 entries).  Used for
 * "sqm-npu-ctl mac-snap <from> <to>" so the subcommand cannot be dropped. */
int zam_sqm_read_json_args(const char *mock_env, const char *cmd_env,
			   const char *default_cmd, const char *const *args,
			   char *buf, size_t len);
/* Format the argv tail as a single space separated string (test/logging aid).
 * Returns 0 on success, -1 when it does not fit. */
int zam_sqm_format_cmd(char *buf, size_t len, const char *const *args);
/* Same as zam_sqm_read_json_args() plus a diagnostic buffer that receives
 * "errno/status/bytes" on failure (used by the daemon's rate-limited log). */
int zam_sqm_read_json_args_ex(const char *mock_env, const char *cmd_env,
			      const char *default_cmd,
			      const char *const *args, char *buf, size_t len,
			      char *errbuf, size_t errlen);

/* ------------------------------------ per-flow bytes/pkts join (P2-2) */

/*
 * Audit records carry the 5-tuple (proto/family/lan ip+port/peer ip+port)
 * but no traffic counters (P1 placeholder 0).  SQM exposes the counters in
 * "sqm-npu-ctl connections"; the daemon only reads them and joins on the
 * tuple.  Both IPv4 and the P2-1 IPv6 v4-mapped ABI are normalised to a
 * canonical 16-byte IPv4-mapped address (::ffff:a.b.c.d) so the join code can
 * stay address-family agnostic.
 */
#define ZAM_FLOW_MAX_CONNS	512
#define ZAM_FLOW_PENDING_MAX	256
#define ZAM_FLOW_PENDING_NS	(5ULL * 1000000000ULL)

struct zam_flow_key {
	uint8_t proto;		/* ZTE_SQM_AUDIT_TCP / ZTE_SQM_AUDIT_UDP */
	uint8_t family;		/* 4 or 6 (audit record family) */
	uint16_t lan_port;
	uint16_t peer_port;
	uint8_t lan_ip[16];	/* canonical IPv4-mapped IPv6 form */
	uint8_t peer_ip[16];
};

struct zam_flow_conn {
	struct zam_flow_key key;
	uint8_t hw;		/* 1=npu, 2=ft, 3=sw, 0=unknown */
	uint8_t queue;
	uint64_t bytes;
	uint64_t pkts;
};

struct zam_flow_table {
	int valid;		/* last parse succeeded */
	int available;		/* connections JSON available flag (if any) */
	uint32_t count;
	uint64_t updated_ns;
	struct zam_flow_conn conns[ZAM_FLOW_MAX_CONNS];
};

void zam_flow_table_init(struct zam_flow_table *t);
/* Parse "sqm-npu-ctl connections" JSON.  Returns 0 on success, -1 on invalid
 * JSON.  Unknown/malformed connection entries are skipped; duplicate tuples
 * keep the larger byte counter. */
int zam_flow_parse_connections(const char *json, struct zam_flow_table *t);
void zam_flow_key_from_rec(const struct zam_rec *rec, struct zam_flow_key *key);
const struct zam_flow_conn *zam_flow_lookup(const struct zam_flow_table *t,
					    const struct zam_flow_key *key);
/* Fill rec->bytes/pkts when the tuple matches.  Returns 1 hit, 0 miss. */
int zam_flow_apply(const struct zam_flow_table *t, struct zam_rec *rec);

/*
 * Short flows are often not visible in the connections snapshot yet when the
 * 1 Hz audit poll ingests them, so misses are kept for at most 5 s and retried
 * against every new snapshot; a later hit rewrites the queued record's
 * bytes/pkts (list/CSV then show the final value).
 */
struct zam_flow_pending_entry {
	uint64_t seq;
	uint64_t expire_ns;
	struct zam_flow_key key;
};

struct zam_flow_pending {
	uint32_t count;
	struct zam_flow_pending_entry items[ZAM_FLOW_PENDING_MAX];
};

void zam_flow_pending_init(struct zam_flow_pending *p);
/* Queue a missed record for retry (deduplicated by seq).  Only records with
 * bytes == 0 are queued.  Returns 1 when queued, 0 otherwise. */
int zam_flow_pending_add(struct zam_flow_pending *p, const struct zam_rec *rec,
			 uint64_t now_ns);
/* Retry all pending tuples against the new snapshot and update the queued ring
 * records in place.  Returns the number of records whose bytes/pkts were
 * filled; *expired receives the number of TTL-expired entries dropped. */
uint32_t zam_flow_pending_retry(struct zam_flow_pending *p,
				const struct zam_flow_table *t,
				struct zam_ring *ring, uint64_t now_ns,
				uint32_t *expired);

#endif /* ZTE_AUDIT_SQM_H */
