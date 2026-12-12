/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zte_auditd.c - ZWRT network behaviour audit daemon (P1)
 *
 * Consumes the kernel audit snapshot ring through
 * /dev/zx279133-ctl (ZTE_SQM_AUDIT_INFO / _GET / _SET), keeps a 4096 entry
 * enriched in-memory ring and exposes the ubus object "zte.audit" (plus the
 * "luci.zte-audit" compatibility alias) used by luci-app-zte-audit.
 *
 * Contract: _review/audit/CONTRACT-P1.md sections 1, 3 and 5.
 *
 * Threading:
 *   - main thread: uloop + ubus method handlers.
 *   - poll thread: the only writer of the ring and the only user of the
 *     /dev/zx279133-ctl file descriptor; it also reloads /tmp/dhcp.leases and
 *     /tmp/run/sqm-npu-apps.map every 30 s.
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/blobmsg_json.h>
#include <libubox/uloop.h>
#include <libubox/ulog.h>
#include <libubus.h>

#include "audit_core.h"
#include "audit_rpc.h"
#include "audit_selftest.h"
#include "audit_persist.h"
#include "audit_sqm.h"
#include "quic_assoc.h"
#include "zte_audit_uapi.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#define ZAM_CTL_DEV_DEFAULT	"/dev/zx279133-ctl"
#define ZAM_CONFIG_DEFAULT	"/etc/config/zte-audit"
#define ZAM_APPS_MAP_PATH	"/tmp/run/sqm-npu-apps.map"
#define ZAM_LEASES_PATH		"/tmp/dhcp.leases"
/* Unique per export: /tmp/zte-audit-export-<pid>-<seq>-<unix_ts>.csv */
#define ZAM_EXPORT_DIR		"/tmp"
#define ZAM_ENRICH_RELOAD_NS	(30ULL * 1000000000ULL)
#define ZAM_LOG_ERR_INTERVAL_NS	(30ULL * 1000000000ULL)
#define ZAM_QUIC_PKTS_DEFAULT	2
#define ZAM_QUIC_POLL_MS	200   /* QUIC sampler drain interval */
#define ZAM_MAX_SAMPLE_BATCHES_PER_POLL 4
#define ZAM_MAX_BATCHES_PER_POLL 8
/* Read-only SQM statistics adapter (audit_sqm.h): refresh the mac-snap cache
 * at most every 5 s; after a failure retry every 30 s; the (slower) status
 * call that yields "sqm_enabled" is refreshed every 5 s so the UI badge
 * follows an SQM start/stop within one refresh interval. */
#define ZAM_SQM_REFRESH_NS	(5ULL * 1000000000ULL)
#define ZAM_SQM_RETRY_NS	(30ULL * 1000000000ULL)
#define ZAM_SQM_STATUS_NS	(5ULL * 1000000000ULL)
/* "sqm-npu-ctl connections" snapshot used to join per-flow bytes/pkts */
#define ZAM_FLOW_REFRESH_NS	(5ULL * 1000000000ULL)
/* rank from/to range snapshots are cached per (from,to) key for 5 s */
#define ZAM_SQM_RANGE_RETRY_NS	(30ULL * 1000000000ULL)

struct zam_daemon {
	struct zam_ring ring;
	struct zam_enrich enrich;
	pthread_rwlock_t enrich_lock;
	struct zam_cfg cfg;
	pthread_mutex_t cfg_lock;
	uint64_t cfg_gen;

	pthread_mutex_t cond_lock;
	pthread_cond_t cond;
	int stop;
	_Atomic int reload_requested;

	/* poll thread private state */
	int fd;
	uint32_t cursor;
	uint32_t applied_mask;
	int have_mask;
	int engine_active;	/* kernel audit ring currently allocated */
	uint32_t last_kernel_head;	/* previous INFO.head_seq (generation id) */
	struct zte_sqm_audit_get *getbuf;
	uint64_t not_sampled;
	uint64_t anomalies;
	uint64_t last_error_log_ns;

	/* P2-c QUIC Initial SNI sampler (poll thread only, lazy allocation:
	 * only when cfg.quic && the kernel reports ABI v3 sampler support) */
	struct qa_pool *qpool;
	struct zte_sqm_audit_sample_get *sampbuf;
	uint32_t sample_cursor;
	uint32_t sample_dropped;
	uint32_t sample_slots;
	int sample_supported;
	_Atomic uint64_t quic_samples;
	_Atomic uint64_t quic_decoded;
	_Atomic uint64_t quic_failed;
	uint64_t quic_log_ns;

	/* shared health snapshot */
	pthread_mutex_t status_lock;
	int available;
	char last_error[128];
	uint64_t last_success_ns;

	struct ubus_context *ubus;
	struct ubus_object obj;
	struct ubus_object obj_alias;

	char ctl_path[64];
	char cfg_path[96];
	_Atomic uint32_t export_seq;	/* unique suffix for export file names */

	/* read-only SQM statistics adapter (main / ubus thread only) */
	struct zam_sqm_snapshot *sqm;
	struct zam_sqm_snapshot *sqm_next;
	char *sqm_json;
	uint64_t sqm_attempt_ns;
	uint64_t sqm_ok_ns;
	uint64_t sqm_status_ns;
	uint64_t sqm_fail_log_ns;
	int sqm_ever_ok;

	/* per-flow bytes/pkts join state (poll thread only) */
	struct zam_flow_table flows;
	struct zam_flow_pending pending;
	char *flows_json;
	uint64_t flows_next_ns;
	uint64_t flows_fail_log_ns;

	/* rank(from,to) time-range snapshot cache (main thread only) */
	struct zam_sqm_snapshot *sqm_range;
	struct zam_sqm_snapshot *sqm_range_next;
	char *sqm_range_json;
	char sqm_range_from[16];
	char sqm_range_to[16];
	uint64_t sqm_range_attempt_ns;
	uint64_t sqm_range_status_ns;
	uint64_t sqm_range_fail_log_ns;
	int sqm_range_ever_ok;

	/* optional JSONL history writer (dedicated thread, <=1 Hz batches) */
	struct zam_persist persist;
	struct zam_rec *persist_batch;
	pthread_t persist_tid;
	int persist_started;
	uint64_t persist_cursor;
	int persist_have_cursor;
	uint64_t persist_fail_log_ns;

	/* ABI v4 UPDATE corrections for records already written to history
	 * (poll thread produces, persist thread consumes) */
	pthread_mutex_t upd_lock;
	struct zam_persist_update upd_q[256];
	uint32_t upd_count;
	uint64_t upd_dropped;
};

static struct zam_daemon *g_daemon;

/* ---------------------------------------------------------------- helpers */

static uint64_t mono_ns_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t real_ns_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static uint64_t wall_offset_ns(void)
{
	uint64_t real = real_ns_now();
	uint64_t mono = mono_ns_now();

	if (real <= mono)
		return 0;
	return real - mono;
}

static void cfg_snapshot(struct zam_daemon *d, struct zam_cfg *cfg)
{
	pthread_mutex_lock(&d->cfg_lock);
	*cfg = d->cfg;
	pthread_mutex_unlock(&d->cfg_lock);
}

static void cfg_snapshot_gen(struct zam_daemon *d, struct zam_cfg *cfg,
			     uint64_t *gen)
{
	pthread_mutex_lock(&d->cfg_lock);
	*cfg = d->cfg;
	*gen = d->cfg_gen;
	pthread_mutex_unlock(&d->cfg_lock);
}

static void status_update(struct zam_daemon *d, int available,
			  const char *error)
{
	pthread_mutex_lock(&d->status_lock);
	d->available = available;
	if (available) {
		d->last_success_ns = real_ns_now();
		d->last_error[0] = '\0';
	} else if (error) {
		snprintf(d->last_error, sizeof(d->last_error), "%s", error);
	}
	pthread_mutex_unlock(&d->status_lock);
}

static void wake_poll(struct zam_daemon *d)
{
	pthread_mutex_lock(&d->cond_lock);
	/* both the poll thread and the history writer wait on this cond */
	pthread_cond_broadcast(&d->cond);
	pthread_mutex_unlock(&d->cond_lock);
}

/* ------------------------------------------------------------ uci persist */

static int uci_exec(char *const argv[])
{
	pid_t pid;
	int status = 0;
	int devnull;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			(void)dup2(devnull, STDOUT_FILENO);
			(void)dup2(devnull, STDERR_FILENO);
			if (devnull > STDERR_FILENO)
				close(devnull);
		}
		execvp("uci", argv);
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		return -1;
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
		return -1;
	return 0;
}

