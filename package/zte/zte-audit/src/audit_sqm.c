/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_sqm.c - read-only adapter/parser for sqm-npu-ctl JSON (see header)
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <json-c/json.h>

#include "audit_core.h"
#include "audit_sqm.h"

/* ---------------------------------------------------------------- helpers */

static int obj_get(json_object *o, const char *key, json_object **out)
{
	if (!o || !key || !out)
		return -1;
	return json_object_object_get_ex(o, key, out) ? 0 : -1;
}

static const char *j_str(json_object *o, const char *key, const char *def)
{
	json_object *v;
	const char *s;

	if (obj_get(o, key, &v) != 0 ||
	    json_object_get_type(v) != json_type_string)
		return def;
	s = json_object_get_string(v);
	return s ? s : def;
}

static uint64_t j_u64(json_object *o, const char *key, uint64_t def)
{
	json_object *v = NULL;
	uint64_t ret = def;

	if (obj_get(o, key, &v) != 0 || !v)
		return def;
	switch (json_object_get_type(v)) {
	case json_type_int: {
		int64_t i = json_object_get_int64(v);

		ret = i < 0 ? 0ULL : (uint64_t)i;
		break;
	}
	case json_type_double:
		ret = (uint64_t)json_object_get_double(v);
		break;
	case json_type_boolean:
		ret = json_object_get_boolean(v) ? 1ULL : 0ULL;
		break;
	case json_type_string: {
		const char *s = json_object_get_string(v);

		ret = (s && *s) ? (uint64_t)strtoull(s, NULL, 10) : 0ULL;
		break;
	}
	default:
		break;
	}
	return ret;
}

static uint32_t j_u32(json_object *o, const char *key, uint32_t def)
{
	return (uint32_t)j_u64(o, key, def);
}

static int j_bool(json_object *o, const char *key, int def)
{
	json_object *v;

	if (obj_get(o, key, &v) != 0)
		return def;
	return json_object_get_boolean(v) ? 1 : 0;
}

static void copy_s(char *dst, size_t len, const char *src)
{
	if (!dst || !len)
		return;
	if (!src) {
		dst[0] = '\0';
		return;
	}
	snprintf(dst, len, "%s", src);
}

static void app_name_add(struct zam_sqm_snapshot *s, uint16_t app_id,
			 uint16_t cat_id, const char *name, const char *cat)
{
	uint32_t i;
	const char *n = (name && *name) ? name : cat;

	if (!s || !n || !*n)
		return;
	for (i = 0; i < s->n_names; i++) {
		if (s->names[i].app_id == app_id &&
		    (app_id != 0 || s->names[i].cat_id == cat_id))
			return;
	}
	if (s->n_names >= ZAM_SQM_MAX_APP_NAMES)
		return;
	s->names[s->n_names].app_id = app_id;
	s->names[s->n_names].cat_id = cat_id;
	copy_s(s->names[s->n_names].name,
	       sizeof(s->names[s->n_names].name), n);
	copy_s(s->names[s->n_names].cat,
	       sizeof(s->names[s->n_names].cat), cat ? cat : "");
	s->n_names++;
}

const struct zam_sqm_app_name *zam_sqm_find_app(
	const struct zam_sqm_snapshot *s, uint16_t app_id, uint16_t cat_id)
{
	uint32_t i;

	if (!s)
		return NULL;
	for (i = 0; i < s->n_names; i++) {
		if (s->names[i].app_id == app_id &&
		    (app_id != 0 || s->names[i].cat_id == cat_id))
			return &s->names[i];
	}
	return NULL;
}

const struct zam_sqm_client *zam_sqm_client_by_mac(
	const struct zam_sqm_snapshot *s, const uint8_t mac[6])
{
	uint32_t i;

	if (!s || !mac)
		return NULL;
	for (i = 0; i < s->n_clients; i++)
		if (!memcmp(s->clients[i].mac, mac, 6))
			return &s->clients[i];
	return NULL;
}

/* ------------------------------------------------------------------ parse */

void zam_sqm_snapshot_init(struct zam_sqm_snapshot *s)
{
	if (!s)
		return;
	memset(s, 0, sizeof(*s));
}

