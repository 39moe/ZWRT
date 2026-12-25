// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops usage: hardware-accounted per-client/app traffic ledger.
 *
 * Flow records (and therefore conntrack byte counters) are bypassed once a
 * flow is offloaded to the NPU.  The SQM MAC snapshot keeps per-client
 * rx/tx byte counters and per-app byte buckets in hardware, so this module
 * samples it on a timer and accumulates a bounded daily ledger in tmpfs.
 */
#include "ops_common.h"

#define OPS_LIVE_MACS		128U
#define OPS_LAST_MACS		128U
#define OPS_USAGE_ROWS_MAX	8192U

struct last_ent {
	char     mac[18];
	uint64_t rx;
	uint64_t tx;
};

struct usage_row {
	int      day;
	char     mac[18];
	uint64_t rx;	/* down (client rx) */
	uint64_t tx;	/* up (client tx)   */
};

static struct last_ent g_last[OPS_LAST_MACS];
static size_t g_nlast;
static struct usage_row g_rows[OPS_USAGE_ROWS_MAX];
static size_t g_nrows;

static void mac_fmt(const uint8_t m[6], char out[18])
{
	snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x",
		 m[0], m[1], m[2], m[3], m[4], m[5]);
}

static int day_of(time_t t)
{
	struct tm lt;

	localtime_r(&t, &lt);
	return (lt.tm_year + 1900) * 10000 + (lt.tm_mon + 1) * 100 + lt.tm_mday;
}

static void last_load(void)
{
	FILE *f = fopen(OPS_USAGE_LAST_FILE, "r");
	char line[128];

	g_nlast = 0;
	if (!f)
		return;
	while (g_nlast < OPS_LAST_MACS && fgets(line, sizeof(line), f)) {
		char mac[18];
		unsigned long long rx = 0, tx = 0;

		if (sscanf(line, "%17s %llu %llu", mac, &rx, &tx) != 3)
			continue;
		snprintf(g_last[g_nlast].mac, sizeof(g_last[g_nlast].mac), "%s", mac);
		g_last[g_nlast].rx = rx;
		g_last[g_nlast].tx = tx;
		g_nlast++;
	}
	fclose(f);
}

static struct last_ent *last_find(const char *mac)
{
	for (size_t i = 0; i < g_nlast; i++)
		if (!strcasecmp(g_last[i].mac, mac))
			return &g_last[i];
	return NULL;
}

static void rows_load(void)
{
	FILE *f = fopen(OPS_USAGE_DAY_FILE, "r");
	char line[160];

	g_nrows = 0;
	if (!f)
		return;
	while (g_nrows < OPS_USAGE_ROWS_MAX && fgets(line, sizeof(line), f)) {
		int day;
		char mac[18];
		unsigned long long rx = 0, tx = 0;

		if (sscanf(line, "%d %17s %llu %llu", &day, mac, &rx, &tx) != 4)
			continue;
		g_rows[g_nrows].day = day;
		snprintf(g_rows[g_nrows].mac, sizeof(g_rows[g_nrows].mac), "%s", mac);
		g_rows[g_nrows].rx = rx;
		g_rows[g_nrows].tx = tx;
		g_nrows++;
	}
	fclose(f);
}

static struct usage_row *row_find(int day, const char *mac)
{
	for (size_t i = 0; i < g_nrows; i++)
		if (g_rows[i].day == day && !strcasecmp(g_rows[i].mac, mac))
			return &g_rows[i];
	return NULL;
}

static struct usage_row *row_alloc(int day, const char *mac)
{
	struct usage_row *r;

	if (g_nrows >= OPS_USAGE_ROWS_MAX)
		return NULL;
	r = &g_rows[g_nrows++];
	memset(r, 0, sizeof(*r));
	r->day = day;
	snprintf(r->mac, sizeof(r->mac), "%s", mac);
	return r;
}