static int uci_set_value(const char *section, const char *option,
			 const char *value)
{
	char key[160];
	char kv[320];
	char *argv[6];

	snprintf(key, sizeof(key), "zte-audit.%s.%s", section, option);
	/* "uci set" takes exactly ONE argument of the form <key>=<value>.
	 * The previous form (key value as two argv entries) is rejected by the
	 * uci CLI on the device, which made every config_set non-persistent
	 * (V1 F2, task-34/W17). */
	if (zam_uci_set_arg(kv, sizeof(kv), key, value) != 0)
		return -1;
	argv[0] = "uci";
	argv[1] = "-q";
	argv[2] = "set";
	argv[3] = kv;
	argv[4] = NULL;
	return uci_exec(argv);
}

static int uci_commit(void)
{
	char *argv[6];

	argv[0] = "uci";
	argv[1] = "-q";
	argv[2] = "commit";
	argv[3] = "zte-audit";
	argv[4] = NULL;
	return uci_exec(argv);
}

/* Persist one config_set option.  Best effort: the in-memory value already
 * changed, a failure only means it will not survive a reboot. */
static void persist_cfg_option(const char *option, int value)
{
	char val[24];

	snprintf(val, sizeof(val), "%d", value);
	if (uci_set_value("main", option, val) != 0)
		ULOG_WARN("could not persist zte-audit.main.%s\n", option);
}

/*
 * Device aliases are persisted in a dedicated file instead of UCI named
 * sections (the previous "alias_<hex>" section was never created with a type,
 * so uci set failed; V1 F2, task-34/W17).  The file is written atomically
 * (tmp + rename + 0600) and reloaded on startup, so rename survives a daemon
 * or service restart.  "clear" only clears audit records, never this file.
 */
static void persist_aliases(struct zam_daemon *d)
{
	struct zam_alias_table copy;

	pthread_rwlock_rdlock(&d->enrich_lock);
	copy = d->enrich.aliases;
	pthread_rwlock_unlock(&d->enrich_lock);
	if (zam_alias_table_save(&copy, ZAM_ALIAS_FILE_PATH) != 0)
		ULOG_WARN("could not persist device aliases to %s\n",
			  ZAM_ALIAS_FILE_PATH);
}

/* ------------------------------------------------------------- ioctl side */

static void ctl_fail(struct zam_daemon *d, const char *what)
{
	int saved = errno;
	char msg[128];
	uint64_t now = mono_ns_now();

	if (d->fd >= 0) {
		close(d->fd);
		d->fd = -1;
	}
	d->have_mask = 0;
	snprintf(msg, sizeof(msg), "%s: %s", what, strerror(saved));
	status_update(d, 0, msg);
	if (now - d->last_error_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
		ULOG_ERR("%s (%s); will retry\n", msg, d->ctl_path);
		d->last_error_log_ns = now;
	}
}

static int ctl_open(struct zam_daemon *d)
{
	int fd;

	if (d->fd >= 0)
		return 0;
	fd = open(d->ctl_path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		ctl_fail(d, "open");
		return -1;
	}
	d->fd = fd;
	d->have_mask = 0;
	ULOG_INFO("opened %s\n", d->ctl_path);
	return 0;
}

/* P2-c: lazy QUIC sample buffers (关闭时不分配/立即释放). */
static int quic_setup(struct zam_daemon *d)
{
	if (!d->qpool)
		d->qpool = qa_pool_create();
	if (!d->sampbuf)
		d->sampbuf = calloc(1, sizeof(*d->sampbuf));
	if (!d->qpool || !d->sampbuf) {
		free(d->sampbuf);
		d->sampbuf = NULL;
		qa_pool_destroy(d->qpool);
		d->qpool = NULL;
		return -1;
	}
	return 0;
}

static void quic_teardown(struct zam_daemon *d)
{
	struct qa_pool *p = d->qpool;

	free(d->sampbuf);
	d->sampbuf = NULL;
	d->qpool = NULL;
	qa_pool_destroy(p);
	d->sample_cursor = 0;
	d->sample_slots = 0;
	d->sample_supported = 0;
}

/* Reset per-generation sampler state after the kernel ring restarted. */
static void quic_reset(struct zam_daemon *d)
{
	struct qa_pool *p = d->qpool;

	d->sample_cursor = 0;
	d->sample_dropped = 0;
	if (p) {
		d->qpool = NULL;
		qa_pool_destroy(p);
		(void)quic_setup(d);
	}
}

/* Drain GET_SAMPLE batches: feed payloads into the per-flow pool, write the
 * recovered SNI back to the associated audit record (engine=quic).  Called
 * from the poll thread only; ioctl-free processing lives in quic_assoc.c.
 */
static void sample_poll(struct zam_daemon *d, const struct zte_sqm_audit_info *info)
{
	struct zte_sqm_audit_sample_get *sg;
	int batch;

	if (!d->sampbuf || !d->qpool)
		return;
	if (info->sample_slots != ZTE_SQM_AUDIT_SAMPLE_SLOTS ||
	    info->sample_size != sizeof(struct zte_sqm_audit_sample)) {
		d->sample_supported = 0;
		return;
	}
	d->sample_supported = 1;
	sg = d->sampbuf;
	for (batch = 0; batch < ZAM_MAX_SAMPLE_BATCHES_PER_POLL; batch++) {
		struct qa_stats qs;
		uint64_t now = mono_ns_now();
		uint32_t last = 0;
		int have_last = 0;

		memset(sg, 0, sizeof(*sg));
		sg->since_seq = d->sample_cursor;
		sg->max_count = ZTE_SQM_AUDIT_SAMPLE_BATCH;
		if (ioctl(d->fd, ZTE_SQM_AUDIT_GET_SAMPLE, sg) < 0) {
			ctl_fail(d, "ZTE_SQM_AUDIT_GET_SAMPLE");
			d->sample_supported = 0;
			return;
		}
		if (sg->dropped > d->sample_dropped) {
			if (now - d->last_error_log_ns >
			    ZAM_LOG_ERR_INTERVAL_NS) {
				ULOG_WARN("QUIC sample ring dropped %u samples (cumulative)\n",
					  sg->dropped - d->sample_dropped);
				d->last_error_log_ns = now;
			}
			d->sample_dropped = sg->dropped;
		}
		if (!sg->out_count) {
			/* Never stall on an empty batch while head advances. */
			if (sg->head_seq && d->sample_cursor <= sg->head_seq)
				d->sample_cursor = sg->head_seq + 1;
			break;
		}
		(void)qa_process_ring_samples(d->qpool, &d->ring, sg->samples,
					      sg->out_count, now, &qs);
		atomic_fetch_add(&d->quic_samples, qs.samples);
		atomic_fetch_add(&d->quic_decoded, qs.decoded);
		atomic_fetch_add(&d->quic_failed, qs.failed + qs.stale);
		d->anomalies += qs.stale;
		last = sg->samples[sg->out_count - 1].seq;
		have_last = 1;
		if (have_last) {
			d->sample_cursor = last + 1;
			if (!d->sample_cursor)
				d->sample_cursor = last; /* avoid 0 wrap stall */
		}
		if (sg->out_count < sg->max_count)
			break;
	}
	if (d->sample_supported &&
	    mono_ns_now() - d->quic_log_ns > 60ULL * 1000000000ULL) {
		ULOG_INFO("QUIC sampler: samples=%" PRIu64 " decoded=%" PRIu64
			  " failed=%" PRIu64 "\n",
			  (uint64_t)atomic_load(&d->quic_samples),
			  (uint64_t)atomic_load(&d->quic_decoded),
			  (uint64_t)atomic_load(&d->quic_failed));
		d->quic_log_ns = mono_ns_now();
	}
}