int zam_sqm_parse_macsnap(const char *json, struct zam_sqm_snapshot *s)
{
	json_object *root = NULL;
	json_object *clients = NULL;
	json_object *apps = NULL;
	uint32_t i;
	int ret = -1;

	if (!json || !s)
		return -1;
	root = json_tokener_parse(json);
	if (!root)
		return -1;
	if (json_object_get_type(root) != json_type_object)
		goto out;

	/* keep the status-derived flags, reset the stats */
	s->valid = 0;
	s->n_clients = 0;
	s->n_names = 0;
	memset(s->clients, 0, sizeof(s->clients));
	memset(s->names, 0, sizeof(s->names));
	s->available = j_bool(root, "available", 0);

	if (obj_get(root, "clients", &clients) != 0 ||
	    json_object_get_type(clients) != json_type_array)
		goto out;
	if (json_object_array_length(clients) > ZAM_SQM_MAX_CLIENTS)
		goto out;

	for (i = 0; i < json_object_array_length(clients); i++) {
		json_object *c = json_object_array_get_idx(clients, i);
		struct zam_sqm_client *cl;
		const char *mac_s;
		uint32_t a;

		if (!c || json_object_get_type(c) != json_type_object)
			continue;
		mac_s = j_str(c, "mac", NULL);
		if (!mac_s || !*mac_s)
			continue;
		cl = &s->clients[s->n_clients];
		if (zam_parse_mac(mac_s, cl->mac) != 0)
			continue;
		copy_s(cl->ip, sizeof(cl->ip), j_str(c, "ip", ""));
		copy_s(cl->hostname, sizeof(cl->hostname),
		       j_str(c, "hostname", ""));
		cl->rx_bytes = j_u64(c, "rx_bytes", 0);
		cl->tx_bytes = j_u64(c, "tx_bytes", 0);
		cl->rx_pkts = j_u64(c, "rx_pkts", 0);
		cl->tx_pkts = j_u64(c, "tx_pkts", 0);
		cl->idle_sec = j_u32(c, "idle_sec", 0);
		if (obj_get(c, "apps", &apps) == 0 &&
		    json_object_get_type(apps) == json_type_array) {
			uint32_t alen = json_object_array_length(apps);

			if (alen > ZAM_SQM_APPS_PER_CLIENT)
				alen = ZAM_SQM_APPS_PER_CLIENT;
			for (a = 0; a < alen; a++) {
				json_object *ap =
					json_object_array_get_idx(apps, a);
				struct zam_sqm_app *dst;

				if (!ap ||
				    json_object_get_type(ap) != json_type_object)
					continue;
				dst = &cl->apps[cl->n_apps];
				dst->app_id = (uint16_t)j_u32(ap, "app_id", 0);
				dst->cat_id = (uint16_t)j_u32(ap, "cat_id", 0);
				dst->queue = (uint8_t)j_u32(ap, "queue", 0);
				dst->hits = j_u32(ap, "hits", 0);
				dst->active_sec = j_u32(ap, "active_sec", 0);
				dst->bytes = j_u64(ap, "bytes", 0);
				if (!dst->hits && dst->bytes)
					dst->hits = 1;
				app_name_add(s, dst->app_id, dst->cat_id,
					     j_str(ap, "app_name",
						   j_str(ap, "label", NULL)),
					     j_str(ap, "cat_name", NULL));
				cl->n_apps++;
			}
		}
		s->n_clients++;
	}
	s->valid = 1;
	ret = 0;
out:
	json_object_put(root);
	return ret;
}

int zam_sqm_parse_status(const char *json, struct zam_sqm_snapshot *s)
{
	json_object *root = NULL;
	json_object *cfg = NULL;
	int enabled = 0;
	int ret = -1;

	if (!json || !s)
		return -1;
	root = json_tokener_parse(json);
	if (!root)
		return -1;
	if (json_object_get_type(root) != json_type_object)
		goto out;
	if (obj_get(root, "config", &cfg) == 0 &&
	    json_object_get_type(cfg) == json_type_object) {
		json_object *e = NULL;

		if (obj_get(cfg, "enabled", &e) == 0)
			enabled = json_object_get_boolean(e) ||
				  (json_object_get_type(e) == json_type_int &&
				   json_object_get_int64(e) != 0);
		else
			enabled = j_bool(root, "available", 0) &&
				  !strcmp(j_str(root, "experimental_sqm", "N"),
					  "Y");
	} else {
		enabled = !strcmp(j_str(root, "experimental_sqm", "N"), "Y");
	}
	s->sqm_enabled = enabled ? 1 : 0;
	s->sqm_enabled_known = 1;
	ret = 0;
out:
	json_object_put(root);
	return ret;
}

