/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_persist.h - optional JSONL audit history on persistent storage (P2)
 *
 * Disabled by default.  When enabled the daemon's persist thread wakes once per
 * second, copies the records that were pushed to the in-memory ring since the
 * last write and appends them to <dir>/audit-YYYYMMDD.jsonl (one JSON object per
 * line, same field set as list/CSV).  Files are created 0600 inside a 0700
 * directory; old files are removed by retain_days and the directory is capped
 * at max_mb.  Writes are batched to keep NAND writes at <= 1 Hz and every batch
 * is fdatasync'ed; failures are reported to the caller (rate limited by the
 * daemon) and the audit ring keeps working from memory.
 */
#ifndef ZTE_AUDIT_PERSIST_H
#define ZTE_AUDIT_PERSIST_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "audit_core.h"

#define ZAM_PERSIST_DIR_DEFAULT	"/etc/zte-audit/history"
#define ZAM_PERSIST_BATCH	256
#define ZAM_PERSIST_INTERVAL_NS	(1ULL * 1000000000ULL)

struct zam_persist {
	pthread_mutex_t lock;
	int enabled;
	char dir[128];
	uint32_t retain_days;
	uint32_t max_mb;
	uint64_t cursor;	/* next ring seq to persist */
	int have_cursor;
	uint64_t run_id;	/* unique per daemon/ring generation: history lines */
	uint64_t records;	/* records appended successfully */
	uint64_t files;		/* files currently kept (after cleanup) */
	uint64_t bytes;		/* bytes of kept files */
	uint64_t dropped;	/* records not persisted (gap/capacity/IO) */
	uint64_t errors;	/* failed write attempts */
	uint64_t last_write_ns;
	uint64_t last_cleanup_ns;
	uint64_t last_cleanup_mono_ns;
	uint64_t last_sync_ns;
	char last_error[128];
};

/* Initialise with a directory (defaults to ZAM_PERSIST_DIR_DEFAULT when NULL)
 * and disabled state; safe to call on a zeroed struct. */
void zam_persist_init(struct zam_persist *p, const char *dir);
void zam_persist_destroy(struct zam_persist *p);

/* Update the runtime policy (values are clamped by the core cfg sanitizer; the
 * module clamps defensively too).  Disabling stops writes but keeps the cursor
 * so a later enable does not duplicate history. */
int zam_persist_configure(struct zam_persist *p, int enabled, int retain_days,
			  int max_mb);

/* Persist one batch (records are expected oldest-first).  `e`/`cfg` provide the
 * enrichment/masking used for the JSON line.  Returns the number of records
 * appended, 0 when disabled/empty, -1 on IO error (last_error is set). */
int zam_persist_write(struct zam_persist *p, const struct zam_rec *recs,
		      uint32_t n, const struct zam_enrich *e,
		      const struct zam_cfg *cfg, uint64_t now_wall_ns);

/* One ABI v4 flow-end UPDATE correction: the record with `seq` was already
 * written to history before the kernel reported its true totals, so append a
 * merging line {"seq":..,"bytes":..,"pkts":..,"action":"update",...}. */
struct zam_persist_update {
	uint32_t seq;
	uint64_t bytes;
	uint64_t pkts;
};
int zam_persist_write_updates(struct zam_persist *p,
			      const struct zam_persist_update *ups, uint32_t n,
			      uint64_t now_wall_ns);

/* Enforce retain_days and max_mb; figures are refreshed in the status. */
int zam_persist_cleanup(struct zam_persist *p, uint64_t now_wall_ns);

/* Snapshot for status (locks internally). */
void zam_persist_status(struct zam_persist *p, struct zam_persist_status *out);

/* Fixed UTC+8 "YYYYMMDD" tag used by file names (product timezone, no DST);
 * exposed for tests/cleanup. */
void zam_persist_date_tag(uint64_t wall_ns, char *buf, size_t len);

#endif /* ZTE_AUDIT_PERSIST_H */