static int ctl_apply(struct zam_daemon *d, const struct zam_cfg *cfg)
{
	struct zte_sqm_audit_cfg sc;
	struct zte_sqm_audit_info abi;

	if (d->fd < 0)
		return -1;
	/* P2-1 ABI v2: INFO first, require abi_version == 2 before any GET/SET
	 * (a v1 kernel answers -ENOTTY for the new info/get sizes; never issue
	 * SET against an unknown layout). */
	if (ioctl(d->fd, ZTE_SQM_AUDIT_INFO, &abi) < 0) {
		ctl_fail(d, "ZTE_SQM_AUDIT_INFO(abi)");
		return -1;
	}
	if (!zam_audit_abi_compatible(abi.abi_version)) {
		if (mono_ns_now() - d->last_error_log_ns >
		    ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_ERR("audit uapi ABI mismatch (kernel %u, daemon %u), refusing SET\n",
				 abi.abi_version,
				 (unsigned)ZTE_SQM_AUDIT_ABI_VERSION);
			d->last_error_log_ns = mono_ns_now();
		}
		status_update(d, 0, "audit uapi ABI mismatch");
		return -1;
	}
	memset(&sc, 0, sizeof(sc));
	sc.enable_mask = zam_cfg_engine_mask(cfg);
	sc.sample_len = (uint32_t)cfg->sample_len;
	/* P2-c: enabling bit5 allocates the 365 KiB sample ring in the kernel;
	 * quic_pkts defaults to 2 (the second Initial carries the rest of a PQ
	 * ClientHello).  When the switch is off bit5 must not be set and the
	 * kernel keeps the sampler unallocated. */
	sc.quic_pkts = cfg->quic ? ZAM_QUIC_PKTS_DEFAULT : 0;
	if (cfg->quic && !(sc.enable_mask & ZTE_SQM_AUDIT_EN_QUIC_SNI))
		sc.enable_mask |= ZTE_SQM_AUDIT_EN_QUIC_META;
	if (ioctl(d->fd, ZTE_SQM_AUDIT_SET, &sc) < 0) {
		ctl_fail(d, "ZTE_SQM_AUDIT_SET");
		return -1;
	}
	d->applied_mask = sc.enable_mask;
	d->have_mask = 1;
	d->engine_active = sc.enable_mask != 0;
	if (!d->engine_active) {
		/* Kernel released the ring; the next enable starts a new
		 * generation (seq restarts at 1).  Keep the cached records
		 * visible while disabled but forget the old cursor. */
		d->cursor = 0;
		d->last_kernel_head = 0;
	}
	status_update(d, 1, NULL);
	ULOG_INFO("audit engine mask=0x%x sample_len=%u quic_pkts=%u quic=%d\n",
		  sc.enable_mask, sc.sample_len, sc.quic_pkts, cfg->quic);
	/* P2-c: verify the sampler ring really exists after the SET (lazy
	 * allocation); mismatch means we degrade to quic_meta records only. */
	if (cfg->quic && cfg->enabled) {
		struct zte_sqm_audit_info sinfo;

		memset(&sinfo, 0, sizeof(sinfo));
		if (ioctl(d->fd, ZTE_SQM_AUDIT_INFO, &sinfo) < 0 ||
		    sinfo.sample_slots != ZTE_SQM_AUDIT_SAMPLE_SLOTS ||
		    sinfo.sample_size != sizeof(struct zte_sqm_audit_sample)) {
			if (mono_ns_now() - d->last_error_log_ns >
			    ZAM_LOG_ERR_INTERVAL_NS) {
				ULOG_WARN("QUIC sampler unavailable (sample_slots=%u size=%u), keeping quic_meta only\n",
					  sinfo.sample_slots, sinfo.sample_size);
				d->last_error_log_ns = mono_ns_now();
			}
			d->sample_supported = 0;
		} else {
			d->sample_supported = 1;
		}
	}
	if (cfg->quic && cfg->enabled) {
		if (quic_setup(d) != 0) {
			ULOG_WARN("QUIC sampler disabled: cannot allocate flow pool\n");
			quic_teardown(d);
		}
	} else {
		quic_teardown(d);
	}
	return 0;
}

/*
 * Drop the cached user space ring and reset the polling cursor because the
 * kernel ring was recreated (disable/enable, module reload, ...).  Without
 * this the stale-seq guard in zam_ring_push() rejects every record of the new
 * generation and sampling freezes until a manual "clear" (V3 F1).
 */
static void engine_resync(struct zam_daemon *d, const char *reason)
{
	uint32_t cleared = 0;

	(void)zam_ring_clear(&d->ring, &cleared);
	zam_flow_pending_init(&d->pending);
	quic_reset(d);
	d->cursor = 0;
	d->last_kernel_head = 0;
	d->engine_active = 0;
	d->anomalies++;
	ULOG_WARN("audit re-sync (%s): dropped %u cached records, cursor=0\n",
		  reason, cleared);
}

/*
 * Refresh the SQM connections snapshot and retry pending (previously
 * unmatched) audit records.  Read-only: never writes to SQM.  Runs in the
 * poll thread every 5 s while the audit engine is enabled; on failure the
 * table is marked invalid so new records simply keep bytes=0.
 */
static void refresh_flows(struct zam_daemon *d)
{
	uint64_t now = mono_ns_now();
	const char *conn_args[2] = { "connections", NULL };
	char err[192];
	int bytes;

	if (!d->flows_json)
		return;
	bytes = zam_sqm_read_json_args_ex("ZTE_AUDIT_SQM_CONNECTIONS_JSON",
					  "ZTE_AUDIT_SQM_CTL",
					  ZAM_SQM_CTL_DEFAULT, conn_args,
					  d->flows_json, ZAM_SQM_JSON_MAX, err,
					  sizeof(err));
	if (bytes <= 0) {
		if (now - d->flows_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM connections unavailable, flow bytes/pkts stay 0 (%s)\n",
				  err);
			d->flows_fail_log_ns = now;
		}
		d->flows.valid = 0;
		d->flows.available = 0;
		(void)zam_flow_pending_retry(&d->pending, NULL, &d->ring, now,
					     NULL);
		return;
	}
	if (zam_flow_parse_connections(d->flows_json, &d->flows) != 0) {
		if (now - d->flows_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM connections JSON invalid, keeping bytes 0\n");
			d->flows_fail_log_ns = now;
		}
		d->flows.valid = 0;
		return;
	}
	d->flows.updated_ns = real_ns_now();
	(void)zam_flow_pending_retry(&d->pending, &d->flows, &d->ring, now,
				     NULL);
}

static void poll_ioctl(struct zam_daemon *d, const struct zam_cfg *cfg)
{
	struct zte_sqm_audit_info info;
	uint32_t cursor;
	uint32_t missed = 0;
	uint64_t wall_off;
	int resync = 0;
	int batch;
	int i;

	if (ioctl(d->fd, ZTE_SQM_AUDIT_INFO, &info) < 0) {
		ctl_fail(d, "ZTE_SQM_AUDIT_INFO");
		return;
	}
	if (!zam_audit_abi_compatible(info.abi_version)) {
		if (mono_ns_now() - d->last_error_log_ns >
		    ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_ERR("audit uapi ABI mismatch (kernel %u, daemon %u), sampling paused\n",
				 info.abi_version,
				 (unsigned)ZTE_SQM_AUDIT_ABI_VERSION);
			d->last_error_log_ns = mono_ns_now();
		}
		d->anomalies++;
		status_update(d, 0, "audit uapi ABI mismatch");
		return;
	}
	d->sample_slots = info.sample_slots;
	zam_ring_set_kernel_dropped(&d->ring, info.dropped);
	cursor = zam_audit_cursor_sync(d->cursor, d->last_kernel_head, &info,
				       &resync, &missed);
	if (resync) {
		/* Kernel ring was recreated (enable after disable, module
		 * reload): its sequence restarts at 1, so the cached ring and
		 * the old cursor are unusable.  Drop both and continue from
		 * the new ring window in this very poll. */
		ULOG_WARN("audit seq reset (cursor=%u head=%u last=%u), resync to %u\n",
			  d->cursor, info.head_seq, d->last_kernel_head, cursor);
		engine_resync(d, "kernel ring restarted");
		cursor = zam_audit_cursor_sync(0, 0, &info, NULL, NULL);
	} else if (missed) {
		d->not_sampled += missed;
	}
	d->last_kernel_head = info.head_seq;

	for (batch = 0; batch < ZAM_MAX_BATCHES_PER_POLL; batch++) {
		struct zte_sqm_audit_get *g = d->getbuf;
		uint64_t last_seq = 0;
		int have_last = 0;

		memset(g, 0, sizeof(*g));
		g->since_seq = cursor;
		g->max_count = ZTE_SQM_AUDIT_BATCH_MAX;
		if (ioctl(d->fd, ZTE_SQM_AUDIT_GET, g) < 0) {
			ctl_fail(d, "ZTE_SQM_AUDIT_GET");
			return;
		}
		if (!g->out_count) {
			if (info.head_seq != 0 &&
			    (uint64_t)cursor <= (uint64_t)info.head_seq) {
				/* Defensive: never stall on an empty batch while
				 * the kernel claims newer records exist. */
				d->anomalies++;
				cursor = info.head_seq + 1;
			}
			break;
		}
		wall_off = wall_offset_ns();
		for (i = 0; i < (int)g->out_count &&
			    i < (int)ZTE_SQM_AUDIT_BATCH_MAX; i++) {
			struct zam_rec rec;

			/* ABI v4 flow-end record: not an event of its own.
			 * ts_ns is reused as the true total bytes and pkts
			 * carries the total packets; merge into the original
			 * ring record (ref_seq).  Missing/evicted originals
			 * are counted (update_missed) and ignored. */
			if (g->recs[i].action ==
			    ZTE_SQM_AUDIT_ACT_UPDATE) {
				uint32_t ref = g->recs[i].ref_seq;
				uint64_t ubytes = g->recs[i].ts_ns;
				uint64_t upkts = g->recs[i].pkts;
				int hit = zam_ring_apply_update(
					&d->ring, ref, ubytes, upkts);

				if (hit && cfg->persist) {
					pthread_mutex_lock(&d->upd_lock);
					if (d->upd_count <
					    sizeof(d->upd_q) /
						    sizeof(d->upd_q[0])) {
						d->upd_q[d->upd_count].seq =
							ref;
						d->upd_q[d->upd_count].bytes =
							ubytes;
						d->upd_q[d->upd_count].pkts =
							upkts;
						d->upd_count++;
					} else {
						d->upd_dropped++;
					}
					pthread_mutex_unlock(&d->upd_lock);
				}
				last_seq = g->recs[i].seq;
				have_last = 1;
				continue;
			}
			if (zam_rec_from_uapi(&rec, &g->recs[i], wall_off) != 0) {
				d->anomalies++;
				continue;
			}
			/* join per-flow bytes/pkts from the SQM connections
			 * snapshot; a miss is queued for a 5 s retry because
			 * short flows may not be visible yet. */
			if (d->flows.valid)
				(void)zam_flow_apply(&d->flows, &rec);
			if (zam_ring_push(&d->ring, &rec) != 0) {
				/* stale/duplicate seq (should not happen with a
				 * correct since_seq cursor) */
				d->anomalies++;
				continue;
			}
			if (!rec.bytes)
				(void)zam_flow_pending_add(&d->pending, &rec,
							   mono_ns_now());
			last_seq = g->recs[i].seq;
			have_last = 1;
		}
		if (have_last) {
			if (last_seq >= 0xffffffffULL) {
				/* CONTRACT-P1 keeps since_seq a u32; a full u32
				 * wrap is out of scope for P1 (documented). */
				ULOG_WARN("audit seq near u32 wrap (%" PRIu64 ")\n",
					  last_seq);
				cursor = (uint32_t)(last_seq + 1);
			} else {
				cursor = (uint32_t)(last_seq + 1);
			}
		}
		if (g->out_count < g->max_count)
			break;
	}
	d->cursor = cursor;
	/* P2-c: drain the QUIC payload sampler in the same 200 ms cycle.  Only
	 * when the switch is on, the engine is running and the kernel reports
	 * a v3 sampler ring (otherwise zero syscalls). */
	if (cfg->quic && d->engine_active &&
	    (d->applied_mask & ZTE_SQM_AUDIT_EN_QUIC_SNI) &&
	    info.sample_slots == ZTE_SQM_AUDIT_SAMPLE_SLOTS)
		sample_poll(d, &info);
	status_update(d, 1, NULL);
}

