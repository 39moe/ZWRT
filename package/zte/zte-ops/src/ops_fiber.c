// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops fiber: PON optical health sampling, trend and threshold alerts.
 *
 * Reads the structured status of zte-ponctl (BOSA DDM: rx/tx power, bias,
 * temperature) on every tick, keeps a bounded ring of samples in tmpfs and
 * raises a rate-limited syslog alert when a threshold is crossed.
 */
#include "ops_common.h"

#define OPS_FIBER_MAX_SAMPLES	2048U
#define OPS_FIBER_ALERT_METRICS	4U

struct fiber_sample {
	uint64_t ts;
	double rx;
	double tx;
	double temp;
	double bias;
};

struct fiber_alert_state {
	char     metric[16];
	uint64_t ts;
	double   value;
};

static struct fiber_sample g_samples[OPS_FIBER_MAX_SAMPLES];
static size_t g_nsamples;
static struct fiber_alert_state g_alerts[OPS_FIBER_ALERT_METRICS];
static size_t g_nalerts;

static bool json_num(const char *js, const char *key, double *out)
{
	char pat[64];
	const char *p;
	char *end = NULL;
	double v;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(js, pat);
	if (!p)
		return false;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		p++;
	if (strncmp(p, "null", 4) == 0)
		return false;
	v = strtod(p, &end);
	if (end == p)
		return false;
	*out = v;
	return true;
}

static bool json_bool(const char *js, const char *key)
{
	char pat[64];

	snprintf(pat, sizeof(pat), "\"%s\":true", key);
	return strstr(js, pat) != NULL;
}

static void fiber_samples_load(void)
{
	FILE *f = fopen(OPS_FIBER_FILE, "r");
	char line[160];

	g_nsamples = 0;
	if (!f)
		return;
	while (g_nsamples < OPS_FIBER_MAX_SAMPLES && fgets(line, sizeof(line), f)) {
		unsigned long long ts = 0;
		double rx, tx, temp, bias;

		if (sscanf(line, "%llu %lf %lf %lf %lf", &ts, &rx, &tx,
			   &temp, &bias) != 5)
			continue;
		g_samples[g_nsamples].ts = ts;
		g_samples[g_nsamples].rx = rx;
		g_samples[g_nsamples].tx = tx;
		g_samples[g_nsamples].temp = temp;
		g_samples[g_nsamples].bias = bias;
		g_nsamples++;
	}
	fclose(f);
}

static void fiber_alerts_load(void)
{
	FILE *f = fopen(OPS_FIBER_ALERT_FILE, "r");
	char line[128];

	g_nalerts = 0;
	if (!f)
		return;
	while (g_nalerts < OPS_FIBER_ALERT_METRICS && fgets(line, sizeof(line), f)) {
		char metric[16];
		unsigned long long ts = 0;
		double val = 0;

		if (sscanf(line, "%15s %llu %lf", metric, &ts, &val) != 3)
			continue;
		snprintf(g_alerts[g_nalerts].metric, sizeof(g_alerts[g_nalerts].metric),
			 "%s", metric);
		g_alerts[g_nalerts].ts = ts;
		g_alerts[g_nalerts].value = val;
		g_nalerts++;
	}
	fclose(f);
}

static void fiber_alerts_save(void)
{
	struct zc_buf b;

	zc_buf_init(&b, 256);
	for (size_t i = 0; i < g_nalerts; i++)
		zc_buf_printf(&b, "%s %llu %.2f\n", g_alerts[i].metric,
			      (unsigned long long)g_alerts[i].ts,
			      g_alerts[i].value);
	if (!b.oom && b.data)
		(void)ops_write_file(OPS_FIBER_ALERT_FILE, b.data, b.len, false);
	zc_buf_free(&b);
}

static void fiber_alert_raise(const char *metric, double value,
			      uint64_t now, uint32_t min_interval)
{
	struct fiber_alert_state *st = NULL;

	for (size_t i = 0; i < g_nalerts; i++)
		if (!strcmp(g_alerts[i].metric, metric))
			st = &g_alerts[i];
	if (!st && g_nalerts < OPS_FIBER_ALERT_METRICS) {
		st = &g_alerts[g_nalerts++];
		memset(st, 0, sizeof(*st));
		snprintf(st->metric, sizeof(st->metric), "%s", metric);
	}
	if (!st)
		return;
	if (st->ts && now < st->ts + min_interval)
		return;
	st->ts = now;
	st->value = value;
	syslog(LOG_ERR, "fiber health alert: %s=%.2f", metric, value);
}

