// SPDX-License-Identifier: GPL-2.0-only
#include "sqm_ctl_internal.h"

/*
 * Configuration change history / operation audit for sqm-npu-policy.
 *
 * The canonical UCI file (/etc/config/sqm-npu) is snapshotted before every
 * recorded change under /etc/sqm-npu/config-history so the operator can roll
 * a bad weight/rate/limit change back to the exact previous configuration.
 * A compact JSON-lines index carries the action, timestamp and option-level
 * diff for the LuCI audit panel.
 */

#define SQM_AUDIT_DIR_PATH	"/etc/sqm-npu/config-history"
#define SQM_AUDIT_INDEX_PATH	"/etc/sqm-npu/config-history/index.jsonl"
#define SQM_AUDIT_LATEST_PATH	"/etc/sqm-npu/config-history/latest.cfg"
#define SQM_AUDIT_MAX_ENTRIES	60U
#define SQM_AUDIT_MAX_CHANGES	60U
#define SQM_AUDIT_DISPLAY_BYTES	240U

struct audit_kv {
	char   *key;
	char   *val;
};

struct audit_kv_list {
	struct audit_kv *items;
	size_t count;
	size_t cap;
};

static int audit_read_file(const char *abs, char **out, size_t *out_len)
{
	char rel[440];
	const char *path = zc_rel_path(abs, rel, sizeof(rel));
	FILE *fp;
	long sz;
	char *buf;

	if (out)
		*out = NULL;
	if (out_len)
		*out_len = 0;
	fp = fopen(path, "rb");
	if (!fp)
		return -errno;
	if (fseek(fp, 0, SEEK_END) != 0) {
		int e = errno;
		fclose(fp);
		return -e;
	}
	sz = ftell(fp);
	if (sz < 0) {
		int e = errno;
		fclose(fp);
		return -e;
	}
	if (fseek(fp, 0, SEEK_SET) != 0) {
		int e = errno;
		fclose(fp);
		return -e;
	}
	buf = malloc((size_t)sz + 1U);
	if (!buf) {
		fclose(fp);
		return -ENOMEM;
	}
	if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
		int e = ferror(fp) ? EIO : 0;
		fclose(fp);
		free(buf);
		return e ? -e : -EIO;
	}
	fclose(fp);
	buf[sz] = '\0';
	if (out)
		*out = buf;
	else
		free(buf);
	if (out_len)
		*out_len = (size_t)sz;
	return 0;
}

static int audit_write_atomic(const char *abs, const char *data, size_t len,
			      mode_t mode)
{
	char tmp_abs[420], tmp_rel[460], dst_rel[460];
	const char *tmp, *dst;
	int fd;

	snprintf(tmp_abs, sizeof(tmp_abs), "%s.tmp.%ld", abs, (long)getpid());
	tmp = zc_rel_path(tmp_abs, tmp_rel, sizeof(tmp_rel));
	dst = zc_rel_path(abs, dst_rel, sizeof(dst_rel));

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
	if (fd < 0)
		return -errno;
	(void)fchmod(fd, mode);
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, data + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			close(fd);
			(void)unlink(tmp);
			return -e;
		}
		off += (size_t)n;
	}
	if (fsync(fd) != 0) {
		int e = errno;
		close(fd);
		(void)unlink(tmp);
		return -e;
	}
	if (close(fd) != 0) {
		int e = errno;
		(void)unlink(tmp);
		return -e;
	}
	if (rename(tmp, dst) != 0) {
		int e = errno;
		(void)unlink(tmp);
		return -e;
	}
	return 0;
}

static void audit_mkdir(void)
{
	char rel[440];
	(void)mkdir(zc_rel_path(SQM_AUDIT_DIR_PATH, rel, sizeof(rel)), 0755);
}