/* ------------------------------------------------------------ enrichment */

static void reload_enrich(struct zam_daemon *d)
{
	struct zam_enrich *tmp;
	int apps;
	int leases;

	tmp = calloc(1, sizeof(*tmp));
	if (!tmp) {
		ULOG_WARN("out of memory reloading enrichment tables\n");
		return;
	}
	zam_enrich_init(tmp);
	apps = zam_enrich_load_apps(tmp, ZAM_APPS_MAP_PATH);
	leases = zam_enrich_load_leases(tmp, ZAM_LEASES_PATH);
	pthread_rwlock_wrlock(&d->enrich_lock);
	tmp->aliases = d->enrich.aliases;
	d->enrich = *tmp;
	pthread_rwlock_unlock(&d->enrich_lock);
	free(tmp);
	if (apps >= 0 || leases >= 0)
		ulog(LOG_DEBUG, "enrichment reloaded: apps=%d leases=%d\n", apps,
		     leases);
}

/* ------------------------------------------- SQM statistics (read-only) */

/*
 * Read-only SQM statistics adapter.  The audit daemon never re-computes
 * traffic accounting: it runs "sqm-npu-ctl mac-snap" (and, every 30 s,
 * "sqm-npu-ctl status") and merges the result into devices/rank.  This works
 * with SQM config.enabled=0 because the kernel mac accounting keeps running.
 * Everything here runs in the ubus/uloop thread; the poll thread never touches
 * the SQM snapshot.  Failures only degrade the response (no hw fields) and are
 * rate-limited to one log line per 30 s; a failed refresh is retried after
 * 30 s, a successful cache is reused for 5 s.
 */
/* Refresh "sqm-npu-ctl status" (sql_enabled) when its 5 s TTL is stale. */
static void sqm_refresh_status(struct zam_daemon *d,
			       const struct zam_cfg *cfg,
			       struct zam_sqm_snapshot *snap, uint64_t now)
{
	int bytes;

	(void)cfg;
	if (!snap->sqm_enabled_known ||
	    now - d->sqm_status_ns > ZAM_SQM_STATUS_NS) {
		bytes = zam_sqm_read_json_args(
			"ZTE_AUDIT_SQM_STATUS_JSON", "ZTE_AUDIT_SQM_CTL",
			ZAM_SQM_CTL_DEFAULT,
			(const char *[]){ "status", NULL }, d->sqm_json,
			ZAM_SQM_JSON_MAX);
		if (bytes > 0 && zam_sqm_parse_status(d->sqm_json, snap) == 0)
			d->sqm_status_ns = now;
	}
}

static void sqm_refresh(struct zam_daemon *d, const struct zam_cfg *cfg)
{
	uint64_t now = mono_ns_now();
	int bytes;

	if (!cfg->enabled || !d->sqm || !d->sqm_next || !d->sqm_json)
		return;
	if (d->sqm_attempt_ns &&
	    now - d->sqm_attempt_ns < (d->sqm_ever_ok ? ZAM_SQM_REFRESH_NS :
							ZAM_SQM_RETRY_NS))
		return;
	d->sqm_attempt_ns = now;

	bytes = zam_sqm_read_json_args("ZTE_AUDIT_SQM_MAC_SNAP_JSON",
				       "ZTE_AUDIT_SQM_CTL",
				       ZAM_SQM_CTL_DEFAULT,
				       (const char *[]){ "mac-snap", NULL },
				       d->sqm_json, ZAM_SQM_JSON_MAX);
	if (bytes <= 0) {
		if (now - d->sqm_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM stats unavailable (mac-snap failed), device view degrades to audit-only\n");
			d->sqm_fail_log_ns = now;
		}
		return;
	}

	zam_sqm_snapshot_init(d->sqm_next);
	d->sqm_next->sqm_enabled = d->sqm->sqm_enabled;
	d->sqm_next->sqm_enabled_known = d->sqm->sqm_enabled_known;
	if (zam_sqm_parse_macsnap(d->sqm_json, d->sqm_next) != 0) {
		if (now - d->sqm_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM mac-snap JSON invalid, keeping last good snapshot\n");
			d->sqm_fail_log_ns = now;
		}
		return;
	}

	sqm_refresh_status(d, cfg, d->sqm_next, now);
	d->sqm_next->valid = 1;
	d->sqm_next->updated_ns = real_ns_now();
	{
		struct zam_sqm_snapshot *tmp = d->sqm;

		d->sqm = d->sqm_next;
		d->sqm_next = tmp;
	}
	d->sqm_ok_ns = now;
	d->sqm_ever_ok = 1;
}

static const struct zam_sqm_snapshot *sqm_snapshot(struct zam_daemon *d,
						   const struct zam_cfg *cfg)
{
	sqm_refresh(d, cfg);
	return d->sqm;
}

/*
 * rank(from,to): execute "sqm-npu-ctl mac-snap <from> <to>" (read-only, same
 * JSON structure as the today snapshot) and cache it under the (from,to) key
 * for 5 s.  A different key always refreshes immediately; failures are retried
 * after 30 s and degrade to an empty snapshot.
 */
