// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte-ops policy: automatic observation -> hardware enforcement loop.
 *
 * zte-audit classifies traffic (L7 rules, SNI/domain matching) and tracks
 * network admission, but it is observation-only by design.  sqm-npu-policy
 * can enforce per-MAC policy (time windows, apps, quota, low/block/queue)
 * from UCI mac_policy sections.  This module closes the loop:
 *
 *   - admission "unknown"/"denied" clients -> quarantine mac_policy (low)
 *     until the device is authorized in the audit policy;
 *   - audit rule hit on a client MAC -> temporary mac_policy (low/block)
 *     with a TTL, then automatic withdrawal;
 *   - monthly per-client quota exceeded (from the hardware usage ledger)
 *     -> mac_policy (low).
 *
 * Generated sections are named zops_* so they never collide with operator
 * sections; every change is applied through the normal sqm-npu path
 * (uci commit + sqm-npu-ctl sync-mac-policy --force).
 */
#include "ops_common.h"

/* libubox blobmsg_for_each_attr() itself trips -Wsign-compare. */
#pragma GCC diagnostic ignored "-Wsign-compare"

#include <libubox/blobmsg.h>
#include <libubus.h>

#define OPS_AUTO_MAX		48U
#define OPS_UBUS_MAX_CLIENTS	64U
#define OPS_UBUS_MAX_RULES	32U
#define OPS_RULE_BASE_MAX	32U
#define OPS_UCI_CMDS_MAX	((OPS_AUTO_MAX * 12U) + 64U)
#define OPS_COMMIT_LAST_FILE	OPS_RUN_DIR "/commit-last.tsv"
#define OPS_SYNC_PENDING_FILE	OPS_RUN_DIR "/sync-pending"
#define OPS_COMMIT_MIN_SEC	300U
#define OPS_COMMIT_MAX_SEC	3600U

struct auto_ent {
	char     kind;		/* q quarantine, r rule, m quota */
	char     mac[18];
	char     sec[40];
	uint64_t until;		/* 0 = no expiry */
	char     ref[64];
};

struct adm_row {
	char mac[18];
	char state[24];
};

struct rule_row {
	char     id[32];
	unsigned int hits;
	bool     whitelist;
	bool     enabled;
	bool     valid;
	char     last_mac[18];
};

struct ubus_fetch {
	void  *out;
	size_t cap;
	size_t n;
};

static struct auto_ent g_auto[OPS_AUTO_MAX];
static size_t g_nauto;

/* Flash-wear guard: uci commit writes the SPI-NAND overlay, so the daemon
 * coalesces commits and keeps the last commit timestamp on tmpfs only. */
static uint64_t commit_last_read(void)
{
	FILE *f = fopen(OPS_COMMIT_LAST_FILE, "r");
	unsigned long long ts = 0;

	if (!f)
		return 0;
	if (fscanf(f, "%llu", &ts) != 1)
		ts = 0;
	fclose(f);
	return (uint64_t)ts;
}

static void commit_last_write(uint64_t ts)
{
	char buf[32];

	snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)ts);
	(void)ops_write_file(OPS_COMMIT_LAST_FILE, buf, strlen(buf), false);
}

/* Apply zops_* UCI sections to the NPU.  A non-zero return means the desired
 * state is NOT effective and must be retried on the next tick. */
static int sync_mac_policy(void)
{
	char *av[] = { OPS_SQM_CTL, "sync-mac-policy", "--force", NULL };
	struct zc_buf cap;
	int rc;

	if (access(OPS_SQM_CTL, X_OK) != 0) {
		syslog(LOG_WARNING, "policy: sqm-npu-ctl unavailable");
		return -1;
	}
	memset(&cap, 0, sizeof(cap));
	rc = zc_exec_capture(av, &cap);
	zc_buf_free(&cap);
	if (rc != 0)
		syslog(LOG_WARNING, "policy: sync-mac-policy failed");
	return rc;
}