int ops_fiber_sample(bool quiet)
{
	struct zc_buf cap;
	char *args[] = { OPS_PON_CTL, "status-json", NULL };
	const char *js;
	struct zc_uci_doc doc;
	const struct zc_uci_sec *fs;
	double rx = 0, tx = 0, temp = 0, bias = 0;
	double rx_min = -27.0, tx_min = -3.0, tx_max = 7.0, temp_max = 70.0;
	uint32_t retain = 720, alert_iv = 900;
	uint64_t now = ops_now();
	bool valid;

	if (ops_ensure_dir() != 0)
		return -1;
	memset(&doc, 0, sizeof(doc));
	memset(&cap, 0, sizeof(cap));
	if (zc_uci_load(OPS_CFG_PATH, &doc) == 0) {
		fs = ops_sec_first(&doc, "fiber");
		if (fs) {
			if (!zc_uci_get_bool(fs, "enabled", false)) {
				zc_uci_free(&doc);
				return 0;
			}
			retain = zc_uci_get_u32(fs, "retain_samples", 720);
			alert_iv = zc_uci_get_u32(fs, "alert_interval_sec", 900);
			rx_min = ops_get_double(fs, "rx_min_dbm", -27.0);
			tx_min = ops_get_double(fs, "tx_min_dbm", -3.0);
			tx_max = ops_get_double(fs, "tx_max_dbm", 7.0);
			temp_max = ops_get_double(fs, "temp_max_c", 70.0);
		}
	}
	if (retain < 10U)
		retain = 10U;
	if (retain > OPS_FIBER_MAX_SAMPLES)
		retain = OPS_FIBER_MAX_SAMPLES;

	/* Pure-router boards (e.g. SR1010) have no PON tooling: skip cleanly
	 * instead of failing every polling cycle. */
	if (access(OPS_PON_CTL, X_OK) != 0) {
		zc_uci_free(&doc);
		if (!quiet)
			fprintf(stderr,
				"zte-ops: no PON interface (zte-ponctl absent)\n");
		return 0;
	}
	if (zc_exec_capture(args, &cap) != 0 || !cap.data || !cap.len) {
		zc_buf_free(&cap);
		zc_uci_free(&doc);
		if (!quiet)
			fprintf(stderr, "zte-ops: zte-ponctl status-json unavailable\n");
		return -1;
	}
	js = cap.data;

	valid = json_bool(js, "ddm_valid") &&
		json_num(js, "rx_power_dbm", &rx) &&
		json_num(js, "tx_power_dbm", &tx);

	if (valid) {
		(void)json_num(js, "temp_c", &temp);
		(void)json_num(js, "tx_bias_ma", &bias);

		fiber_samples_load();
		if (g_nsamples >= OPS_FIBER_MAX_SAMPLES) {
			memmove(&g_samples[0], &g_samples[1],
				(OPS_FIBER_MAX_SAMPLES - 1) * sizeof(g_samples[0]));
			g_nsamples = OPS_FIBER_MAX_SAMPLES - 1;
		}
		g_samples[g_nsamples].ts = now;
		g_samples[g_nsamples].rx = rx;
		g_samples[g_nsamples].tx = tx;
		g_samples[g_nsamples].temp = temp;
		g_samples[g_nsamples].bias = bias;
		g_nsamples++;

		struct zc_buf fb;

		zc_buf_init(&fb, 2048);
		for (size_t i = 0; i < g_nsamples; i++)
			if (i == 0 || i >= g_nsamples - retain)
				zc_buf_printf(&fb, "%llu %.2f %.2f %.2f %.2f\n",
					      (unsigned long long)g_samples[i].ts,
					      g_samples[i].rx, g_samples[i].tx,
					      g_samples[i].temp, g_samples[i].bias);
		if (!fb.oom && fb.data)
			(void)ops_write_file(OPS_FIBER_FILE, fb.data, fb.len, false);
		zc_buf_free(&fb);

		fiber_alerts_load();
		if (rx < rx_min)
			fiber_alert_raise("rx_low", rx, now, alert_iv);
		if (tx < tx_min)
			fiber_alert_raise("tx_low", tx, now, alert_iv);
		if (tx > tx_max)
			fiber_alert_raise("tx_high", tx, now, alert_iv);
		if (temp > temp_max)
			fiber_alert_raise("temp_high", temp, now, alert_iv);
		fiber_alerts_save();

		if (!quiet)
			printf("sampled ts=%llu rx=%.2f tx=%.2f temp=%.2f bias=%.2f\n",
			       (unsigned long long)now, rx, tx, temp, bias);
	} else if (!quiet) {
		fprintf(stderr, "zte-ops: DDM not valid, no fiber sample recorded\n");
	}

	zc_buf_free(&cap);
	zc_uci_free(&doc);
	return valid ? 0 : -1;
}