static const struct zam_sqm_snapshot *sqm_range_snapshot(struct zam_daemon *d,
							const struct zam_cfg *cfg,
							const char *from,
							const char *to)
{
	uint64_t now = mono_ns_now();
	char key_from[16] = "";
	char key_to[16] = "";
	int same_key;
	int bytes;

	if (!from || !to || !*from || !*to || !d->sqm_range ||
	    !d->sqm_range_next || !d->sqm_range_json)
		return d->sqm_range;
	snprintf(key_from, sizeof(key_from), "%s", from);
	snprintf(key_to, sizeof(key_to), "%s", to);
	same_key = d->sqm_range_from[0] &&
		   !strcmp(key_from, d->sqm_range_from) &&
		   !strcmp(key_to, d->sqm_range_to);
	if (same_key) {
		uint64_t interval = d->sqm_range_ever_ok ?
					    ZAM_SQM_REFRESH_NS :
					    ZAM_SQM_RANGE_RETRY_NS;

		if (now - d->sqm_range_attempt_ns < interval)
			return d->sqm_range;
	}
	d->sqm_range_attempt_ns = now;
	snprintf(d->sqm_range_from, sizeof(d->sqm_range_from), "%s",
		 key_from);
	snprintf(d->sqm_range_to, sizeof(d->sqm_range_to), "%s", key_to);
	char rerr[192];
	{
		const char *args[4] = { "mac-snap", from, to, NULL };

		bytes = zam_sqm_read_json_args_ex(
			"ZTE_AUDIT_SQM_MAC_SNAP_RANGE_JSON",
			"ZTE_AUDIT_SQM_CTL", ZAM_SQM_CTL_DEFAULT, args,
			d->sqm_range_json, ZAM_SQM_JSON_MAX, rerr,
			sizeof(rerr));
	}
	if (bytes <= 0) {
		if (now - d->sqm_range_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM range stats unavailable (mac-snap %s %s failed: %s)\n",
				  from, to, rerr);
			d->sqm_range_fail_log_ns = now;
		}
		d->sqm_range->valid = 0;
		d->sqm_range->available = 0;
		d->sqm_range->updated_ns = 0;
		return d->sqm_range;
	}
	zam_sqm_snapshot_init(d->sqm_range_next);
	d->sqm_range_next->sqm_enabled = d->sqm->sqm_enabled;
	d->sqm_range_next->sqm_enabled_known = d->sqm->sqm_enabled_known;
	if (zam_sqm_parse_macsnap(d->sqm_range_json, d->sqm_range_next) != 0) {
		if (now - d->sqm_range_fail_log_ns > ZAM_LOG_ERR_INTERVAL_NS) {
			ULOG_WARN("SQM range mac-snap JSON invalid (%s..%s)\n",
				  from, to);
			d->sqm_range_fail_log_ns = now;
		}
		d->sqm_range->valid = 0;
		return d->sqm_range;
	}
	sqm_refresh_status(d, cfg, d->sqm_range_next, now);
	d->sqm_range_status_ns = now;
	d->sqm_range_next->valid = 1;
	d->sqm_range_next->updated_ns = real_ns_now();
	{
		struct zam_sqm_snapshot *tmp = d->sqm_range;

		d->sqm_range = d->sqm_range_next;
		d->sqm_range_next = tmp;
	}
	d->sqm_range_ever_ok = 1;
	return d->sqm_range;
}

/* --------------------------------------------------------- config reload */

static void reload_config(struct zam_daemon *d)
{
	struct zam_cfg cfg;
	struct zam_alias_table aliases;

	memset(&aliases, 0, sizeof(aliases));
	if (zam_cfg_load(&cfg, &aliases, d->cfg_path) != 0) {
		ULOG_WARN("cannot reload %s\n", d->cfg_path);
		return;
	}
	(void)zam_alias_table_load(&aliases, ZAM_ALIAS_FILE_PATH);
	if ((uint32_t)cfg.ring_size != d->ring.cap &&
	    zam_ring_resize(&d->ring, (uint32_t)cfg.ring_size) != 0)
		ULOG_WARN("cannot resize audit ring to %d\n", cfg.ring_size);
	pthread_mutex_lock(&d->cfg_lock);
	d->cfg = cfg;
	d->cfg_gen++;
	pthread_mutex_unlock(&d->cfg_lock);
	pthread_rwlock_wrlock(&d->enrich_lock);
	d->enrich.aliases = aliases;
	pthread_rwlock_unlock(&d->enrich_lock);
	ULOG_INFO("configuration reloaded from %s\n", d->cfg_path);
}

/* ------------------------------------------------------------ poll thread */