static void auto_load(void)
{
	FILE *f = fopen(OPS_AUTO_FILE, "r");
	char line[192];

	g_nauto = 0;
	if (!f)
		return;
	while (g_nauto < OPS_AUTO_MAX && fgets(line, sizeof(line), f)) {
		char kind = 0, mac[18], sec[40], ref[64] = "";
		unsigned long long until = 0;
		int nf;

		/* An anonymous UCI section has an empty ref; tolerate a missing
		 * fifth column and always keep the first four. */
		nf = sscanf(line, "%c %17s %39s %llu %63s", &kind, mac, sec,
			    &until, ref);
		if (nf < 4)
			continue;
		g_auto[g_nauto].kind = kind;
		snprintf(g_auto[g_nauto].mac, sizeof(g_auto[g_nauto].mac), "%s", mac);
		snprintf(g_auto[g_nauto].sec, sizeof(g_auto[g_nauto].sec), "%s", sec);
		g_auto[g_nauto].until = until;
		snprintf(g_auto[g_nauto].ref, sizeof(g_auto[g_nauto].ref), "%s", ref);
		g_nauto++;
	}
	fclose(f);
}

static void auto_save(void)
{
	struct zc_buf b;

	zc_buf_init(&b, 512);
	for (size_t i = 0; i < g_nauto; i++) {
		zc_buf_printf(&b, "%c %s %s %llu", g_auto[i].kind,
			      g_auto[i].mac, g_auto[i].sec,
			      (unsigned long long)g_auto[i].until);
		if (g_auto[i].ref[0])
			zc_buf_printf(&b, " %s", g_auto[i].ref);
		zc_buf_puts(&b, "\n");
	}
	if (!b.oom && b.data)
		(void)ops_write_file(OPS_AUTO_FILE, b.data, b.len, false);
	zc_buf_free(&b);
}

static struct auto_ent *auto_find_sec(const char *sec)
{
	for (size_t i = 0; i < g_nauto; i++)
		if (!strcmp(g_auto[i].sec, sec))
			return &g_auto[i];
	return NULL;
}

/* --- ubus readers ------------------------------------------------------ */

static const struct blobmsg_policy adm_reply_policy[] = {
	{ .name = "clients", .type = BLOBMSG_TYPE_ARRAY },
};

static const struct blobmsg_policy adm_client_policy[] = {
	{ .name = "mac", .type = BLOBMSG_TYPE_STRING },
	{ .name = "state", .type = BLOBMSG_TYPE_STRING },
};

static void adm_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct ubus_fetch *f = req->priv;
	struct blob_attr *tb[1] = { 0 }, *cur;
	int rem;

	(void)type;
	if (!msg || !f)
		return;
	blobmsg_parse(adm_reply_policy, 1, tb, blob_data(msg), blob_len(msg));
	if (!tb[0])
		return;
	blobmsg_for_each_attr(cur, tb[0], rem) {
		struct blob_attr *ctb[2] = { 0 };
		struct adm_row *rows = f->out;

		if (f->n >= f->cap || blobmsg_type(cur) != BLOBMSG_TYPE_TABLE)
			continue;
		blobmsg_parse(adm_client_policy, 2, ctb,
			      blobmsg_data(cur), blobmsg_data_len(cur));
		if (!ctb[0] || !ctb[1])
			continue;
		rows[f->n].state[0] = '\0';
		snprintf(rows[f->n].mac, sizeof(rows[f->n].mac), "%s",
			 blobmsg_get_string(ctb[0]));
		snprintf(rows[f->n].state, sizeof(rows[f->n].state), "%s",
			 blobmsg_get_string(ctb[1]));
		if (rows[f->n].mac[0])
			f->n++;
	}
}

static int fetch_admission(struct adm_row *rows, size_t cap, size_t *n)
{
	struct ubus_context *ctx;
	struct ubus_fetch f = { .out = rows, .cap = cap, .n = 0 };
	uint32_t id = 0;
	int rc;

	*n = 0;
	ctx = ubus_connect(NULL);
	if (!ctx)
		return -1;
	if (ubus_lookup_id(ctx, "zte.audit", &id) != 0) {
		ubus_free(ctx);
		return -1;
	}
	rc = ubus_invoke(ctx, id, "admission", NULL, adm_cb, &f, 1000);
	ubus_free(ctx);
	if (rc != UBUS_STATUS_OK)
		return -1;
	*n = f.n;
	return 0;
}

static const struct blobmsg_policy rules_reply_policy[] = {
	{ .name = "rules", .type = BLOBMSG_TYPE_ARRAY },
};