int ops_fiber_json(struct zc_buf *jb, int history)
{
	struct zc_uci_doc doc;
	double rx_min = -27.0, tx_min = -3.0, tx_max = 7.0, temp_max = 70.0;

	memset(&doc, 0, sizeof(doc));
	if (zc_uci_load(OPS_CFG_PATH, &doc) == 0) {
		const struct zc_uci_sec *fs = ops_sec_first(&doc, "fiber");

		if (fs) {
			rx_min = ops_get_double(fs, "rx_min_dbm", -27.0);
			tx_min = ops_get_double(fs, "tx_min_dbm", -3.0);
			tx_max = ops_get_double(fs, "tx_max_dbm", 7.0);
			temp_max = ops_get_double(fs, "temp_max_c", 70.0);
		}
	}
	fiber_samples_load();
	fiber_alerts_load();

	zc_buf_puts(jb, "{\"ok\":true,\"valid\":");
	zc_buf_puts(jb, g_nsamples ? "true" : "false");
	zc_buf_printf(jb,
		      ",\"thresholds\":{\"rx_min_dbm\":%.2f,\"tx_min_dbm\":%.2f,"
		      "\"tx_max_dbm\":%.2f,\"temp_max_c\":%.2f},\"last\":",
		      rx_min, tx_min, tx_max, temp_max);
	if (g_nsamples) {
		const struct fiber_sample *s = &g_samples[g_nsamples - 1];

		zc_buf_printf(jb,
			      "{\"ts\":%llu,\"rx\":%.2f,\"tx\":%.2f,"
			      "\"temp\":%.2f,\"bias\":%.2f}",
			      (unsigned long long)s->ts, s->rx, s->tx,
			      s->temp, s->bias);
	} else {
		zc_buf_puts(jb, "null");
	}
	zc_buf_puts(jb, ",\"alerts\":[");
	for (size_t i = 0; i < g_nalerts; i++) {
		if (i)
			zc_buf_puts(jb, ",");
		zc_buf_puts(jb, "{\"metric\":");
		zc_buf_json_str(jb, g_alerts[i].metric);
		zc_buf_printf(jb, ",\"ts\":%llu,\"value\":%.2f}",
			      (unsigned long long)g_alerts[i].ts,
			      g_alerts[i].value);
	}
	zc_buf_puts(jb, "],\"history\":[");
	if (history > 0) {
		size_t start = (size_t)history < g_nsamples ?
			       g_nsamples - (size_t)history : 0;

		for (size_t i = start; i < g_nsamples; i++) {
			if (i > start)
				zc_buf_puts(jb, ",");
			zc_buf_printf(jb,
				      "{\"ts\":%llu,\"rx\":%.2f,\"tx\":%.2f,"
				      "\"temp\":%.2f}",
				      (unsigned long long)g_samples[i].ts,
				      g_samples[i].rx, g_samples[i].tx,
				      g_samples[i].temp);
		}
	}
	zc_buf_puts(jb, "]}");
	zc_buf_puts(jb, "\n");
	zc_uci_free(&doc);
	return 0;
}

int ops_cmd_fiber(int argc, char **argv)
{
	bool json = false;
	int history = 0;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--json"))
			json = true;
		else if (!strcmp(argv[i], "sample"))
			return ops_fiber_sample(false) == 0 ? 0 : 1;
		else if (!strcmp(argv[i], "--history") && i + 1 < argc)
			history = atoi(argv[++i]);
		else
			return 2;
	}
	if (json) {
		struct zc_buf jb;

		zc_buf_init(&jb, 4096);
		ops_fiber_json(&jb, history);
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
		return 0;
	}
	fiber_samples_load();
	fiber_alerts_load();
	if (!g_nsamples) {
		printf("no fiber samples yet\n");
		return 0;
	}
	printf("samples=%zu\n", g_nsamples);
	for (size_t i = (g_nsamples > 10 ? g_nsamples - 10 : 0);
	     i < g_nsamples; i++)
		printf("ts=%llu rx=%.2f tx=%.2f temp=%.2f bias=%.2f\n",
		       (unsigned long long)g_samples[i].ts,
		       g_samples[i].rx, g_samples[i].tx,
		       g_samples[i].temp, g_samples[i].bias);
	for (size_t i = 0; i < g_nalerts; i++)
		printf("alert metric=%s ts=%llu value=%.2f\n",
		       g_alerts[i].metric,
		       (unsigned long long)g_alerts[i].ts,
		       g_alerts[i].value);
	return 0;
}