static bool audit_id_valid(const char *id)
{
	size_t len;

	if (!id || !*id)
		return false;
	len = strlen(id);
	if (len > 48U)
		return false;
	for (size_t i = 0; i < len; i++) {
		unsigned char c = (unsigned char)id[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
		      (c >= 'A' && c <= 'Z') || c == '-' || c == '_' || c == '.'))
			return false;
	}
	return true;
}

static void audit_snapshot_path(const char *id, char *out, size_t out_sz)
{
	snprintf(out, out_sz, "%s/%s.before.cfg", SQM_AUDIT_DIR_PATH, id);
}

int sqm_audit_config_read(char **out, size_t *out_len)
{
	return audit_read_file(SQM_UCI_PATH, out, out_len);
}

int sqm_audit_config_write(const char *data, size_t len)
{
	char rel[440];
	struct stat st;
	mode_t mode = 0644;

	if (stat(zc_rel_path(SQM_UCI_PATH, rel, sizeof(rel)), &st) == 0)
		mode = st.st_mode & 0777U;
	return audit_write_atomic(SQM_UCI_PATH, data, len, mode);
}

int sqm_audit_snapshot_read(const char *id, char **out, size_t *out_len)
{
	char abs[440];

	if (!audit_id_valid(id))
		return -EINVAL;
	audit_snapshot_path(id, abs, sizeof(abs));
	return audit_read_file(abs, out, out_len);
}

static int audit_latest_write(const char *data, size_t len)
{
	return audit_write_atomic(SQM_AUDIT_LATEST_PATH, data, len, 0644);
}

int sqm_audit_ensure_baseline(void)
{
	char *cfg = NULL;
	size_t cfg_len = 0;
	int rc;

	audit_mkdir();
	rc = audit_read_file(SQM_AUDIT_LATEST_PATH, NULL, NULL);
	if (rc == 0 || rc != -ENOENT)
		return 0;
	if (sqm_audit_config_read(&cfg, &cfg_len) != 0)
		return 0;
	rc = audit_latest_write(cfg, cfg_len);
	free(cfg);
	(void)rc;
	return 0;
}

/* --- UCI flatten + diff ------------------------------------------------- */

static void kv_list_free(struct audit_kv_list *l)
{
	if (!l)
		return;
	for (size_t i = 0; i < l->count; i++) {
		free(l->items[i].key);
		free(l->items[i].val);
	}
	free(l->items);
	l->items = NULL;
	l->count = 0;
	l->cap = 0;
}

static struct audit_kv *kv_find(struct audit_kv_list *l, const char *key)
{
	for (size_t i = 0; i < l->count; i++) {
		if (strcmp(l->items[i].key, key) == 0)
			return &l->items[i];
	}
	return NULL;
}

static int kv_set(struct audit_kv_list *l, const char *key, const char *val,
		  bool append)
{
	struct audit_kv *kv = kv_find(l, key);

	if (kv) {
		if (!append)
			return 0;
		size_t olen = strlen(kv->val), vlen = strlen(val);
		char *nv = realloc(kv->val, olen + 1U + vlen + 1U);
		if (!nv)
			return -ENOMEM;
		nv[olen] = ',';
		memcpy(nv + olen + 1U, val, vlen + 1U);
		kv->val = nv;
		return 0;
	}
	if (l->count == l->cap) {
		size_t ncap = l->cap ? l->cap * 2U : 32U;
		struct audit_kv *ni = realloc(l->items, ncap * sizeof(*ni));
		if (!ni)
			return -ENOMEM;
		l->items = ni;
		l->cap = ncap;
	}
	kv = &l->items[l->count];
	kv->key = strdup(key);
	kv->val = strdup(val ? val : "");
	if (!kv->key || !kv->val) {
		free(kv->key);
		free(kv->val);
		return -ENOMEM;
	}
	l->count++;
	return 0;
}

struct audit_type_idx {
	char name[32];
	unsigned int count;
};