static int rows_save(int cutoff_day)
{
	struct zc_buf b;

	zc_buf_init(&b, 4096);
	for (size_t i = 0; i < g_nrows; i++) {
		if (g_rows[i].day < cutoff_day)
			continue;
		zc_buf_printf(&b, "%d %s %llu %llu\n", g_rows[i].day,
			      g_rows[i].mac, (unsigned long long)g_rows[i].rx,
			      (unsigned long long)g_rows[i].tx);
	}
	int rc;

	if (!b.oom && b.data)
		rc = ops_write_file(OPS_USAGE_DAY_FILE, b.data, b.len, false);
	else
		rc = -ENOMEM;
	zc_buf_free(&b);
	return rc;
}

static int usage_live(struct zte_npu_sqm_mac_rec *macs, uint32_t cap,
		      uint32_t *out_n)
{
	struct zte_npu_sqm_mac_snap_req req;
	time_t now = time(NULL);
	struct tm lt;

	*out_n = 0;
	memset(&req, 0, sizeof(req));
	localtime_r(&now, &lt);
	req.version = ZTE_NPU_CTL_VERSION;
	req.tz_offset_min = 0;
	req.cur_wday = (uint16_t)lt.tm_wday;
	req.cur_min_of_day = (uint32_t)(lt.tm_hour * 60 + lt.tm_min);
	req.cur_slot = (uint16_t)(req.cur_min_of_day / 30U);
	req.max_macs = cap;
	req.macs_ptr = (uint64_t)(uintptr_t)macs;
	if (zc_npu_ctl_call(ZTE_NPU_CTL_IOC_SQM_MAC_SNAP, &req, false) != 0)
		return -1;
	if (req.out_macs > cap)
		req.out_macs = cap;
	*out_n = req.out_macs;
	return 0;
}

int ops_usage_sample(bool quiet)
{
	struct zte_npu_sqm_mac_rec *macs;
	uint32_t nlive = 0;
	struct zc_uci_doc doc;
	uint32_t keep_days = OPS_USAGE_RETAIN_DAYS;
	time_t now = time(NULL);
	int today = day_of(now);
	int cutoff = day_of(now - (time_t)keep_days * 86400);
	struct zc_buf lb;

	if (ops_ensure_dir() != 0)
		return -1;
	memset(&doc, 0, sizeof(doc));
	if (zc_uci_load(OPS_CFG_PATH, &doc) == 0) {
		const struct zc_uci_sec *u = ops_sec_first(&doc, "usage");

		if (u) {
			if (!zc_uci_get_bool(u, "enabled", true)) {
				zc_uci_free(&doc);
				return 0;
			}
			keep_days = zc_uci_get_u32(u, "retain_days",
						   OPS_USAGE_RETAIN_DAYS);
			if (keep_days < 2U)
				keep_days = 2U;
			if (keep_days > 730U)
				keep_days = 730U;
			cutoff = day_of(now - (time_t)keep_days * 86400);
		}
	}

	macs = calloc(OPS_LIVE_MACS, sizeof(*macs));
	if (!macs) {
		zc_uci_free(&doc);
		return -1;
	}
	if (usage_live(macs, OPS_LIVE_MACS, &nlive) != 0) {
		free(macs);
		zc_uci_free(&doc);
		return -1;
	}

	rows_load();
	last_load();
	zc_buf_init(&lb, 4096);

	char cur[OPS_LIVE_MACS][18];
	size_t ncur = 0;

	for (uint32_t i = 0; i < nlive; i++) {
		const struct zte_npu_sqm_mac_rec *m = &macs[i];
		char mac[18];
		uint64_t drx, dtx;
		struct last_ent *le;
		struct usage_row *r;

		mac_fmt(m->mac, mac);
		if (ncur < OPS_LIVE_MACS)
			snprintf(cur[ncur++], sizeof(cur[0]), "%s", mac);
		if (m->rx_bytes == 0ULL && m->tx_bytes == 0ULL)
			continue;
		le = last_find(mac);
		if (!le) {
			/* First sighting: record the baseline only; counters
			 * accumulated since boot must not count as today's traffic. */
			drx = 0ULL;
			dtx = 0ULL;
		} else {
			drx = (m->rx_bytes >= le->rx) ? m->rx_bytes - le->rx
						      : m->rx_bytes;
			dtx = (m->tx_bytes >= le->tx) ? m->tx_bytes - le->tx
						      : m->tx_bytes;
		}
		zc_buf_printf(&lb, "%s %llu %llu\n", mac,
			      (unsigned long long)m->rx_bytes,
			      (unsigned long long)m->tx_bytes);
		if (drx == 0ULL && dtx == 0ULL)
			continue;

		r = row_find(today, mac);
		if (!r)
			r = row_alloc(today, mac);
		if (r) {
			r->rx += drx;
			r->tx += dtx;
		}
	}
	/* Keep baselines of clients that are temporarily absent from the live
	 * snapshot; otherwise their whole boot-time counter would be counted
	 * again as a delta when they reappear. */
	for (size_t i = 0; i < g_nlast; i++) {
		bool seen = false;

		for (size_t k = 0; k < ncur; k++)
			if (!strcasecmp(cur[k], g_last[i].mac)) {
				seen = true;
				break;
			}
		if (!seen)
			zc_buf_printf(&lb, "%s %llu %llu\n", g_last[i].mac,
				      (unsigned long long)g_last[i].rx,
				      (unsigned long long)g_last[i].tx);
	}

	if (!lb.oom && lb.data)
		(void)ops_write_file(OPS_USAGE_LAST_FILE, lb.data, lb.len, false);
	zc_buf_free(&lb);
	(void)rows_save(cutoff);
	if (!quiet)
		printf("sampled clients=%u ledger_rows=%zu day=%d\n",
		       nlive, g_nrows, today);
	free(macs);
	zc_uci_free(&doc);
	return 0;
}