/* ------------------------------------------------------------- exec/read */

static int read_mock_file(const char *path, char *buf, size_t len)
{
	FILE *f;
	long sz;

	f = fopen(path, "rb");
	if (!f)
		return -1;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return -1;
	}
	sz = ftell(f);
	if (sz < 0 || (size_t)sz >= len) {
		fclose(f);
		return -1;
	}
	rewind(f);
	if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
		fclose(f);
		return -1;
	}
	fclose(f);
	buf[(size_t)sz] = '\0';
	return (int)sz;
}

#define ZAM_SQM_CMD_MAX_ARGS 8

static uint64_t now_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/*
 * Run a command read-only and capture its stdout+stderr through a temporary
 * file instead of a pipe.  The pipe/poll approach lost the output of very fast
 * commands (POLLHUP before the first read, and the 52 KB "connections" JSON
 * could hit read/wait edge cases); a regular file removes all of that.
 * The temp file is created with mkstemp() (0600) in /tmp, unlinked in all
 * paths.  Timeout keeps a 2 s SIGKILL fallback.  On failure errbuf receives a
 * diagnostic ("errno=... status=... bytes=...") for the daemon's 30 s
 * rate-limited log.
 */
static int run_cmd_capture(const char *path, const char *const *args,
			   char *buf, size_t len, char *errbuf, size_t errlen)
{
	char template[] = "/tmp/zte-audit-cmd-XXXXXX";
	char *child[ZAM_SQM_CMD_MAX_ARGS + 1];
	struct stat st;
	pid_t pid;
	size_t n = 1;
	size_t used = 0;
	int fd = -1;
	int status = 0;
	int timed_out = 0;
	int saved_errno = 0;
	int ret = -1;
	uint64_t start;

	if (errbuf && errlen)
		errbuf[0] = '\0';
	if (!path || !*path || !buf || len < 2)
		return -1;
	fd = mkstemp(template);
	if (fd < 0) {
		saved_errno = errno;
		if (errbuf && errlen)
			snprintf(errbuf, errlen,
				 "mkstemp failed: errno=%d (%s)", saved_errno,
				 strerror(saved_errno));
		return -1;
	}
	(void)fchmod(fd, 0600);
	pid = fork();
	if (pid < 0) {
		saved_errno = errno;
		close(fd);
		unlink(template);
		if (errbuf && errlen)
			snprintf(errbuf, errlen, "fork failed: errno=%d (%s)",
				 saved_errno, strerror(saved_errno));
		return -1;
	}
	if (pid == 0) {
		child[0] = (char *)path;
		while (args && args[n - 1] && n < ZAM_SQM_CMD_MAX_ARGS) {
			child[n] = (char *)args[n - 1];
			n++;
		}
		child[n] = NULL;
		(void)dup2(fd, STDOUT_FILENO);
		(void)dup2(fd, STDERR_FILENO);
		close(fd);
		execv(path, child);
		_exit(127);
	}
	close(fd);
	fd = -1;
	start = now_ms();
	for (;;) {
		pid_t r = waitpid(pid, &status, WNOHANG);

		if (r == pid)
			break;
		if (r < 0) {
			saved_errno = errno;
			break;
		}
		if (start && now_ms() - start > 2000) {
			timed_out = 1;
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
			break;
		}
		usleep(10000);
	}
	/* Read whatever the child produced (also on non-zero exit: the daemon
	 * logs the beginning for diagnostics). */
	fd = open(template, O_RDONLY);
	if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0) {
		ssize_t r;

		while (used < len - 1 &&
		       (r = read(fd, buf + used, len - 1 - used)) > 0)
			used += (size_t)r;
		if (r < 0 && !used)
			saved_errno = errno;
	}
	if (fd >= 0)
		close(fd);
	unlink(template);
	buf[used] = '\0';

	if (timed_out) {
		if (errbuf && errlen)
			snprintf(errbuf, errlen,
				 "timeout after 2000ms: bytes=%zu status=0x%x",
				 used, (unsigned)status);
		return -1;
	}
	if (saved_errno && !used) {
		if (errbuf && errlen)
			snprintf(errbuf, errlen,
				 "waitpid/read failed: errno=%d (%s) bytes=%zu",
				 saved_errno, strerror(saved_errno), used);
		return -1;
	}
	if (WIFEXITED(status) && WEXITSTATUS(status) == 0 && used > 0)
		ret = (int)used;
	else if (errbuf && errlen)
		snprintf(errbuf, errlen,
			 "exec %s failed: errno=%d (%s) status=0x%x bytes=%zu",
			 path, saved_errno, strerror(saved_errno),
			 (unsigned)status, used);
	return ret;
}