static int uci_collect_kv(const char *tmp_path, struct audit_kv_list *out)
{
	struct zc_uci_doc doc;
	struct audit_type_idx tidx[32];
	size_t ntidx = 0;
	int rc = 0;

	if (zc_uci_load(tmp_path, &doc) != 0)
		return -EINVAL;
	memset(tidx, 0, sizeof(tidx));
	for (const struct zc_uci_sec *sec = doc.secs; sec && rc == 0; sec = sec->next) {
		char prefix[96];
		if (sec->name && sec->name[0]) {
			snprintf(prefix, sizeof(prefix), "%s", sec->name);
		} else {
			size_t ti = 0;
			for (; ti < ntidx; ti++) {
				if (strcmp(tidx[ti].name, sec->type ? sec->type : "") == 0)
					break;
			}
			if (ti == ntidx && ntidx < 32U) {
				snprintf(tidx[ntidx].name, sizeof(tidx[ntidx].name), "%s",
					 sec->type ? sec->type : "section");
				tidx[ntidx].count = 0;
				ntidx++;
			}
			unsigned int idx = (ti < ntidx) ? tidx[ti].count++ : 0U;
			snprintf(prefix, sizeof(prefix), "@%s[%u]",
				 sec->type ? sec->type : "section", idx);
		}
		for (const struct zc_uci_opt *o = sec->opts; o && rc == 0; o = o->next) {
			char key[192];
			snprintf(key, sizeof(key), "%s.%s", prefix,
				 o->key ? o->key : "");
			rc = kv_set(out, key, o->val ? o->val : "", o->is_list);
		}
	}
	zc_uci_free(&doc);
	return rc;
}

static int audit_build_kvs(const char *before, size_t before_len,
			   const char *after, size_t after_len,
			   struct audit_kv_list *kb, struct audit_kv_list *ka)
{
	char tb_abs[128], ta_abs[128];
	int rc;

	snprintf(tb_abs, sizeof(tb_abs), "/tmp/sqm-audit-b.%ld", (long)getpid());
	snprintf(ta_abs, sizeof(ta_abs), "/tmp/sqm-audit-a.%ld", (long)getpid());
	rc = audit_write_atomic(tb_abs, before, before_len, 0600);
	if (rc != 0)
		return rc;
	rc = audit_write_atomic(ta_abs, after, after_len, 0600);
	if (rc != 0) {
		char rel[460];
		(void)unlink(zc_rel_path(tb_abs, rel, sizeof(rel)));
		return rc;
	}
	rc = uci_collect_kv(tb_abs, kb);
	if (rc == 0)
		rc = uci_collect_kv(ta_abs, ka);
	{
		char rel[460];
		(void)unlink(zc_rel_path(tb_abs, rel, sizeof(rel)));
		(void)unlink(zc_rel_path(ta_abs, rel, sizeof(rel)));
	}
	return rc;
}

static void audit_json_val(struct zc_buf *jb, const char *val)
{
	char tmp[SQM_AUDIT_DISPLAY_BYTES + 8U];
	size_t len = val ? strlen(val) : 0U;

	if (len > SQM_AUDIT_DISPLAY_BYTES) {
		size_t cut = SQM_AUDIT_DISPLAY_BYTES;
		while (cut > 0U && ((unsigned char)val[cut] & 0xC0U) == 0x80U)
			cut--;
		memcpy(tmp, val, cut);
		tmp[cut] = '\0';
		strncat(tmp, "…", sizeof(tmp) - strlen(tmp) - 1U);
	} else {
		snprintf(tmp, sizeof(tmp), "%s", val ? val : "");
	}
	zc_buf_json_str(jb, tmp);
}