static void poll_sleep(struct zam_daemon *d, int poll_ms)
{
	struct timespec ts;

	pthread_mutex_lock(&d->cond_lock);
	if (d->stop) {
		pthread_mutex_unlock(&d->cond_lock);
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += poll_ms / 1000;
	ts.tv_nsec += (long)(poll_ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	(void)pthread_cond_timedwait(&d->cond, &d->cond_lock, &ts);
	pthread_mutex_unlock(&d->cond_lock);
}

static void *poll_thread(void *arg)
{
	struct zam_daemon *d = arg;
	uint64_t seen_gen = 0;
	uint64_t next_enrich = mono_ns_now() + ZAM_ENRICH_RELOAD_NS;
	int need_apply = 1;
	int prev_enabled = -1;

	for (;;) {
		struct zam_cfg cfg;
		uint64_t gen;

		if (d->stop)
			break;
		if (atomic_exchange(&d->reload_requested, 0))
			reload_config(d);

		cfg_snapshot_gen(d, &cfg, &gen);
		if (gen != seen_gen) {
			seen_gen = gen;
			need_apply = 1;
		}

		/* Explicit enable 0->1 (config_set or reload): the disable SET
		 * released the kernel ring, so the next INFO reports a new
		 * generation whose seq restarts at 1.  Drop the cached ring
		 * first and re-apply the engine mask - this is what makes the
		 * re-enable path work without a manual "clear" (V3 F1). */
		if (prev_enabled == 0 && cfg.enabled) {
			engine_resync(d, "engine re-enabled");
			need_apply = 1;
		}
		prev_enabled = cfg.enabled;

		/* With the audit engine disabled there is nothing to push to the
		 * kernel; do not busy-open /dev/zx279133-ctl if it is absent. */
		if (!cfg.enabled && d->fd < 0)
			need_apply = 0;

		if (need_apply && ctl_open(d) == 0) {
			if (ctl_apply(d, &cfg) == 0)
				need_apply = 0;
		}
		if (cfg.enabled && d->flows_json &&
		    mono_ns_now() >= d->flows_next_ns) {
			refresh_flows(d);
			d->flows_next_ns = mono_ns_now() + ZAM_FLOW_REFRESH_NS;
		}
		if (cfg.enabled && d->fd >= 0)
			poll_ioctl(d, &cfg);
		if (!cfg.enabled && d->fd >= 0 && d->have_mask &&
		    d->applied_mask != 0)
			(void)ctl_apply(d, &cfg); /* engine must be off */

		if (mono_ns_now() >= next_enrich) {
			reload_enrich(d);
			next_enrich = mono_ns_now() + ZAM_ENRICH_RELOAD_NS;
		}
		poll_sleep(d, cfg.quic ? ZAM_QUIC_POLL_MS : cfg.poll_ms);
	}
	return NULL;
}

/* ------------------------------------------------------- history writer */

static void persist_sleep(struct zam_daemon *d, uint64_t ns)
{
	struct timespec ts;

	pthread_mutex_lock(&d->cond_lock);
	if (d->stop) {
		pthread_mutex_unlock(&d->cond_lock);
		return;
	}
	clock_gettime(CLOCK_MONOTONIC, &ts);
	ts.tv_sec += (time_t)(ns / 1000000000ULL);
	ts.tv_nsec += (long)(ns % 1000000000ULL);
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec++;
		ts.tv_nsec -= 1000000000L;
	}
	(void)pthread_cond_timedwait(&d->cond, &d->cond_lock, &ts);
	pthread_mutex_unlock(&d->cond_lock);
}

/*
 * Optional history writer (P2 persistence).  Runs at most once per second,
 * copies only the ring records added since the previous write and appends them
 * as JSONL via audit_persist.c.  It never touches the kernel/poll path; a slow
 * or failing filesystem only delays history and is logged with a 60 s limit.
 * The ring can still overwrite records between two batches: the gap is detected
 * via the ring's first_seq and reported as dropped.
 */
static void *persist_thread(void *arg)
{
	struct zam_daemon *d = arg;
	uint64_t seen_gen = ~0ULL;
	int configured = 0;

	for (;;) {
		struct zam_cfg cfg;
		uint64_t gen = 0;

		if (d->stop)
			break;
		cfg_snapshot_gen(d, &cfg, &gen);
		if (!configured || gen != seen_gen) {
			seen_gen = gen;
			configured = 1;
			if (zam_persist_configure(&d->persist, cfg.persist,
						  cfg.retain_days,
						  cfg.max_mb) != 0 &&
			    cfg.persist &&
			    mono_ns_now() - d->persist_fail_log_ns >
				    ZAM_LOG_ERR_INTERVAL_NS) {
				ULOG_WARN("history persistence: cannot create %s (%s)\n",
					  d->persist.dir,
					  d->persist.last_error);
				d->persist_fail_log_ns = mono_ns_now();
			}
			if (cfg.persist)
				ULOG_INFO("history persistence enabled: dir=%s retain_days=%d max_mb=%d\n",
					  d->persist.dir, cfg.retain_days,
					  cfg.max_mb);
		}
		if (!cfg.persist) {
			pthread_mutex_lock(&d->upd_lock);
			d->upd_count = 0;
			pthread_mutex_unlock(&d->upd_lock);
		}
		if (cfg.persist && d->persist_batch) {
			struct zam_rec *batch = d->persist_batch;
			uint64_t first = 0;
			uint64_t last = 0;
			uint64_t since = d->persist_have_cursor ?
						 d->persist_cursor + 1 :
						 0;
			uint32_t n;

			pthread_rwlock_rdlock(&d->enrich_lock);
			n = zam_ring_copy_since(&d->ring, since, batch,
						ZAM_PERSIST_BATCH, &last,
						&first);
			if (n > 0) {
				uint64_t now = real_ns_now();
				int wrote = zam_persist_write(&d->persist, batch,
							      n, &d->enrich,
							      &cfg, now);

				d->persist_cursor = last;
				d->persist_have_cursor = 1;
				if (wrote < 0 &&
				    mono_ns_now() - d->persist_fail_log_ns >
					    ZAM_LOG_ERR_INTERVAL_NS) {
					ULOG_WARN("history persist failed (%s), keeping memory-only records\n",
						  d->persist.last_error);
					d->persist_fail_log_ns = mono_ns_now();
				}
			} else if (d->persist_have_cursor) {
				/* Distinguish "caught up" (cursor == head, no new
				 * records) from a ring clear/recreate (sequence
				 * restarted below our cursor).  The old code treated
				 * every idle poll as a reset and replayed the whole
				 * window forever, duplicating history records. */
				uint64_t b_first = 0, b_head = 0;

				zam_ring_seq_bounds(&d->ring, &b_first, &b_head);
				if (b_head && d->persist_cursor > b_head) {
					/* ring recreated/cleared: restart from the
					 * oldest record of the new generation */
					d->persist_cursor = b_first ? b_first - 1 : 0;
					d->persist_have_cursor = b_first ? 1 : 0;
				} else if (b_first &&
					   d->persist_cursor + 1 < b_first) {
					/* ring overwrote records before we could
					 * write them: account the loss and resume at
					 * the new oldest record. */
					uint64_t missed = b_first -
						(d->persist_cursor + 1);

					pthread_mutex_lock(&d->persist.lock);
					d->persist.dropped += missed;
					snprintf(d->persist.last_error,
						 sizeof(d->persist.last_error),
						 "ring gap: %llu records overwritten",
						 (unsigned long long)missed);
					pthread_mutex_unlock(&d->persist.lock);
					d->persist_cursor = b_first - 1;
				}
			}
			pthread_rwlock_unlock(&d->enrich_lock);
		}
		if (cfg.persist) {
			struct zam_persist_update ups[32];
			uint32_t n = 0;
			uint32_t i = 0;

			pthread_mutex_lock(&d->upd_lock);
			while (i < d->upd_count &&
			       n < sizeof(ups) / sizeof(ups[0])) {
				if (d->persist_have_cursor &&
				    d->upd_q[i].seq <= d->persist_cursor) {
					ups[n++] = d->upd_q[i];
					d->upd_q[i] =
						d->upd_q[--d->upd_count];
				} else {
					i++;
				}
			}
			pthread_mutex_unlock(&d->upd_lock);
			if (n && zam_persist_write_updates(
					 &d->persist, ups, n,
					 real_ns_now()) < 0 &&
			    mono_ns_now() - d->persist_fail_log_ns >
				    ZAM_LOG_ERR_INTERVAL_NS) {
				ULOG_WARN("history update correction failed (%s)\n",
					  d->persist.last_error);
				d->persist_fail_log_ns = mono_ns_now();
			}
		}
		persist_sleep(d, ZAM_PERSIST_INTERVAL_NS);
	}
	return NULL;
}

/* ------------------------------------------------------------ ubus object */

static int reply_json(struct ubus_context *ctx, struct ubus_request_data *req,
		      const char *json)
{
	struct blob_buf b;
	int ret;

	if (!json)
		return UBUS_STATUS_NO_MEMORY;
	memset(&b, 0, sizeof(b));
	if (blob_buf_init(&b, 0) != 0)
		return UBUS_STATUS_NO_MEMORY;
	if (!zam_rpc_blob_from_json(&b, json)) {
		blob_buf_free(&b);
		ULOG_ERR("internal JSON rejected by blobmsg parser\n");
		return UBUS_STATUS_PARSE_ERROR;
	}
	ret = ubus_send_reply(ctx, req, b.head);
	blob_buf_free(&b);
	return ret;
}

static int reply_error(struct ubus_context *ctx, struct ubus_request_data *req,
		       const char *message)
{
	char *json = zam_json_err(message);
	int ret = reply_json(ctx, req, json);

	free(json);
	return ret;
}

static int h_status(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_ring_stats st;
	struct zam_cfg cfg;
	int available;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	(void)msg;
	zam_ring_stats_get(&d->ring, &st);
	st.quic_samples = atomic_load(&d->quic_samples);
	st.quic_decoded = atomic_load(&d->quic_decoded);
	st.quic_failed = atomic_load(&d->quic_failed);
	cfg_snapshot(d, &cfg);
	pthread_mutex_lock(&d->status_lock);
	available = d->available;
	pthread_mutex_unlock(&d->status_lock);
	{
		struct zam_persist_status pst;

		zam_persist_status(&d->persist, &pst);
		json = zam_json_status(&st, &cfg, available, &pst);
	}
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_list(struct ubus_context *ctx, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_query q;
	struct zam_selection sel;
	struct zam_cfg cfg;
	char *json = NULL;
	int ret;

	(void)obj;
	(void)method;
	if (zam_rpc_parse_query(msg, false, &q) != 0)
		return reply_error(ctx, req, "invalid list arguments");
	cfg_snapshot(d, &cfg);
	pthread_rwlock_rdlock(&d->enrich_lock);
	if (zam_query_select(&d->ring, &d->enrich, &q, &sel) == 0) {
		json = zam_json_list(&sel, &d->enrich, &cfg);
		zam_selection_free(&sel);
	}
	pthread_rwlock_unlock(&d->enrich_lock);
	if (!json)
		return reply_error(ctx, req, "out of memory");
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_devices(struct ubus_context *ctx, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_cfg cfg;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	(void)msg;
	cfg_snapshot(d, &cfg);
	pthread_rwlock_rdlock(&d->enrich_lock);
	json = zam_json_devices_sqm(&d->ring, &d->enrich, &cfg,
				    sqm_snapshot(d, &cfg));
	pthread_rwlock_unlock(&d->enrich_lock);
	if (!json)
		return reply_error(ctx, req, "out of memory");
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_rank(struct ubus_context *ctx, struct ubus_object *obj,
		  struct ubus_request_data *req, const char *method,
		  struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_cfg cfg;
	uint32_t limit = 10;
	char from[16] = "";
	char to[16] = "";
	const struct zam_sqm_snapshot *snap;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	if (zam_rpc_parse_rank(msg, &limit, from, sizeof(from), to,
			       sizeof(to)) != 0)
		return reply_error(ctx, req, "invalid rank arguments");
	cfg_snapshot(d, &cfg);
	if (from[0])
		snap = sqm_range_snapshot(d, &cfg, from, to);
	else
		snap = sqm_snapshot(d, &cfg);
	json = zam_json_rank(snap, limit, from, to);
	if (!json)
		return reply_error(ctx, req, "out of memory");
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_export(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_query q;
	struct zam_cfg cfg;
	char path[ZAM_EXPORT_PATH_MAX];
	uint32_t rows = 0;
	uint32_t seq;
	char *json;
	int rc;
	int ret;

	(void)obj;
	(void)method;
	if (zam_rpc_parse_query(msg, true, &q) != 0)
		return reply_error(ctx, req, "invalid export arguments");
	seq = atomic_fetch_add(&d->export_seq, 1U) + 1U;
	if (zam_export_path(path, sizeof(path), ZAM_EXPORT_DIR,
			    (unsigned int)getpid(), seq, real_ns_now()) != 0)
		return reply_error(ctx, req, "cannot build export path");
	cfg_snapshot(d, &cfg);
	pthread_rwlock_rdlock(&d->enrich_lock);
	rc = zam_csv_export(&d->ring, &d->enrich, &cfg, &q, path, &rows);
	pthread_rwlock_unlock(&d->enrich_lock);
	if (rc != 0)
		return reply_error(ctx, req, "csv export failed");
	/* Keep the tmpfs bounded: newest N files only (best effort). */
	(void)zam_export_cleanup(ZAM_EXPORT_DIR, ZAM_EXPORT_KEEP_DEFAULT);
	json = zam_json_export(path, rows);
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_clear(struct ubus_context *ctx, struct ubus_object *obj,
		   struct ubus_request_data *req, const char *method,
		   struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	uint32_t cleared = 0;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	(void)msg;
	(void)zam_ring_clear(&d->ring, &cleared);
	ULOG_INFO("audit ring cleared (%u records)\n", cleared);
	json = zam_json_clear_result(cleared);
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_rename(struct ubus_context *ctx, struct ubus_object *obj,
		    struct ubus_request_data *req, const char *method,
		    struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	uint8_t mac[6];
	char name[ZAM_NAME_MAX];
	char macstr[24];
	char *json;
	int ret;

	(void)obj;
	(void)method;
	if (zam_rpc_parse_rename(msg, mac, name, sizeof(name)) != 0)
		return reply_error(ctx, req, "invalid mac or name");
	zam_format_mac(mac, macstr, sizeof(macstr));
	pthread_rwlock_wrlock(&d->enrich_lock);
	(void)zam_enrich_set_alias(&d->enrich, mac, name);
	pthread_rwlock_unlock(&d->enrich_lock);
	persist_aliases(d);
	json = zam_json_rename_result(macstr, name);
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_config_get(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_cfg cfg;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	(void)msg;
	cfg_snapshot(d, &cfg);
	json = zam_json_config(&cfg);
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

static int h_config_set(struct ubus_context *ctx, struct ubus_object *obj,
			struct ubus_request_data *req, const char *method,
			struct blob_attr *msg)
{
	struct zam_daemon *d = g_daemon;
	struct zam_cfg next;
	struct zam_cfg prev;
	uint32_t changed = 0;
	char *json;
	int ret;

	(void)obj;
	(void)method;
	cfg_snapshot(d, &prev);
	next = prev;
	if (zam_rpc_parse_config(msg, &next, &changed) != 0)
		return reply_error(ctx, req, "invalid configuration value");
	if (!changed) {
		json = zam_json_ok();
		ret = reply_json(ctx, req, json);
		free(json);
		return ret;
	}
	if ((changed & ZAM_CFG_KEY_RING_SIZE) &&
	    zam_ring_resize(&d->ring, (uint32_t)next.ring_size) != 0)
		return reply_error(ctx, req, "ring resize failed");
	pthread_mutex_lock(&d->cfg_lock);
	d->cfg = next;
	d->cfg_gen++;
	pthread_mutex_unlock(&d->cfg_lock);
	wake_poll(d);

	if (changed & ZAM_CFG_KEY_ENABLED)
		persist_cfg_option("enabled", next.enabled);
	if (changed & ZAM_CFG_KEY_SAMPLE_LEN)
		persist_cfg_option("sample_len", next.sample_len);
	if (changed & ZAM_CFG_KEY_POLL_MS)
		persist_cfg_option("poll_ms", next.poll_ms);
	if (changed & ZAM_CFG_KEY_RING_SIZE)
		persist_cfg_option("ring_size", next.ring_size);
	if (changed & ZAM_CFG_KEY_MASK_MAC)
		persist_cfg_option("mask_mac", next.mask_mac);
	if (changed & ZAM_CFG_KEY_MASK_IP)
		persist_cfg_option("mask_ip", next.mask_ip);
	if (changed & ZAM_CFG_KEY_DNS_DEDUPE_SEC)
		persist_cfg_option("dns_dedupe_sec", next.dns_dedupe_sec);
	if (changed & ZAM_CFG_KEY_HTTP)
		persist_cfg_option("http", next.http);
	if (changed & ZAM_CFG_KEY_TLS)
		persist_cfg_option("tls", next.tls);
	if (changed & ZAM_CFG_KEY_DNS)
		persist_cfg_option("dns", next.dns);
	if (changed & ZAM_CFG_KEY_QUIC_META)
		persist_cfg_option("quic_meta", next.quic_meta);
	if (changed & ZAM_CFG_KEY_QUIC)
		persist_cfg_option("quic", next.quic);
	if (changed & ZAM_CFG_KEY_PERSIST)
		persist_cfg_option("persist", next.persist);
	if (changed & ZAM_CFG_KEY_RETAIN_DAYS)
		persist_cfg_option("retain_days", next.retain_days);
	if (changed & ZAM_CFG_KEY_MAX_MB)
		persist_cfg_option("max_mb", next.max_mb);
	if (uci_commit() != 0)
		ULOG_WARN("could not commit zte-audit config\n");

	json = zam_json_ok();
	ret = reply_json(ctx, req, json);
	free(json);
	return ret;
}

/* Argument validation is done by audit_rpc.c, so the ubus methods need no
 * blobmsg policy (UBUS_METHOD_NOARG); this also avoids libubus'
 * ARRAY_SIZE(NULL) policy expansion. */
static const struct ubus_method zam_methods[] = {
	UBUS_METHOD_NOARG("status", h_status),
	UBUS_METHOD_NOARG("list", h_list),
	UBUS_METHOD_NOARG("devices", h_devices),
	UBUS_METHOD_NOARG("rank", h_rank),
	UBUS_METHOD_NOARG("export", h_export),
	UBUS_METHOD_NOARG("clear", h_clear),
	UBUS_METHOD_NOARG("rename", h_rename),
	UBUS_METHOD_NOARG("config_get", h_config_get),
	UBUS_METHOD_NOARG("config_set", h_config_set),
};

static struct ubus_object_type zam_obj_type =
	UBUS_OBJECT_TYPE("zte.audit", zam_methods);

/* --------------------------------------------------------------- signals */

static void sig_term_cb(struct uloop_signal *s)
{
	(void)s;
	uloop_end();
}

static void sig_hup_cb(struct uloop_signal *s)
{
	(void)s;
	if (!g_daemon)
		return;
	atomic_store(&g_daemon->reload_requested, 1);
	wake_poll(g_daemon);
}

/* --------------------------------------------------------- one-shot modes */

static int disable_engines(void)
{
	const char *path = getenv("ZTE_AUDIT_CTL_DEV");
	struct zte_sqm_audit_cfg sc;
	int fd;
	int rc;

	if (!path || !*path)
		path = ZAM_CTL_DEV_DEFAULT;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "zte-auditd: cannot open %s: %s\n", path,
			strerror(errno));
		return 1;
	}
	memset(&sc, 0, sizeof(sc));
	sc.enable_mask = 0;
	sc.sample_len = ZAM_DEFAULT_SAMPLE_LEN;
	rc = ioctl(fd, ZTE_SQM_AUDIT_SET, &sc);
	if (rc < 0)
		fprintf(stderr, "zte-auditd: ZTE_SQM_AUDIT_SET: %s\n",
			strerror(errno));
	close(fd);
	return rc < 0 ? 1 : 0;
}

static void usage(const char *prog)
{
	printf("Usage: %s [--selftest[=DIR]] [--disable-engines] [--version]\n"
	       "\n"
	       "  (no option)        run the audit daemon in the foreground\n"
	       "  --selftest[=DIR]   run the built-in self test and exit\n"
	       "  --disable-engines  switch the kernel audit engine off and exit\n"
	       "                     (used by /etc/init.d/zte-audit on stop)\n",
	       prog);
}

/* ------------------------------------------------------------------- main */

int main(int argc, char **argv)
{
	struct zam_daemon *d;
	struct uloop_signal sig_term;
	struct uloop_signal sig_hup;
	struct uloop_signal sig_int;
	struct zam_cfg cfg;
	struct zam_alias_table aliases;
	const char *env;
	const char *selftest_dir = NULL;
	int selftest = 0;
	pthread_condattr_t cattr;
	pthread_t thread;
	int thread_started = 0;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--selftest")) {
			selftest = 1;
		} else if (!strncmp(argv[i], "--selftest=", 11)) {
			selftest = 1;
			selftest_dir = argv[i] + 11;
		} else if (!strcmp(argv[i], "--disable-engines")) {
			return disable_engines();
		} else if (!strcmp(argv[i], "--version")) {
			printf("zte-auditd 1.0 (P1, CONTRACT-P1 v1)\n");
			return 0;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "zte-auditd: unknown option '%s'\n",
				argv[i]);
			usage(argv[0]);
			return 1;
		}
	}

	ulog_open(ULOG_STDIO, LOG_DAEMON, "zte-auditd");
	ulog_threshold(LOG_INFO);

	if (selftest) {
		int rc;

		if (!selftest_dir || !*selftest_dir)
			selftest_dir = getenv("ZTE_AUDIT_SELFTEST_DIR");
		if (!selftest_dir || !*selftest_dir)
			selftest_dir = "/tmp";
		rc = zam_selftest_run(selftest_dir, stdout);
		return rc == 0 ? 0 : 1;
	}

	d = calloc(1, sizeof(*d));
	if (!d) {
		fprintf(stderr, "zte-auditd: out of memory\n");
		return 1;
	}
	g_daemon = d;

	env = getenv("ZTE_AUDIT_CTL_DEV");
	snprintf(d->ctl_path, sizeof(d->ctl_path), "%s",
		 (env && *env) ? env : ZAM_CTL_DEV_DEFAULT);
	env = getenv("ZTE_AUDIT_CONFIG");
	snprintf(d->cfg_path, sizeof(d->cfg_path), "%s",
		 (env && *env) ? env : ZAM_CONFIG_DEFAULT);
	d->fd = -1;

	memset(&aliases, 0, sizeof(aliases));
	if (zam_cfg_load(&cfg, &aliases, d->cfg_path) != 0)
		ULOG_WARN("cannot read %s, using defaults\n", d->cfg_path);
	/* aliases persisted by rename (task-34/W17) win over UCI device_alias */
	(void)zam_alias_table_load(&aliases, ZAM_ALIAS_FILE_PATH);
	d->cfg = cfg;
	if (zam_ring_init(&d->ring, (uint32_t)cfg.ring_size) != 0) {
		ULOG_ERR("cannot allocate audit ring (%d entries)\n",
			 cfg.ring_size);
		return 1;
	}
	zam_enrich_init(&d->enrich);
	d->enrich.aliases = aliases;
	(void)zam_enrich_load_apps(&d->enrich, ZAM_APPS_MAP_PATH);
	(void)zam_enrich_load_leases(&d->enrich, ZAM_LEASES_PATH);
	d->getbuf = calloc(1, sizeof(*d->getbuf));
	if (!d->getbuf) {
		ULOG_ERR("cannot allocate ioctl batch buffer\n");
		zam_ring_destroy(&d->ring);
		return 1;
	}
	/* Read-only SQM statistics cache: optional, degrade to audit-only view
	 * when the allocation fails (never fatal, audit must keep working). */
	d->sqm = calloc(1, sizeof(*d->sqm));
	d->sqm_next = calloc(1, sizeof(*d->sqm_next));
	d->sqm_json = malloc(ZAM_SQM_JSON_MAX);
	if (!d->sqm || !d->sqm_next || !d->sqm_json) {
		ULOG_WARN("cannot allocate SQM stats cache, hw stats disabled\n");
		free(d->sqm);
		free(d->sqm_next);
		free(d->sqm_json);
	free(d->sqm_range);
	free(d->sqm_range_next);
	free(d->sqm_range_json);
	free(d->flows_json);
		d->sqm = NULL;
		d->sqm_next = NULL;
		d->sqm_json = NULL;
	} else {
		zam_sqm_snapshot_init(d->sqm);
		zam_sqm_snapshot_init(d->sqm_next);
	}
	d->sqm_range = calloc(1, sizeof(*d->sqm_range));
	d->sqm_range_next = calloc(1, sizeof(*d->sqm_range_next));
	d->sqm_range_json = malloc(ZAM_SQM_JSON_MAX);
	if (d->sqm_range && d->sqm_range_next && d->sqm_range_json) {
		zam_sqm_snapshot_init(d->sqm_range);
		zam_sqm_snapshot_init(d->sqm_range_next);
	} else {
		ULOG_WARN("cannot allocate SQM range cache, rank range degraded\n");
		free(d->sqm_range);
		free(d->sqm_range_next);
		free(d->sqm_range_json);
		d->sqm_range = NULL;
		d->sqm_range_next = NULL;
		d->sqm_range_json = NULL;
	}
	d->flows_json = malloc(ZAM_SQM_JSON_MAX);
	if (d->flows_json) {
		zam_flow_table_init(&d->flows);
		zam_flow_pending_init(&d->pending);
	} else {
		ULOG_WARN("cannot allocate connections buffer, flow bytes disabled\n");
	}
	if (pthread_mutex_init(&d->cfg_lock, NULL) != 0 ||
	    pthread_mutex_init(&d->cond_lock, NULL) != 0 ||
	    pthread_mutex_init(&d->status_lock, NULL) != 0 ||
	    pthread_mutex_init(&d->upd_lock, NULL) != 0 ||
	    pthread_rwlock_init(&d->enrich_lock, NULL) != 0) {
		ULOG_ERR("cannot initialise locks\n");
		return 1;
	}
	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	if (pthread_cond_init(&d->cond, &cattr) != 0) {
		pthread_condattr_destroy(&cattr);
		ULOG_ERR("cannot initialise condition variable\n");
		return 1;
	}
	pthread_condattr_destroy(&cattr);
	(void)ctl_open(d);

	{
		const char *pdir = getenv("ZTE_AUDIT_PERSIST_DIR");

		zam_persist_init(&d->persist, pdir);
		d->persist_batch = calloc(ZAM_PERSIST_BATCH,
					  sizeof(struct zam_rec));
		if (!d->persist_batch)
			ULOG_WARN("history persistence disabled: out of memory\n");
	}

	signal(SIGPIPE, SIG_IGN);
	if (uloop_init() != 0) {
		ULOG_ERR("uloop_init failed\n");
		return 1;
	}
	/* ubusd is normally started by procd before rcS, but tolerate a slow/
	 * restarting ubusd: retry for ~15 s instead of failing on the first
	 * connect, so procd does not respawn-loop the daemon on boot. */
	for (i = 0; i < 30 && !d->ubus; i++) {
		d->ubus = ubus_connect(NULL);
		if (!d->ubus)
			usleep(500000);
	}
	if (!d->ubus) {
		ULOG_ERR("cannot connect to ubusd after retries, exiting (procd will respawn)\n");
		uloop_done();
		return 1;
	}
	ubus_add_uloop(d->ubus);
	d->obj.name = "zte.audit";
	d->obj.type = &zam_obj_type;
	d->obj.methods = zam_methods;
	d->obj.n_methods = ARRAY_SIZE(zam_methods);
	if (ubus_add_object(d->ubus, &d->obj) != 0) {
		ULOG_ERR("cannot register ubus object zte.audit\n");
		ubus_free(d->ubus);
		uloop_done();
		return 1;
	}
	/* Compatibility alias for the A2/A3 design and rpcd plugins. */
	d->obj_alias = d->obj;
	d->obj_alias.name = "luci.zte-audit";
	if (ubus_add_object(d->ubus, &d->obj_alias) != 0)
		ULOG_WARN("cannot register ubus alias luci.zte-audit\n");

	memset(&sig_term, 0, sizeof(sig_term));
	sig_term.signo = SIGTERM;
	sig_term.cb = sig_term_cb;
	uloop_signal_add(&sig_term);
	memset(&sig_int, 0, sizeof(sig_int));
	sig_int.signo = SIGINT;
	sig_int.cb = sig_term_cb;
	uloop_signal_add(&sig_int);
	memset(&sig_hup, 0, sizeof(sig_hup));
	sig_hup.signo = SIGHUP;
	sig_hup.cb = sig_hup_cb;
	uloop_signal_add(&sig_hup);

	if (pthread_create(&thread, NULL, poll_thread, d) != 0) {
		ULOG_ERR("cannot start poll thread\n");
		ubus_free(d->ubus);
		uloop_done();
		return 1;
	}
	thread_started = 1;
	if (pthread_create(&d->persist_tid, NULL, persist_thread, d) != 0) {
		ULOG_WARN("cannot start history persistence thread\n");
	} else {
		d->persist_started = 1;
	}
	ULOG_INFO("zte-auditd started (ring=%u poll_ms=%d enabled=%d)\n",
		  d->ring.cap, cfg.poll_ms, cfg.enabled);

	uloop_run();

	/* shutdown */
	pthread_mutex_lock(&d->cond_lock);
	d->stop = 1;
	pthread_cond_broadcast(&d->cond);
	pthread_mutex_unlock(&d->cond_lock);
	if (thread_started)
		pthread_join(thread, NULL);
	if (d->persist_started)
		pthread_join(d->persist_tid, NULL);

	/* Never leave the kernel audit engine enabled without a consumer. */
	if (d->fd >= 0) {
		struct zte_sqm_audit_cfg sc;

		memset(&sc, 0, sizeof(sc));
		sc.enable_mask = 0;
		sc.sample_len = (uint32_t)d->cfg.sample_len;
		if (ioctl(d->fd, ZTE_SQM_AUDIT_SET, &sc) < 0)
			ULOG_WARN("could not disable audit engine: %s\n",
				  strerror(errno));
		close(d->fd);
		d->fd = -1;
	}
	if (d->ubus) {
		(void)ubus_remove_object(d->ubus, &d->obj_alias);
		(void)ubus_remove_object(d->ubus, &d->obj);
		ubus_free(d->ubus);
	}
	uloop_done();
	zam_ring_destroy(&d->ring);
	free(d->getbuf);
	free(d->sqm);
	free(d->sqm_next);
	free(d->sqm_json);
	free(d->sqm_range);
	free(d->sqm_range_next);
	free(d->sqm_range_json);
	free(d->flows_json);
	quic_teardown(d);
	zam_persist_destroy(&d->persist);
	free(d->persist_batch);
	pthread_mutex_destroy(&d->cfg_lock);
	pthread_mutex_destroy(&d->cond_lock);
	pthread_mutex_destroy(&d->status_lock);
	pthread_mutex_destroy(&d->upd_lock);
	pthread_rwlock_destroy(&d->enrich_lock);
	pthread_cond_destroy(&d->cond);
	free(d);
	ULOG_INFO("zte-auditd stopped\n");
	return 0;
}