int zam_sqm_read_json_args_ex(const char *mock_env, const char *cmd_env,
			      const char *default_cmd,
			      const char *const *args, char *buf, size_t len,
			      char *errbuf, size_t errlen)
{
	const char *mock = mock_env ? getenv(mock_env) : NULL;
	const char *cmd;
	int r;

	if (errbuf && errlen)
		errbuf[0] = '\0';
	if (!buf || len < 2)
		return -1;
	buf[0] = '\0';
	if (mock && *mock) {
		r = read_mock_file(mock, buf, len);
		if (r < 0 && errbuf && errlen)
			snprintf(errbuf, errlen,
				 "read mock %s failed: errno=%d (%s)", mock,
				 errno, strerror(errno));
		return r;
	}
	cmd = (cmd_env && getenv(cmd_env) && *getenv(cmd_env)) ?
		      getenv(cmd_env) : default_cmd;
	return run_cmd_capture(cmd, args, buf, len, errbuf, errlen);
}

int zam_sqm_read_json_args(const char *mock_env, const char *cmd_env,
			   const char *default_cmd, const char *const *args,
			   char *buf, size_t len)
{
	return zam_sqm_read_json_args_ex(mock_env, cmd_env, default_cmd, args,
					 buf, len, NULL, 0);
}

int zam_sqm_read_json2(const char *mock_env, const char *cmd_env,
		       const char *default_cmd, const char *arg1,
		       const char *arg2, char *buf, size_t len)
{
	const char *args[3] = { arg1, arg2, NULL };

	return zam_sqm_read_json_args(mock_env, cmd_env, default_cmd, args,
				      buf, len);
}

int zam_sqm_read_json(const char *mock_env, const char *cmd_env,
		      const char *default_cmd, const char *arg, char *buf,
		      size_t len)
{
	return zam_sqm_read_json2(mock_env, cmd_env, default_cmd, arg, NULL, buf,
				  len);
}

int zam_sqm_format_cmd(char *buf, size_t len, const char *const *args)
{
	size_t used = 0;
	size_t i;

	if (!buf || !len)
		return -1;
	buf[0] = '\0';
	for (i = 0; args && args[i]; i++) {
		int n = snprintf(buf + used, len - used, "%s%s", i ? " " : "",
				 args[i]);

		if (n < 0 || (size_t)n >= len - used)
			return -1;
		used += (size_t)n;
	}
	return 0;
}

/* ------------------------------------ per-flow bytes/pkts join (P2-2) */

static void canon_v4(uint32_t addr_be, uint8_t out[16])
{
	memset(out, 0, 16);
	out[10] = 0xff;
	out[11] = 0xff;
	memcpy(out + 12, &addr_be, 4);	/* network order bytes */
}

/*
 * Canonicalise an address string for the flow join.  IPv4 becomes a
 * v4-mapped IPv6 address (::ffff:a.b.c.d); a real IPv6 address is copied
 * verbatim (a "::ffff:a.b.c.d" string therefore matches the IPv4 form).
 */
static int canon_addr(const char *str, uint8_t fam_hint, uint8_t out[16],
		      uint8_t *family)
{
	struct in_addr a4;
	struct in6_addr a6;

	if (!str || !*str)
		return -1;
	if (fam_hint != 6 && inet_pton(AF_INET, str, &a4) == 1) {
		canon_v4(a4.s_addr, out);
		*family = 4;
		return 0;
	}
	if (inet_pton(AF_INET6, str, &a6) == 1) {
		memcpy(out, a6.s6_addr, 16);
		*family = 6;
		return 0;
	}
	if (inet_pton(AF_INET, str, &a4) == 1) {
		canon_v4(a4.s_addr, out);
		*family = 4;
		return 0;
	}
	return -1;
}

static int canon_same_family(const uint8_t a[16], const uint8_t b[16])
{
	return memcmp(a, b, 16) == 0;
}

void zam_flow_table_init(struct zam_flow_table *t)
{
	if (t)
		memset(t, 0, sizeof(*t));
}