static void audit_emit_change(struct zc_buf *jb, unsigned int *count,
			      bool *truncated, const char *key,
			      const char *before, const char *after)
{
	if (*count >= SQM_AUDIT_MAX_CHANGES) {
		*truncated = true;
		return;
	}
	if (*count > 0U)
		zc_buf_puts(jb, ",");
	zc_buf_puts(jb, "{\"key\":");
	zc_buf_json_str(jb, key);
	zc_buf_puts(jb, ",\"before\":");
	audit_json_val(jb, before);
	zc_buf_puts(jb, ",\"after\":");
	audit_json_val(jb, after);
	zc_buf_puts(jb, "}");
	(*count)++;
}

static void audit_append_changes(struct zc_buf *jb,
				 const struct audit_kv_list *kb,
				 const struct audit_kv_list *ka,
				 bool changed)
{
	unsigned int count = 0;
	bool truncated = false;

	zc_buf_puts(jb, ",\"changes\":[");
	if (changed) {
		for (size_t i = 0; i < ka->count; i++) {
			const struct audit_kv *old = kv_find((struct audit_kv_list *)kb,
							    ka->items[i].key);
			if (!old)
				audit_emit_change(jb, &count, &truncated,
						  ka->items[i].key, "", ka->items[i].val);
			else if (strcmp(old->val, ka->items[i].val) != 0)
				audit_emit_change(jb, &count, &truncated,
						  ka->items[i].key, old->val, ka->items[i].val);
		}
		for (size_t i = 0; i < kb->count; i++) {
			if (!kv_find((struct audit_kv_list *)ka, kb->items[i].key))
				audit_emit_change(jb, &count, &truncated,
						  kb->items[i].key, kb->items[i].val, "");
		}
	}
	zc_buf_printf(jb, "],\"changes_truncated\":%s",
		      truncated ? "true" : "false");
}

static void audit_build_args(int argc, char **argv, char *out, size_t out_sz)
{
	size_t pos = 0;

	out[0] = '\0';
	for (int i = 2; i < argc && pos + 1U < out_sz; i++) {
		const char *s = argv[i] ? argv[i] : "";
		if (i > 2 && pos + 1U < out_sz)
			out[pos++] = ' ';
		for (; *s && pos + 1U < out_sz; s++) {
			unsigned char c = (unsigned char)*s;
			out[pos++] = (c < 0x20U) ? ' ' : (char)c;
		}
	}
	out[pos] = '\0';
}

/* --- Index append / prune / query --------------------------------------- */

static int audit_extract_id(const char *line, char *out, size_t out_sz)
{
	const char *p = strstr(line, "\"id\":\"");

	if (!p)
		return -ENOENT;
	p += 6;
	const char *e = strchr(p, '"');
	if (!e || (size_t)(e - p) >= out_sz)
		return -EINVAL;
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = '\0';
	return 0;
}

static void audit_prune_index(void)
{
	char *buf = NULL;
	size_t len = 0;
	char *lines[SQM_AUDIT_MAX_ENTRIES * 4U + 32U];
	size_t n = 0;

	if (audit_read_file(SQM_AUDIT_INDEX_PATH, &buf, &len) != 0 || len == 0U) {
		free(buf);
		return;
	}
	char *p = buf;
	while (p < buf + len && n < sizeof(lines) / sizeof(lines[0])) {
		char *nl = strchr(p, '\n');
		if (nl)
			*nl = '\0';
		size_t l = strlen(p);
		while (l > 0U && (p[l - 1U] == '\r' || p[l - 1U] == ' '))
			p[--l] = '\0';
		if (l > 0U)
			lines[n++] = p;
		if (!nl)
			break;
		p = nl + 1;
	}
	if (n <= SQM_AUDIT_MAX_ENTRIES) {
		free(buf);
		return;
	}
	size_t drop = n - SQM_AUDIT_MAX_ENTRIES;
	struct zc_buf nb;
	zc_buf_init(&nb, 4096);
	for (size_t i = 0; i < drop; i++) {
		if (strstr(lines[i], "\"snapshot\":true")) {
			char id[64], snap[440];
			if (audit_extract_id(lines[i], id, sizeof(id)) == 0 &&
			    audit_id_valid(id)) {
				char rel[460];
				audit_snapshot_path(id, snap, sizeof(snap));
				(void)unlink(zc_rel_path(snap, rel, sizeof(rel)));
			}
		}
	}
	for (size_t i = drop; i < n; i++) {
		zc_buf_puts(&nb, lines[i]);
		zc_buf_puts(&nb, "\n");
	}
	if (!nb.oom && nb.data)
		(void)audit_write_atomic(SQM_AUDIT_INDEX_PATH, nb.data, nb.len, 0600);
	zc_buf_free(&nb);
	free(buf);
}