bool ops_usage_month_bytes(const char *mac, uint64_t *rx, uint64_t *tx)
{
	time_t now = time(NULL);
	int month = day_of(now) / 100;
	bool found = false;

	*rx = 0;
	*tx = 0;
	if (!mac || !*mac)
		return false;
	rows_load();
	for (size_t i = 0; i < g_nrows; i++) {
		if (g_rows[i].day / 100 != month)
			continue;
		if (strcasecmp(g_rows[i].mac, mac) != 0)
			continue;
		*rx += g_rows[i].rx;
		*tx += g_rows[i].tx;
		found = true;
	}
	return found;
}

int ops_usage_json(struct zc_buf *jb, int days)
{
	time_t now = time(NULL);
	int today = day_of(now);
	int this_month = today / 100;
	int cutoff = days > 0 ? day_of(now - (time_t)days * 86400) : 0;
	struct zte_npu_sqm_mac_rec *macs;
	uint32_t nlive = 0;
	int nclients = 0;

	macs = calloc(OPS_LIVE_MACS, sizeof(*macs));
	if (!macs)
		return -1;
	(void)usage_live(macs, OPS_LIVE_MACS, &nlive);
	rows_load();

	zc_buf_puts(jb, "{\"ok\":true,\"today\":");
	zc_buf_printf(jb, "%d,\"month\":%d,\"clients\":[", today, this_month);

	/* Per-client rows built from the ledger union today/month totals. */
	/* First gather distinct MACs of the current month (and live ones). */
	char seen[OPS_LIVE_MACS + 64][18];
	size_t nseen = 0;

	for (size_t i = 0; i < g_nrows && nseen < OPS_LIVE_MACS + 64; i++) {
		bool dup = false;

		if (g_rows[i].day / 100 != this_month &&
		    (!cutoff || g_rows[i].day < cutoff))
			continue;
		for (size_t k = 0; k < nseen; k++)
			if (!strcasecmp(seen[k], g_rows[i].mac)) {
				dup = true;
				break;
			}
		if (!dup)
			snprintf(seen[nseen++], 18, "%s", g_rows[i].mac);
	}
	for (uint32_t i = 0; i < nlive && nseen < OPS_LIVE_MACS + 64; i++) {
		char mac[18];
		bool dup = false;

		mac_fmt(macs[i].mac, mac);
		for (size_t k = 0; k < nseen; k++)
			if (!strcasecmp(seen[k], mac)) {
				dup = true;
				break;
			}
		if (!dup)
			snprintf(seen[nseen++], 18, "%s", mac);
	}

	for (size_t s = 0; s < nseen; s++) {
		uint64_t today_rx = 0, today_tx = 0, month_rx = 0, month_tx = 0;
		const struct zte_npu_sqm_mac_rec *live = NULL;

		for (size_t i = 0; i < g_nrows; i++) {
			if (strcasecmp(g_rows[i].mac, seen[s]) != 0)
				continue;
			if (g_rows[i].day == today) {
				today_rx += g_rows[i].rx;
				today_tx += g_rows[i].tx;
			}
			if (g_rows[i].day / 100 == this_month) {
				month_rx += g_rows[i].rx;
				month_tx += g_rows[i].tx;
			}
		}
		for (uint32_t i = 0; i < nlive; i++) {
			char mac[18];

			mac_fmt(macs[i].mac, mac);
			if (!strcasecmp(mac, seen[s])) {
				live = &macs[i];
				break;
			}
		}
		if (today_rx == 0ULL && today_tx == 0ULL &&
		    month_rx == 0ULL && month_tx == 0ULL && !live)
			continue;
		if (nclients)
			zc_buf_puts(jb, ",");
		zc_buf_puts(jb, "{\"mac\":");
		zc_buf_json_str(jb, seen[s]);
		zc_buf_printf(jb,
			      ",\"today_rx\":%llu,\"today_tx\":%llu,"
			      "\"month_rx\":%llu,\"month_tx\":%llu,"
			      "\"live_rx\":%llu,\"live_tx\":%llu,"
			      "\"live\":%s,\"apps\":[",
			      (unsigned long long)today_rx,
			      (unsigned long long)today_tx,
			      (unsigned long long)month_rx,
			      (unsigned long long)month_tx,
			      (unsigned long long)(live ? live->rx_bytes : 0ULL),
			      (unsigned long long)(live ? live->tx_bytes : 0ULL),
			      live ? "true" : "false");
		if (live) {
			bool first = true;

			for (unsigned int a = 0; a < ZTE_NPU_SQM_MAC_TOP_APPS; a++) {
				const struct zte_npu_sqm_mac_app *ap = &live->apps[a];

				if (ap->bytes == 0ULL && ap->hits == 0U &&
				    ap->app_id == 0U && ap->cat_id == 0U)
					continue;
				if (!first)
					zc_buf_puts(jb, ",");
				zc_buf_printf(jb,
					      "{\"app_id\":%u,\"cat_id\":%u,"
					      "\"bytes\":%llu,\"hits\":%u,"
					      "\"active_sec\":%u}",
					      (unsigned int)ap->app_id,
					      (unsigned int)ap->cat_id,
					      (unsigned long long)ap->bytes,
					      (unsigned int)ap->hits,
					      (unsigned int)ap->active_sec);
				first = false;
			}
		}
		zc_buf_puts(jb, "]}");
		nclients++;
	}
	zc_buf_puts(jb, "]}\n");
	free(macs);
	return 0;
}

int ops_cmd_usage(int argc, char **argv)
{
	bool json = false;
	int days = 30;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json"))
			json = true;
		else if (!strcmp(argv[i], "sample"))
			return ops_usage_sample(false) == 0 ? 0 : 1;
		else if (!strcmp(argv[i], "--days") && i + 1 < argc)
			days = atoi(argv[++i]);
		else
			return 2;
	}
	if (json) {
		struct zc_buf jb;

		zc_buf_init(&jb, 4096);
		if (ops_usage_json(&jb, days) != 0) {
			zc_buf_free(&jb);
			return 1;
		}
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
		return 0;
	}
	/* Human-readable summary */
	{
		int cutoff = days > 0 ? day_of(time(NULL) - (time_t)days * 86400) : 0;

		rows_load();
		printf("%-8s %-18s %12s %12s\n", "day", "mac", "down", "up");
		for (size_t i = 0; i < g_nrows; i++)
			if (!cutoff || g_rows[i].day >= cutoff)
				printf("%-8d %-18s %12llu %12llu\n",
				       g_rows[i].day, g_rows[i].mac,
				       (unsigned long long)g_rows[i].rx,
				       (unsigned long long)g_rows[i].tx);
		return 0;
	}
}