static const struct blobmsg_policy rules_rule_policy[] = {
	{ .name = "id", .type = BLOBMSG_TYPE_STRING },
	{ .name = "hits", .type = BLOBMSG_TYPE_INT64 },
	{ .name = "whitelist", .type = BLOBMSG_TYPE_INT8 },
	{ .name = "enabled", .type = BLOBMSG_TYPE_INT8 },
	{ .name = "valid", .type = BLOBMSG_TYPE_INT8 },
	{ .name = "last_mac", .type = BLOBMSG_TYPE_STRING },
};

static void rules_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct ubus_fetch *f = req->priv;
	struct blob_attr *tb[1] = { 0 }, *cur;
	int rem;

	(void)type;
	if (!msg || !f)
		return;
	blobmsg_parse(rules_reply_policy, 1, tb, blob_data(msg), blob_len(msg));
	if (!tb[0])
		return;
	blobmsg_for_each_attr(cur, tb[0], rem) {
		struct blob_attr *rtb[6] = { 0 };
		struct rule_row *rows = f->out;
		struct rule_row *r;

		if (f->n >= f->cap || blobmsg_type(cur) != BLOBMSG_TYPE_TABLE)
			continue;
		blobmsg_parse(rules_rule_policy, 6, rtb,
			      blobmsg_data(cur), blobmsg_data_len(cur));
		if (!rtb[0])
			continue;
		r = &rows[f->n];
		memset(r, 0, sizeof(*r));
		snprintf(r->id, sizeof(r->id), "%s", blobmsg_get_string(rtb[0]));
		r->hits = rtb[1] ? (unsigned int)blobmsg_get_u64(rtb[1]) : 0U;
		r->whitelist = rtb[2] && blobmsg_get_u8(rtb[2]);
		r->enabled = rtb[3] ? blobmsg_get_u8(rtb[3]) != 0 : true;
		r->valid = rtb[4] ? blobmsg_get_u8(rtb[4]) != 0 : true;
		if (rtb[5])
			snprintf(r->last_mac, sizeof(r->last_mac), "%s",
				 blobmsg_get_string(rtb[5]));
		f->n++;
	}
}

static int fetch_rules(struct rule_row *rows, size_t cap, size_t *n)
{
	struct ubus_context *ctx;
	struct ubus_fetch f = { .out = rows, .cap = cap, .n = 0 };
	uint32_t id = 0;
	int rc;

	*n = 0;
	ctx = ubus_connect(NULL);
	if (!ctx)
		return -1;
	if (ubus_lookup_id(ctx, "zte.audit", &id) != 0) {
		ubus_free(ctx);
		return -1;
	}
	rc = ubus_invoke(ctx, id, "rules", NULL, rules_cb, &f, 1000);
	ubus_free(ctx);
	if (rc != UBUS_STATUS_OK)
		return -1;
	*n = f.n;
	return 0;
}

/* --- rule hit baseline (to detect new hits only) ----------------------- */

static void rule_base_load(char ids[][32], unsigned int *hits, size_t *n)
{
	FILE *f = fopen(OPS_RULE_BASE_FILE, "r");
	char line[96];

	*n = 0;
	if (!f)
		return;
	while (*n < OPS_RULE_BASE_MAX && fgets(line, sizeof(line), f)) {
		char id[32];
		unsigned int h = 0;

		if (sscanf(line, "%31s %u", id, &h) != 2)
			continue;
		snprintf(ids[*n], 32, "%s", id);
		hits[*n] = h;
		(*n)++;
	}
	fclose(f);
}

static unsigned int rule_base_get(const char ids[][32], const unsigned int *hits,
				  size_t n, const char *id, bool *found)
{
	*found = false;
	for (size_t i = 0; i < n; i++) {
		if (!strcmp(ids[i], id)) {
			*found = true;
			return hits[i];
		}
	}
	return 0;
}

static void rule_base_save(const struct rule_row *rows, size_t n)
{
	struct zc_buf b;

	zc_buf_init(&b, 256);
	for (size_t i = 0; i < n; i++) {
		char id[32];
		size_t k;

		snprintf(id, sizeof(id), "%s", rows[i].id);
		for (k = 0; id[k]; k++)
			if (isspace((unsigned char)id[k]))
				id[k] = '_';
		if (!id[0])
			continue;
		zc_buf_printf(&b, "%s %u\n", id, rows[i].hits);
	}
	if (!b.oom && b.data)
		(void)ops_write_file(OPS_RULE_BASE_FILE, b.data, b.len, false);
	zc_buf_free(&b);
}