static int audit_append_entry(const char *line)
{
	char rel[460];
	const char *path = zc_rel_path(SQM_AUDIT_INDEX_PATH, rel, sizeof(rel));
	int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);

	if (fd < 0)
		return -errno;
	(void)fchmod(fd, 0600);
	size_t len = strlen(line);
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, line + off, len - off);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			int e = errno;
			close(fd);
			return -e;
		}
		off += (size_t)n;
	}
	if (write(fd, "\n", 1) != 1) {
		int e = errno;
		close(fd);
		return -e;
	}
	if (fsync(fd) != 0) {
		int e = errno;
		close(fd);
		return -e;
	}
	close(fd);
	audit_prune_index();
	return 0;
}

int sqm_audit_record(const char *action, int argc, char **argv,
		     const char *before, size_t before_len,
		     const char *after, size_t after_len, int rc)
{
	struct timespec ts;
	struct audit_kv_list kb = { 0 }, ka = { 0 };
	char id[64], detail[256], snap_abs[440];
	char *snap_data = NULL;
	size_t snap_len = 0;
	bool changed = (before_len != after_len) ||
		       (before_len > 0U && memcmp(before, after, before_len) != 0);
	bool snapshot_ok = false;
	struct zc_buf jb;
	int rc_ret = 0;

	if (!action || !*action)
		return -EINVAL;
	audit_mkdir();
	if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
		ts.tv_sec = time(NULL);
		ts.tv_nsec = 0;
	}
	unsigned long long us = (unsigned long long)ts.tv_sec * 1000000ULL +
				(unsigned long long)(ts.tv_nsec / 1000L);
	snprintf(id, sizeof(id), "%llu", us);

	if (changed) {
		audit_snapshot_path(id, snap_abs, sizeof(snap_abs));
		if (audit_write_atomic(snap_abs, before, before_len, 0600) == 0) {
			snapshot_ok = true;
			/* Keep a copy for the temporary diff parse below. */
			snap_data = malloc(before_len + 1U);
			if (snap_data) {
				memcpy(snap_data, before, before_len);
				snap_data[before_len] = '\0';
				snap_len = before_len;
			}
		}
	}

	if (changed && snap_data) {
		if (audit_build_kvs(snap_data, snap_len, after, after_len, &kb, &ka) != 0) {
			kv_list_free(&kb);
			kv_list_free(&ka);
			memset(&kb, 0, sizeof(kb));
			memset(&ka, 0, sizeof(ka));
		}
	}

	audit_build_args(argc, argv, detail, sizeof(detail));

	zc_buf_init(&jb, 1024);
	zc_buf_printf(&jb, "{\"id\":\"%s\",\"ts\":%lld,\"action\":", id,
		      (long long)ts.tv_sec);
	zc_buf_json_str(&jb, action);
	zc_buf_puts(&jb, ",\"detail\":");
	zc_buf_json_str(&jb, detail);
	zc_buf_printf(&jb, ",\"ok\":%s", rc == 0 ? "true" : "false");
	if (rc != 0)
		zc_buf_printf(&jb, ",\"rc\":%d", rc);
	zc_buf_printf(&jb, ",\"snapshot\":%s",
		      (changed && snapshot_ok) ? "true" : "false");
	audit_append_changes(&jb, &kb, &ka, changed);
	zc_buf_puts(&jb, "}");

	if (!jb.oom && jb.data) {
		rc_ret = audit_append_entry(jb.data);
		if (rc_ret == 0 && changed)
			(void)audit_latest_write(after, after_len);
	} else {
		rc_ret = -ENOMEM;
	}
	zc_buf_free(&jb);
	kv_list_free(&kb);
	kv_list_free(&ka);
	free(snap_data);
	return rc_ret;
}