void zam_flow_key_from_rec(const struct zam_rec *rec, struct zam_flow_key *key)
{
	if (!rec || !key)
		return;
	memset(key, 0, sizeof(*key));
	key->proto = rec->proto;
	key->family = rec->family == 6 ? 6 : 4;
	/* uapi v2 (P2-1): saddr/daddr are 16-byte unions already; IPv4 records
	 * put the 4 network-order bytes at offset 0.  Normalise IPv4 to the
	 * canonical v4-mapped form, keep IPv6 bytes verbatim (a "::ffff:a.b.c.d"
	 * SQM string therefore matches an IPv4-mapped flow). */
	if (key->family == 4) {
		uint32_t v4;

		memcpy(&v4, rec->saddr, 4);
		canon_v4(v4, key->lan_ip);
		memcpy(&v4, rec->daddr, 4);
		canon_v4(v4, key->peer_ip);
	} else {
		memcpy(key->lan_ip, rec->saddr, 16);
		memcpy(key->peer_ip, rec->daddr, 16);
	}
	key->lan_port = rec->sport;
	key->peer_port = rec->dport;
}

static const struct zam_flow_conn *flow_find(const struct zam_flow_table *t,
					     const struct zam_flow_key *key)
{
	uint32_t i;

	if (!t || !key)
		return NULL;
	for (i = 0; i < t->count; i++) {
		const struct zam_flow_key *k = &t->conns[i].key;

		if (k->proto != key->proto || k->family != key->family ||
		    k->lan_port != key->lan_port ||
		    k->peer_port != key->peer_port)
			continue;
		if (!canon_same_family(k->lan_ip, key->lan_ip) ||
		    !canon_same_family(k->peer_ip, key->peer_ip))
			continue;
		return &t->conns[i];
	}
	return NULL;
}

const struct zam_flow_conn *zam_flow_lookup(const struct zam_flow_table *t,
					    const struct zam_flow_key *key)
{
	return flow_find(t, key);
}

int zam_flow_apply(const struct zam_flow_table *t, struct zam_rec *rec)
{
	struct zam_flow_key key;
	const struct zam_flow_conn *c;

	if (!t || !t->valid || !rec)
		return 0;
	zam_flow_key_from_rec(rec, &key);
	c = flow_find(t, &key);
	if (!c)
		return 0;
	rec->bytes = c->bytes;
	rec->pkts = c->pkts;
	rec->bytes_src = 1;	/* connections snapshot (UPDATE overrides) */
	return 1;
}

static int flow_proto_value(json_object *o, const char *key)
{
	const char *proto = j_str(o, key, NULL);

	if (proto) {
		if (!strcmp(proto, "tcp"))
			return ZTE_SQM_AUDIT_TCP;
		if (!strcmp(proto, "udp"))
			return ZTE_SQM_AUDIT_UDP;
	}
	return (int)j_u32(o, key, 0);
}

static int flow_family_value(json_object *o, const char *key)
{
	const char *fam = j_str(o, key, NULL);

	if (fam) {
		if (!strcmp(fam, "ipv4") || !strcmp(fam, "4"))
			return 4;
		if (!strcmp(fam, "ipv6") || !strcmp(fam, "6"))
			return 6;
	}
	return (int)j_u32(o, key, 0);
}

static uint8_t flow_hw_value(json_object *o, const char *key)
{
	const char *hw = j_str(o, key, NULL);

	if (hw) {
		if (!strcmp(hw, "npu"))
			return 1;
		if (!strcmp(hw, "ft"))
			return 2;
		if (!strcmp(hw, "sw"))
			return 3;
	}
	return 0;
}