/* --- helpers ----------------------------------------------------------- */

static void mac_compact(const char *mac, char out[13])
{
	size_t o = 0;

	for (const char *p = mac; *p && o < 12; p++) {
		if (isxdigit((unsigned char)*p))
			out[o++] = (char)tolower((unsigned char)*p);
	}
	out[o] = '\0';
}

static uint32_t fnv1a_str(const char *s)
{
	uint32_t h = 2166136261U;

	for (; *s; s++) {
		h ^= (unsigned char)*s;
		h *= 16777619U;
	}
	return h;
}

static bool mac_sane(const char *mac)
{
	if (!mac || strlen(mac) != 17U)
		return false;
	for (size_t i = 0; i < 17U; i++) {
		if (i == 2U || i == 5U || i == 8U || i == 11U || i == 14U) {
			if (mac[i] != ':')
				return false;
		} else if (!isxdigit((unsigned char)mac[i])) {
			return false;
		}
	}
	return true;
}

struct want_ent {
	char     kind;
	char     mac[18];
	char     sec[40];
	uint64_t until;
	char     ref[64];
};

int ops_cmd_policy_tick(int argc, char **argv)
{
	struct zc_uci_doc cfg;
	const struct zc_uci_sec *ps;
	struct want_ent *wants;
	size_t nw = 0;
	bool enabled, quarantine, rule_enforce;
	char rule_action[8] = "low";
	unsigned int q_up = 256, q_dn = 1024;
	unsigned int r_up = 128, r_dn = 512, r_ttl = 600;
	uint64_t now = ops_now();
	bool json = false;
	bool applied = true;
	bool sync_pending = false;
	unsigned int commit_min = OPS_COMMIT_MIN_SEC;
	const char *err = NULL;
	int changes = 0;

	if (ops_ensure_dir() != 0)
		return -1;
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--json"))
			json = true;

	memset(&cfg, 0, sizeof(cfg));
	if (zc_uci_load(OPS_CFG_PATH, &cfg) != 0)
		return -1;
	ps = ops_sec_first(&cfg, "policy");
	enabled = ps ? zc_uci_get_bool(ps, "enabled", false) : false;
	quarantine = ps ? zc_uci_get_bool(ps, "quarantine", true) : false;
	rule_enforce = ps ? zc_uci_get_bool(ps, "rule_enforce", true) : false;
	q_up = ps ? zc_uci_get_u32(ps, "quarantine_up_kbps", 256) : 256;
	q_dn = ps ? zc_uci_get_u32(ps, "quarantine_down_kbps", 1024) : 1024;
	r_up = ps ? zc_uci_get_u32(ps, "rule_up_kbps", 128) : 128;
	r_dn = ps ? zc_uci_get_u32(ps, "rule_down_kbps", 512) : 512;
	r_ttl = ps ? zc_uci_get_u32(ps, "rule_ttl_sec", 600) : 600;
	commit_min = ps ? zc_uci_get_u32(ps, "commit_min_sec",
					 OPS_COMMIT_MIN_SEC)
		      : OPS_COMMIT_MIN_SEC;
	if (commit_min < 60U)
		commit_min = 60U;
	if (commit_min > OPS_COMMIT_MAX_SEC)
		commit_min = OPS_COMMIT_MAX_SEC;
	if (ps)
		snprintf(rule_action, sizeof(rule_action), "%s",
			 zc_uci_get(ps, "rule_action", "low"));
	if (strcmp(rule_action, "block") != 0)
		snprintf(rule_action, sizeof(rule_action), "low");
	if (q_up < 64U)
		q_up = 64U;
	if (q_dn < 64U)
		q_dn = 64U;
	if (r_up < 64U)
		r_up = 64U;
	if (r_dn < 64U)
		r_dn = 64U;
	if (r_ttl < 30U)
		r_ttl = 30U;

	wants = calloc(OPS_AUTO_MAX, sizeof(*wants));
	if (!wants) {
		zc_uci_free(&cfg);
		return -1;
	}

	auto_load();

	/* Retry a previously failed NPU sync before touching UCI again. */
	if (access(OPS_SYNC_PENDING_FILE, F_OK) == 0) {
		if (sync_mac_policy() == 0) {
			(void)unlink(OPS_SYNC_PENDING_FILE);
		} else {
			sync_pending = true;
			applied = false;
			err = "sync-mac-policy failed";
		}
	}

	bool adm_ok = false, rules_ok = false;

	if (enabled) {
		/* 1. admission quarantine */
		if (quarantine) {
			struct adm_row *adm = calloc(OPS_UBUS_MAX_CLIENTS, sizeof(*adm));
			size_t nadm = 0;

			if (adm && fetch_admission(adm, OPS_UBUS_MAX_CLIENTS, &nadm) == 0) {
				adm_ok = true;
				for (size_t i = 0; i < nadm && nw < OPS_AUTO_MAX; i++) {
					char hex[13];
					struct want_ent *w;

					if (!mac_sane(adm[i].mac))
						continue;
					if (!strcmp(adm[i].state, "authorized"))
						continue;
					mac_compact(adm[i].mac, hex);
					w = &wants[nw++];
					memset(w, 0, sizeof(*w));
					w->kind = 'q';
					snprintf(w->mac, sizeof(w->mac), "%s", adm[i].mac);
					snprintf(w->sec, sizeof(w->sec), "zops_q_%s", hex);
					snprintf(w->ref, sizeof(w->ref), "admission:%s",
						 adm[i].state);
				}
			}
			free(adm);
		}
		/* 2. audit rule hit -> temporary enforcement.
		 * Always refresh the hit baseline, even when enforcement is
		 * switched off, so toggling it on does not replay old hits. */
		{
			struct rule_row *rr = calloc(OPS_UBUS_MAX_RULES, sizeof(*rr));
			size_t nrr = 0;

			if (rr && fetch_rules(rr, OPS_UBUS_MAX_RULES, &nrr) == 0) {
				char ids[OPS_RULE_BASE_MAX][32];
				unsigned int hits[OPS_RULE_BASE_MAX];
				size_t nb = 0;
				bool have_base;

				rules_ok = true;
				rule_base_load(ids, hits, &nb);
				have_base = (nb > 0U);
				for (size_t i = 0; i < nrr && nw < OPS_AUTO_MAX; i++) {
					char id[32], hex[13];
					bool found = false;
					unsigned int base;
					struct want_ent *w;

					if (!rule_enforce)
						break;
					if (!rr[i].enabled || !rr[i].valid ||
					    rr[i].whitelist)
						continue;
					if (!mac_sane(rr[i].last_mac))
						continue;
					snprintf(id, sizeof(id), "%s", rr[i].id);
					for (size_t k = 0; id[k]; k++)
						if (isspace((unsigned char)id[k]))
							id[k] = '_';
					if (!id[0])
						continue;
					/* First tick after a start/enable: only record the
					 * baseline, never enforce hits from before. */
					if (!have_base)
						continue;
					base = rule_base_get(ids, hits, nb, id, &found);
					if (rr[i].hits <= base &&
					    !(rr[i].hits > 0U && !found))
						continue;
					mac_compact(rr[i].last_mac, hex);
					w = &wants[nw++];
					memset(w, 0, sizeof(*w));
					w->kind = 'r';
					snprintf(w->mac, sizeof(w->mac), "%s",
						 rr[i].last_mac);
					snprintf(w->sec, sizeof(w->sec), "zops_r_%08x",
						 fnv1a_str(rr[i].id) ^ fnv1a_str(hex));
					w->until = now + r_ttl;
					snprintf(w->ref, sizeof(w->ref), "%s", id);
				}
				rule_base_save(rr, nrr);
			}
			free(rr);
		}
		/* 3. monthly quota enforcement from the usage ledger */
		if (nw < OPS_AUTO_MAX) {
			for (const struct zc_uci_sec *s = cfg.secs; s; s = s->next) {
				const char *mac;
				uint32_t mb;
				uint64_t rx = 0, tx = 0;

				if (!s->type || strcmp(s->type, "quota") ||
				    !zc_uci_get_bool(s, "enabled", false))
					continue;
				if (nw >= OPS_AUTO_MAX)
					break;
				mac = zc_uci_get(s, "mac", "");
				mb = zc_uci_get_u32(s, "monthly_mb", 0U);
				if (!mb || !mac_sane(mac))
					continue;
				(void)ops_usage_month_bytes(mac, &rx, &tx);
				if (rx + tx < (uint64_t)mb * 1048576ULL)
					continue;
				char hex[13];
				struct want_ent *w;

				mac_compact(mac, hex);
				w = &wants[nw++];
				memset(w, 0, sizeof(*w));
				w->kind = 'm';
				snprintf(w->mac, sizeof(w->mac), "%s", mac);
				snprintf(w->sec, sizeof(w->sec), "zops_m_%s", hex);
				snprintf(w->ref, sizeof(w->ref), "%s",
					 (s->name && s->name[0]) ? s->name
								 : "quota");
			}
		}
	}

	/* 4. reconcile UCI sections with the desired set */
	{
		static char cmd_buf[OPS_UCI_CMDS_MAX][160];
		static const char *cmds[OPS_UCI_CMDS_MAX + 1];
		size_t ncmds = 0;
		struct zc_uci_doc sqmdoc;
		bool sqm_ok;

		memset(&sqmdoc, 0, sizeof(sqmdoc));
		sqm_ok = (zc_uci_load(OPS_SQM_PATH, &sqmdoc) == 0);

		/* Sections left behind by an earlier process (the tmpfs state is
		 * lost on reboot) are reconciled from SQM itself so zops_* entries
		 * never outlive their TTL or quarantine period. */
		if (sqm_ok) {
			for (const struct zc_uci_sec *s = sqmdoc.secs; s;
			     s = s->next) {
				bool used = false;

				if (s->type && strcmp(s->type, "mac_policy") != 0)
					continue;
				if (!s->name || strncmp(s->name, "zops_", 5U) != 0)
					continue;
				for (size_t w = 0; w < nw; w++)
					if (!strcmp(wants[w].sec, s->name)) {
						used = true;
						break;
					}
				if (!used)
					for (size_t i = 0; i < g_nauto; i++)
						if (!strcmp(g_auto[i].sec, s->name)) {
							used = true;
							break;
						}
				if (used)
					continue;
				if (!strncmp(s->name, "zops_q_", 7U) && enabled &&
				    quarantine && !adm_ok)
					continue;
				if (!strncmp(s->name, "zops_r_", 7U) && enabled &&
				    rule_enforce && !rules_ok)
					continue;
				if (ncmds < OPS_UCI_CMDS_MAX) {
					snprintf(cmd_buf[ncmds], sizeof(cmd_buf[0]),
						 "delete sqm-npu.%s", s->name);
					cmds[ncmds] = cmd_buf[ncmds];
					ncmds++;
				}
				changes++;
			}
		}

		/* remove stale or expired entries */
		for (size_t i = 0; i < g_nauto; ) {
			struct auto_ent *e = &g_auto[i];
			bool keep = false;

			for (size_t w = 0; w < nw; w++) {
				if (!strcmp(wants[w].sec, e->sec)) {
					keep = true;
					break;
				}
			}
			/* Rule-driven entries live until their TTL expires; they
			 * are not recomputed on every tick. */
			if (e->kind == 'r' && e->until > now)
				keep = true;
			/* If the audit ubus is temporarily unreachable, do not
			 * tear down quarantine entries (fail closed). */
			if (e->kind == 'q' && quarantine && !adm_ok)
				keep = true;
			if (e->kind == 'r' && !rules_ok && e->until > now)
				keep = true;
			if (e->kind == 'r' && e->until && now >= e->until)
				keep = false;
			if (!enabled)
				keep = false;
			if (keep) {
				i++;
				continue;
			}
			if (ncmds < OPS_UCI_CMDS_MAX) {
				snprintf(cmd_buf[ncmds], sizeof(cmd_buf[0]),
					 "delete sqm-npu.%s", e->sec);
				cmds[ncmds] = cmd_buf[ncmds];
				ncmds++;
			}
			memmove(&g_auto[i], &g_auto[i + 1],
				(g_nauto - i - 1) * sizeof(g_auto[0]));
			g_nauto--;
			changes++;
		}

		/* add new entries, and reconcile parameter changes on existing
		 * ones so tuning q_up/q_dn/r_up/r_dn never leaves stale UCI. */
		for (size_t w = 0; w < nw; w++) {
			struct want_ent *wn = &wants[w];
			struct auto_ent *e = auto_find_sec(wn->sec);
			bool is_new = (e == NULL);
			const struct zc_uci_sec *cur = NULL;
			const char *mode = "low";
			unsigned int up = q_up, dn = q_dn;

			if (wn->kind == 'r') {
				mode = rule_action;
				up = r_up;
				dn = r_dn;
			} else if (wn->kind == 'm') {
				up = r_up;
				dn = r_dn;
			}
			if (is_new) {
				if (g_nauto >= OPS_AUTO_MAX)
					continue;
				e = &g_auto[g_nauto++];
				memset(e, 0, sizeof(*e));
				e->kind = wn->kind;
				snprintf(e->mac, sizeof(e->mac), "%s", wn->mac);
				snprintf(e->sec, sizeof(e->sec), "%s", wn->sec);
				snprintf(e->ref, sizeof(e->ref), "%s", wn->ref);
			} else {
				if (wn->kind == 'r' && wn->until > e->until)
					e->until = wn->until;
				if (sqm_ok)
					cur = ops_sec_named(&sqmdoc, "mac_policy",
							    wn->sec);
				if (cur) {
					const char *cm = zc_uci_get(cur, "mode", "");
					unsigned int cu = zc_uci_get_u32(cur,
								"up_kbps", 0U);
					unsigned int cd = zc_uci_get_u32(cur,
								"down_kbps", 0U);

					if (!strcmp(cm, mode) &&
					    (!strcmp(mode, "block") ||
					     (cu == up && cd == dn)))
						continue;
				}
			}

#define UCI_ADD(fmt, ...) do { \
	if (ncmds < OPS_UCI_CMDS_MAX) { \
		snprintf(cmd_buf[ncmds], sizeof(cmd_buf[0]), fmt, \
			 ##__VA_ARGS__); \
		cmds[ncmds] = cmd_buf[ncmds]; \
		ncmds++; \
	} \
} while (0)

			UCI_ADD("set sqm-npu.%s=mac_policy", wn->sec);
			UCI_ADD("set sqm-npu.%s.enabled=1", wn->sec);
			UCI_ADD("set sqm-npu.%s.name=zops-%c", wn->sec, wn->kind);
			UCI_ADD("set sqm-npu.%s.mac=%s", wn->sec, wn->mac);
			UCI_ADD("set sqm-npu.%s.mode=%s", wn->sec, mode);
			if (strcmp(mode, "block") != 0) {
				UCI_ADD("set sqm-npu.%s.up_kbps=%u", wn->sec, up);
				UCI_ADD("set sqm-npu.%s.down_kbps=%u", wn->sec, dn);
			}
			UCI_ADD("set sqm-npu.%s.weekdays=all", wn->sec);
			UCI_ADD("set sqm-npu.%s.start_time=00:00", wn->sec);
			UCI_ADD("set sqm-npu.%s.end_time=24:00", wn->sec);
#undef UCI_ADD
			changes++;
		}

		if (ncmds > 0 && sync_pending) {
			/* Do not churn UCI while the NPU sync is still broken. */
			applied = false;
			err = "sync-mac-policy failed";
			auto_load();
			changes = 0;
		} else if (ncmds > 0) {
			uint64_t last = commit_last_read();

			if (last && now < last + commit_min) {
				/* Coalesce flash writes: defer this change to a
				 * later tick instead of committing every 20s. */
				applied = false;
				err = "uci commit deferred (flash wear limit)";
				auto_load();
				changes = 0;
			} else {
				if (ncmds < OPS_UCI_CMDS_MAX) {
					snprintf(cmd_buf[ncmds],
						 sizeof(cmd_buf[0]),
						 "commit sqm-npu");
					cmds[ncmds] = cmd_buf[ncmds];
					ncmds++;
				}
				if (zc_uci_run_batch(cmds, ncmds) != 0) {
					applied = false;
					err = "uci batch failed";
					syslog(LOG_WARNING,
					       "policy: uci batch failed");
					auto_load();
					changes = 0;
				} else {
					commit_last_write(now);
					/* auto.tsv records UCI reconciliation
					 * state, not NPU effectiveness. */
					auto_save();
					if (sync_mac_policy() != 0) {
						applied = false;
						err = "sync-mac-policy failed";
						sync_pending = true;
						(void)ops_write_file(
							OPS_SYNC_PENDING_FILE,
							"1", 1, false);
					}
				}
			}
		}
		zc_uci_free(&sqmdoc);
	}

	if (changes)
		syslog(LOG_NOTICE, "policy: reconciled %d mac_policy change(s)", changes);

	if (json) {
		struct zc_buf jb;

		zc_buf_init(&jb, 1024);
		zc_buf_printf(&jb,
			      "{\"ok\":%s,\"enabled\":%s,\"changes\":%d,"
			      "\"pending_sync\":%s,\"entries\":[",
			      applied ? "true" : "false",
			      enabled ? "true" : "false", changes,
			      sync_pending ? "true" : "false");
		for (size_t i = 0; i < g_nauto; i++) {
			if (i)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb,
				      "{\"kind\":\"%c\",\"mac\":\"%s\","
				      "\"section\":\"%s\",\"until\":%llu,"
				      "\"ref\":",
				      g_auto[i].kind, g_auto[i].mac,
				      g_auto[i].sec,
				      (unsigned long long)g_auto[i].until);
			zc_buf_json_str(&jb, g_auto[i].ref);
			zc_buf_puts(&jb, "}");
		}
		if (err) {
			zc_buf_puts(&jb, "],\"error\":");
			zc_buf_json_str(&jb, err);
			zc_buf_puts(&jb, "}\n");
		} else {
			zc_buf_puts(&jb, "]}\n");
		}
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
	} else if (argc > 1) {
		printf("enabled=%d changes=%d entries=%zu\n", enabled, changes,
		       g_nauto);
	}

	if (!applied) {
		if (!json)
			fprintf(stderr, "zte-ops: %s\n", err ? err : "policy not applied");
		free(wants);
		zc_uci_free(&cfg);
		return 1;
	}

	free(wants);
	zc_uci_free(&cfg);
	return 0;
}