static bool audit_is_explicit_operation(const char *sub)
{
	if (!sub)
		return false;
	return !strcmp(sub, "flow-limit") || !strcmp(sub, "set-weights") ||
	       !strcmp(sub, "host-limit") || !strcmp(sub, "app-limit") ||
	       !strcmp(sub, "oaf-reload") || !strcmp(sub, "oaf-install") ||
	       !strcmp(sub, "unlearn") || !strcmp(sub, "reset-stats") ||
	       !strcmp(sub, "mac-clear") || !strcmp(sub, "hist-clear") ||
	       !strcmp(sub, "whitelist-add") || !strcmp(sub, "whitelist-del");
}

int sqm_audit_after_command(const char *sub, int argc, char **argv, int rc)
{
	char *cur = NULL, *prev = NULL;
	size_t clen = 0, plen = 0;
	bool have_prev;
	bool changed;
	int ret = 0;

	if (!sub || !*sub)
		return 0;
	audit_mkdir();
	if (sqm_audit_config_read(&cur, &clen) != 0)
		return 0;
	have_prev = (audit_read_file(SQM_AUDIT_LATEST_PATH, &prev, &plen) == 0);
	if (!have_prev) {
		(void)audit_latest_write(cur, clen);
		free(cur);
		return 0;
	}
	changed = (clen != plen) || (clen > 0U && memcmp(cur, prev, clen) != 0);
	if (changed || (rc == 0 && audit_is_explicit_operation(sub)))
		ret = sqm_audit_record(sub, argc, argv, prev, plen, cur, clen, rc);
	free(cur);
	free(prev);
	return ret;
}

int cmd_history_json(int argc, char **argv)
{
	char *buf = NULL;
	size_t len = 0;
	uint32_t limit = 50U;
	char *lines[256];
	size_t n = 0;
	struct zc_buf jb;
	int rc;

	if (argc >= 3 && argv[2] && *argv[2]) {
		if (!zc_parse_u32_strict(argv[2], 1U, 100U, &limit))
			limit = 50U;
	}
	(void)sqm_audit_ensure_baseline();
	zc_buf_init(&jb, 2048);
	zc_buf_puts(&jb, "{\"available\":true,\"capacity\":60,\"entries\":[");
	rc = audit_read_file(SQM_AUDIT_INDEX_PATH, &buf, &len);
	if (rc == 0 && len > 0U) {
		char *p = buf;
		while (p < buf + len && n < sizeof(lines) / sizeof(lines[0])) {
			char *nl = strchr(p, '\n');
			if (nl)
				*nl = '\0';
			size_t l = strlen(p);
			while (l > 0U && (p[l - 1U] == '\r' || p[l - 1U] == ' '))
				p[--l] = '\0';
			if (l > 0U)
				lines[n++] = p;
			if (!nl)
				break;
			p = nl + 1;
		}
		size_t start = (n > (size_t)limit) ? (n - (size_t)limit) : 0U;
		bool first = true;
		for (size_t i = n; i > start; i--) {
			if (!first)
				zc_buf_puts(&jb, ",");
			zc_buf_puts(&jb, lines[i - 1U]);
			first = false;
		}
	}
	free(buf);
	zc_buf_puts(&jb, "]}\n");
	if (!jb.oom && jb.data)
		fputs(jb.data, stdout);
	zc_buf_free(&jb);
	return 0;
}