int zam_flow_parse_connections(const char *json, struct zam_flow_table *t)
{
	json_object *root = NULL;
	json_object *conns = NULL;
	uint32_t i;
	int ret = -1;

	if (!json || !t)
		return -1;
	root = json_tokener_parse(json);
	if (!root)
		return -1;
	if (json_object_get_type(root) != json_type_object)
		goto out;
	if (obj_get(root, "connections", &conns) != 0 ||
	    json_object_get_type(conns) != json_type_array)
		goto out;

	zam_flow_table_init(t);
	for (i = 0; i < json_object_array_length(conns); i++) {
		json_object *c = json_object_array_get_idx(conns, i);
		struct zam_flow_conn conn;
		struct zam_flow_conn *dst;
		struct zam_flow_key key;
		const char *lan, *peer;
		int fam;

		if (!c || json_object_get_type(c) != json_type_object)
			continue;
		if (t->count >= ZAM_FLOW_MAX_CONNS)
			break;
		memset(&conn, 0, sizeof(conn));
		conn.key.proto = (uint8_t)flow_proto_value(c, "proto");
		if (conn.key.proto != ZTE_SQM_AUDIT_TCP &&
		    conn.key.proto != ZTE_SQM_AUDIT_UDP)
			continue;
		fam = flow_family_value(c, "family");
		if (fam != 4 && fam != 6)
			fam = 4;
		/* Prefer the explicit direction normalised by SQM: lan/peer. */
		lan = j_str(c, "lan_ip", NULL);
		peer = j_str(c, "peer_ip", NULL);
		if (!lan || !peer)
			continue;
		if (canon_addr(lan, (uint8_t)fam, conn.key.lan_ip,
			       &conn.key.family) != 0)
			continue;
		{
			uint8_t pf = 0;

			if (canon_addr(peer, (uint8_t)fam, conn.key.peer_ip,
				       &pf) != 0)
				continue;
			/* A v4-mapped IPv6 flow keeps family 6 on both sides. */
			if (conn.key.family == 6 && pf == 4)
				conn.key.family = 6;
		}
		conn.key.lan_port = (uint16_t)j_u32(c, "lan_port", 0);
		conn.key.peer_port = (uint16_t)j_u32(c, "peer_port", 0);
		if (!conn.key.lan_port || !conn.key.peer_port)
			continue;
		conn.hw = flow_hw_value(c, "hw");
		conn.queue = (uint8_t)j_u32(c, "queue", 0);
		conn.bytes = j_u64(c, "bytes", 0);
		conn.pkts = j_u64(c, "pkts", 0);
		key = conn.key;
		dst = (struct zam_flow_conn *)(uintptr_t)flow_find(t, &key);
		if (dst) {
			/* duplicate tuple: keep the larger counters */
			if (conn.bytes > dst->bytes)
				dst->bytes = conn.bytes;
			if (conn.pkts > dst->pkts)
				dst->pkts = conn.pkts;
			continue;
		}
		t->conns[t->count++] = conn;
	}
	t->valid = 1;
	t->available = 1;
	ret = 0;
out:
	json_object_put(root);
	return ret;
}

void zam_flow_pending_init(struct zam_flow_pending *p)
{
	if (p)
		memset(p, 0, sizeof(*p));
}

int zam_flow_pending_add(struct zam_flow_pending *p, const struct zam_rec *rec,
			 uint64_t now_ns)
{
	uint32_t i;

	if (!p || !rec || rec->bytes)
		return 0;
	for (i = 0; i < p->count; i++)
		if (p->items[i].seq == rec->seq)
			return 0;
	if (p->count < ZAM_FLOW_PENDING_MAX) {
		i = p->count++;
	} else {
		/* full: replace the entry that expires first */
		uint32_t oldest = 0;

		for (i = 1; i < p->count; i++)
			if (p->items[i].expire_ns < p->items[oldest].expire_ns)
				oldest = i;
		i = oldest;
	}
	memset(&p->items[i], 0, sizeof(p->items[i]));
	p->items[i].seq = rec->seq;
	p->items[i].expire_ns = now_ns + ZAM_FLOW_PENDING_NS;
	zam_flow_key_from_rec(rec, &p->items[i].key);
	return 1;
}

uint32_t zam_flow_pending_retry(struct zam_flow_pending *p,
				const struct zam_flow_table *t,
				struct zam_ring *ring, uint64_t now_ns,
				uint32_t *expired)
{
	uint32_t i = 0;
	uint32_t matched = 0;

	if (expired)
		*expired = 0;
	if (!p)
		return 0;
	while (i < p->count) {
		struct zam_flow_pending_entry *e = &p->items[i];
		const struct zam_flow_conn *c = NULL;

		if (now_ns >= e->expire_ns) {
			if (expired)
				(*expired)++;
		} else if (t && t->valid) {
			c = zam_flow_lookup(t, &e->key);
		}
		if (c && ring &&
		    zam_ring_update_flow(ring, e->seq, c->bytes, c->pkts)) {
			matched++;
		} else if (c && ring) {
			/* record already evicted: treat as done */
		} else if (!c && now_ns < e->expire_ns) {
			i++;
			continue;
		}
		p->items[i] = p->items[p->count - 1];
		p->count--;
	}
	return matched;
}