static int ops_policy_status(bool json)
{
	struct zc_uci_doc cfg;
	bool enabled = false;

	memset(&cfg, 0, sizeof(cfg));
	if (zc_uci_load(OPS_CFG_PATH, &cfg) == 0) {
		const struct zc_uci_sec *ps = ops_sec_first(&cfg, "policy");

		enabled = ps ? zc_uci_get_bool(ps, "enabled", false) : false;
	}
	auto_load();
	if (json) {
		struct zc_buf jb;

		zc_buf_init(&jb, 1024);
		zc_buf_printf(&jb, "{\"ok\":true,\"enabled\":%s,\"entries\":[",
			      enabled ? "true" : "false");
		for (size_t i = 0; i < g_nauto; i++) {
			if (i)
				zc_buf_puts(&jb, ",");
			zc_buf_printf(&jb,
				      "{\"kind\":\"%c\",\"mac\":\"%s\","
				      "\"section\":\"%s\",\"until\":%llu,"
				      "\"ref\":",
				      g_auto[i].kind, g_auto[i].mac,
				      g_auto[i].sec,
				      (unsigned long long)g_auto[i].until);
			zc_buf_json_str(&jb, g_auto[i].ref);
			zc_buf_puts(&jb, "}");
		}
		zc_buf_puts(&jb, "]}\n");
		if (!jb.oom && jb.data)
			fputs(jb.data, stdout);
		zc_buf_free(&jb);
	} else {
		printf("enabled=%d entries=%zu\n", enabled, g_nauto);
		for (size_t i = 0; i < g_nauto; i++)
			printf("kind=%c mac=%s section=%s until=%llu ref=%s\n",
			       g_auto[i].kind, g_auto[i].mac, g_auto[i].sec,
			       (unsigned long long)g_auto[i].until, g_auto[i].ref);
	}
	zc_uci_free(&cfg);
	return 0;
}

int ops_cmd_policy(int argc, char **argv)
{
	bool json = false;

	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--json"))
			json = true;
	if (argc >= 2 && !strcmp(argv[1], "tick"))
		return ops_cmd_policy_tick(argc - 1, argv + 1);
	return ops_policy_status(json);
}
