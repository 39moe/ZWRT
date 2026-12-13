/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * audit_rpc.c - ubus/blobmsg argument parsing for zte.audit
 *
 * Only libubox is required here: the daemon turns the parsed request into
 * ring queries / config updates, and turns the JSON text produced by the core
 * back into a typed blobmsg reply.  Keeping this layer free of libubus makes
 * it host-testable.
 */
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libubox/blobmsg.h>
#include <libubox/blobmsg_json.h>

#include "audit_rpc.h"

/* ------------------------------------------------------------- primitives */

static int attr_to_u64(struct blob_attr *attr, uint64_t *out)
{
	const char *s;
	char *end = NULL;
	unsigned long long v;

	if (!attr || !out)
		return -1;
	switch (blobmsg_type(attr)) {
	case BLOBMSG_TYPE_INT8:
	case BLOBMSG_TYPE_INT16:
	case BLOBMSG_TYPE_INT32:
	case BLOBMSG_TYPE_INT64:
		*out = blobmsg_cast_u64(attr);
		return 0;
	case BLOBMSG_TYPE_STRING:
		s = blobmsg_get_string(attr);
		if (!s || !*s)
			return -1;
		errno = 0;
		v = strtoull(s, &end, 0);
		if (errno != 0 || end == s || !end || *end != '\0')
			return -1;
		*out = (uint64_t)v;
		return 0;
	default:
		return -1;
	}
}

static int attr_to_text(struct blob_attr *attr, char *buf, size_t len)
{
	uint64_t v;

	if (!attr || !buf || !len)
		return -1;
	buf[0] = '\0';
	switch (blobmsg_type(attr)) {
	case BLOBMSG_TYPE_STRING:
		snprintf(buf, len, "%s", blobmsg_get_string(attr));
		return 0;
	case BLOBMSG_TYPE_INT8:
	case BLOBMSG_TYPE_INT16:
	case BLOBMSG_TYPE_INT32:
	case BLOBMSG_TYPE_INT64:
		if (attr_to_u64(attr, &v) != 0)
			return -1;
		snprintf(buf, len, "%llu", (unsigned long long)v);
		return 0;
	default:
		return -1;
	}
}

/* ------------------------------------------------------------- list/export */

enum {
	Q_SINCE,
	Q_OFFSET,
	Q_LIMIT,
	Q_FILTER,
	__Q_MAX
};

static const struct blobmsg_policy query_policy[__Q_MAX] = {
	[Q_SINCE] = { .name = "since_seq", .type = BLOBMSG_TYPE_UNSPEC },
	[Q_OFFSET] = { .name = "offset", .type = BLOBMSG_TYPE_UNSPEC },
	[Q_LIMIT] = { .name = "limit", .type = BLOBMSG_TYPE_UNSPEC },
	[Q_FILTER] = { .name = "filter", .type = BLOBMSG_TYPE_UNSPEC },
};

enum {
	F_Q,
	F_MAC,
	F_IP,
	F_APP,
	F_GROUP,
	F_ENGINE,
	F_FROM,
	F_TO,
	__F_MAX
};

static const struct blobmsg_policy filter_policy[__F_MAX] = {
	[F_Q] = { .name = "q", .type = BLOBMSG_TYPE_UNSPEC },
	[F_MAC] = { .name = "mac", .type = BLOBMSG_TYPE_UNSPEC },
	[F_IP] = { .name = "ip", .type = BLOBMSG_TYPE_UNSPEC },
	[F_APP] = { .name = "app", .type = BLOBMSG_TYPE_UNSPEC },
	[F_GROUP] = { .name = "group", .type = BLOBMSG_TYPE_UNSPEC },
	[F_ENGINE] = { .name = "engine", .type = BLOBMSG_TYPE_UNSPEC },
	[F_FROM] = { .name = "from", .type = BLOBMSG_TYPE_UNSPEC },
	[F_TO] = { .name = "to", .type = BLOBMSG_TYPE_UNSPEC },
};

static int parse_filter(struct blob_attr *attr, struct zam_query *q)
{
	struct blob_attr *tb[__F_MAX];
	uint64_t v;

	if (!attr || !q)
		return -1;
	if (blobmsg_type(attr) != BLOBMSG_TYPE_TABLE)
		return -1;
	if (!blobmsg_data_len(attr))
		return 0;
	if (blobmsg_parse(filter_policy, __F_MAX, tb, blobmsg_data(attr),
			  blobmsg_data_len(attr)) < 0)
		return -1;
	if (tb[F_Q] && attr_to_text(tb[F_Q], q->q, sizeof(q->q)) != 0)
		return -1;
	if (tb[F_MAC] && attr_to_text(tb[F_MAC], q->mac, sizeof(q->mac)) != 0)
		return -1;
	if (tb[F_IP] && attr_to_text(tb[F_IP], q->ip, sizeof(q->ip)) != 0)
		return -1;
	if (tb[F_APP] && attr_to_text(tb[F_APP], q->app, sizeof(q->app)) != 0)
		return -1;
	if (tb[F_GROUP] &&
	    attr_to_text(tb[F_GROUP], q->group, sizeof(q->group)) != 0)
		return -1;
	if (tb[F_ENGINE] &&
	    attr_to_text(tb[F_ENGINE], q->engine, sizeof(q->engine)) != 0)
		return -1;
	if (tb[F_FROM]) {
		if (attr_to_u64(tb[F_FROM], &v) != 0)
			return -1;
		q->from_sec = v;
	}
	if (tb[F_TO]) {
		if (attr_to_u64(tb[F_TO], &v) != 0)
			return -1;
		q->to_sec = v;
	}
	return 0;
}

int zam_rpc_parse_query(struct blob_attr *msg, bool for_export,
			struct zam_query *q)
{
	struct blob_attr *tb[__Q_MAX];
	uint64_t v;

	if (!q)
		return -1;
	memset(q, 0, sizeof(*q));
	q->limit = for_export ? 0 : ZAM_LIST_LIMIT_DEFAULT;
	if (!msg || !blobmsg_data_len(msg))
		return 0;
	if (blobmsg_parse(query_policy, __Q_MAX, tb, blobmsg_data(msg),
			  blobmsg_data_len(msg)) < 0)
		return -1;
	if (tb[Q_SINCE]) {
		if (attr_to_u64(tb[Q_SINCE], &v) != 0)
			return -1;
		q->since_seq = v;
	}
	if (!for_export) {
		if (tb[Q_OFFSET]) {
			if (attr_to_u64(tb[Q_OFFSET], &v) != 0 ||
			    v > UINT32_MAX)
				return -1;
			q->offset = (uint32_t)v;
		}
		if (tb[Q_LIMIT]) {
			if (attr_to_u64(tb[Q_LIMIT], &v) != 0)
				return -1;
			if (v == 0)
				v = ZAM_LIST_LIMIT_DEFAULT;
			if (v > ZAM_LIST_LIMIT_MAX)
				v = ZAM_LIST_LIMIT_MAX;
			q->limit = (uint32_t)v;
		}
	}
	if (tb[Q_FILTER] && parse_filter(tb[Q_FILTER], q) != 0)
		return -1;
	return 0;
}

/* ------------------------------------------------------------------- rank */

static int rank_bound_to_date(const char *in, char *out, size_t out_len)
{
	size_t i;
	size_t n;
	int all_digits = 1;
	long long val;

	if (!in || !*in || !out || out_len < 11)
		return -1;
	n = strlen(in);
	if (n > 0 && n <= 10) {
		for (i = 0; i < n; i++) {
			if (in[i] < '0' || in[i] > '9') {
				all_digits = 0;
				break;
			}
		}
	} else {
		all_digits = 0;
	}
	if (all_digits) {
		val = strtoll(in, NULL, 10);
		if (val >= 1000000000LL) {
			/* Front-end W3 sends epoch seconds.  Convert with the
			 * product timezone (Asia/Shanghai = UTC+8, no DST)
			 * explicitly: the conversion must not depend on the
			 * daemon's process TZ (router /etc/TZ may be missing in
			 * the init environment, which broke --selftest on the
			 * device). */
			time_t t = (time_t)(val + 8LL * 3600LL);
			struct tm tm;

			if (!gmtime_r(&t, &tm))
				return -1;
			if (tm.tm_year + 1900 < 1970 ||
			    tm.tm_year + 1900 > 2100)
				return -1;
			if (snprintf(out, out_len, "%04d-%02d-%02d",
				     tm.tm_year + 1900, tm.tm_mon + 1,
				     tm.tm_mday) >= (int)out_len)
				return -1;
			return 0;
		}
	}
	if (!zam_date_valid(in))
		return -1;
	snprintf(out, out_len, "%s", in);
	return 0;
}

enum {
	RANK_LIMIT,
	RANK_FROM,
	RANK_TO,
	__RANK_MAX
};

static const struct blobmsg_policy rank_policy[__RANK_MAX] = {
	[RANK_LIMIT] = { .name = "limit", .type = BLOBMSG_TYPE_UNSPEC },
	[RANK_FROM] = { .name = "from", .type = BLOBMSG_TYPE_UNSPEC },
	[RANK_TO] = { .name = "to", .type = BLOBMSG_TYPE_UNSPEC },
};

int zam_rpc_parse_rank(struct blob_attr *msg, uint32_t *limit, char *from,
		       size_t from_len, char *to, size_t to_len)
{
	struct blob_attr *tb[__RANK_MAX];
	const char *f = "";
	const char *t = "";
	char ftext[32];
	char ttext[32];
	uint64_t v;

	if (!limit || !from || !from_len || !to || !to_len)
		return -1;
	*limit = 10;
	from[0] = '\0';
	to[0] = '\0';
	if (!msg || !blobmsg_data_len(msg))
		return 0;
	if (blobmsg_parse(rank_policy, __RANK_MAX, tb, blobmsg_data(msg),
			  blobmsg_data_len(msg)) < 0)
		return -1;
	if (tb[RANK_LIMIT]) {
		if (attr_to_u64(tb[RANK_LIMIT], &v) != 0)
			return -1;
		if (v == 0)
			v = 10;
		if (v > 50)
			v = 50;
		*limit = (uint32_t)v;
	}
	/* LuCI sends epoch seconds as JSON numbers, older clients as
	 * "YYYY-MM-DD" strings: accept both (attr_to_text converts INT8/16/32/
	 * 64 to its decimal representation). */
	if (tb[RANK_FROM]) {
		if (attr_to_text(tb[RANK_FROM], ftext, sizeof(ftext)) != 0)
			return -1;
		f = ftext;
	}
	if (tb[RANK_TO]) {
		if (attr_to_text(tb[RANK_TO], ttext, sizeof(ttext)) != 0)
			return -1;
		t = ttext;
	}
	if (!f || !t)
		return -1;
	if (!*f && !*t)
		return 0;		/* no range: today snapshot */
	if (!*f || !*t)
		return -1;		/* both bounds are required together */
	/* Accept both "YYYY-MM-DD" and epoch seconds (front-end W3 sends
	 * epoch); normalise to the YYYY-MM-DD date SQM mac-snap expects. */
	if (rank_bound_to_date(f, from, from_len) != 0 ||
	    rank_bound_to_date(t, to, to_len) != 0)
		return -1;
	if (strcmp(from, to) > 0)
		return -1;		/* lexicographic == chronological */
	return 0;
}

/* -------------------------------------------------------------- config_set */

struct cfg_field {
	const char *name;
	uint32_t bit;
	size_t offset;
	int min;
	int max;
};

#define CFG_FIELD(_name, _bit, _min, _max)				\
	{ .name = #_name, .bit = ZAM_CFG_KEY_##_bit,			\
	  .offset = offsetof(struct zam_cfg, _name), .min = (_min),	\
	  .max = (_max) }

static const struct cfg_field cfg_fields[] = {
	CFG_FIELD(enabled, ENABLED, 0, 1),
	CFG_FIELD(sample_len, SAMPLE_LEN, ZAM_SAMPLE_LEN_MIN, ZAM_SAMPLE_LEN_MAX),
	CFG_FIELD(poll_ms, POLL_MS, ZAM_POLL_MS_MIN, ZAM_POLL_MS_MAX),
	CFG_FIELD(ring_size, RING_SIZE, (int)ZAM_RING_SIZE_MIN,
		  (int)ZAM_RING_SIZE_MAX),
	CFG_FIELD(mask_mac, MASK_MAC, 0, 1),
	CFG_FIELD(mask_ip, MASK_IP, 0, 1),
	CFG_FIELD(dns_dedupe_sec, DNS_DEDUPE_SEC, 0, ZAM_DNS_DEDUPE_SEC_MAX),
	CFG_FIELD(http, HTTP, 0, 1),
	CFG_FIELD(tls, TLS, 0, 1),
	CFG_FIELD(dns, DNS, 0, 1),
	CFG_FIELD(quic_meta, QUIC_META, 0, 1),
	CFG_FIELD(quic, QUIC, 0, 1),
	CFG_FIELD(persist, PERSIST, 0, 1),
	CFG_FIELD(retain_days, RETAIN_DAYS, ZAM_RETAIN_DAYS_MIN,
		  ZAM_RETAIN_DAYS_MAX),
	CFG_FIELD(max_mb, MAX_MB, ZAM_MAX_MB_MIN, ZAM_MAX_MB_MAX),
};

#define CFG_FIELDS_NUM (sizeof(cfg_fields) / sizeof(cfg_fields[0]))
#define CFG_JSON_ATTR CFG_FIELDS_NUM

static const struct blobmsg_policy cfg_policy[CFG_FIELDS_NUM + 1] = {
	[0] = { .name = "enabled", .type = BLOBMSG_TYPE_UNSPEC },
	[1] = { .name = "sample_len", .type = BLOBMSG_TYPE_UNSPEC },
	[2] = { .name = "poll_ms", .type = BLOBMSG_TYPE_UNSPEC },
	[3] = { .name = "ring_size", .type = BLOBMSG_TYPE_UNSPEC },
	[4] = { .name = "mask_mac", .type = BLOBMSG_TYPE_UNSPEC },
	[5] = { .name = "mask_ip", .type = BLOBMSG_TYPE_UNSPEC },
	[6] = { .name = "dns_dedupe_sec", .type = BLOBMSG_TYPE_UNSPEC },
	[7] = { .name = "http", .type = BLOBMSG_TYPE_UNSPEC },
	[8] = { .name = "tls", .type = BLOBMSG_TYPE_UNSPEC },
	[9] = { .name = "dns", .type = BLOBMSG_TYPE_UNSPEC },
	[10] = { .name = "quic_meta", .type = BLOBMSG_TYPE_UNSPEC },
	[11] = { .name = "quic", .type = BLOBMSG_TYPE_UNSPEC },
	[12] = { .name = "persist", .type = BLOBMSG_TYPE_UNSPEC },
	[13] = { .name = "retain_days", .type = BLOBMSG_TYPE_UNSPEC },
	[14] = { .name = "max_mb", .type = BLOBMSG_TYPE_UNSPEC },
	[15] = { .name = "json", .type = BLOBMSG_TYPE_STRING },
};

static int apply_cfg_attrs(struct blob_attr *msg, struct zam_cfg *next,
			   uint32_t *changed, int depth)
{
	struct blob_attr *tb[CFG_FIELDS_NUM + 1];
	size_t i;

	if (!msg || !next || !changed)
		return -1;
	if (!blobmsg_data_len(msg))
		return 0;
	if (blobmsg_parse(cfg_policy, CFG_FIELDS_NUM + 1, tb, blobmsg_data(msg),
			  blobmsg_data_len(msg)) < 0)
		return -1;
	if (tb[CFG_JSON_ATTR]) {
		const char *json = blobmsg_get_string(tb[CFG_JSON_ATTR]);
		struct blob_buf b;

		if (depth > 0 || !json)
			return -1;
		memset(&b, 0, sizeof(b));
		if (blob_buf_init(&b, 0) != 0)
			return -1;
		if (!blobmsg_add_json_from_string(&b, json)) {
			blob_buf_free(&b);
			return -1;
		}
		if (apply_cfg_attrs(b.head, next, changed, depth + 1) != 0) {
			blob_buf_free(&b);
			return -1;
		}
		blob_buf_free(&b);
	}
	for (i = 0; i < CFG_FIELDS_NUM; i++) {
		const struct cfg_field *f = &cfg_fields[i];
		uint64_t v;

		if (!tb[i])
			continue;
		if (attr_to_u64(tb[i], &v) != 0)
			return -1;
		if (v > (uint64_t)INT32_MAX || (int64_t)v < f->min ||
		    (int64_t)v > f->max)
			return -1;
		*(int *)((char *)next + f->offset) = (int)v;
		*changed |= f->bit;
	}
	return 0;
}

int zam_rpc_parse_config(struct blob_attr *msg, struct zam_cfg *cfg,
			 uint32_t *changed)
{
	struct zam_cfg next;

	if (!cfg || !changed)
		return -1;
	*changed = 0;
	if (!msg || !blobmsg_data_len(msg))
		return 0;
	next = *cfg;
	if (apply_cfg_attrs(msg, &next, changed, 0) != 0)
		return -1;
	*cfg = next;
	return 0;
}

/* ----------------------------------------------------------------- rename */

enum {
	R_MAC,
	R_NAME,
	__R_MAX
};

static const struct blobmsg_policy rename_policy[__R_MAX] = {
	[R_MAC] = { .name = "mac", .type = BLOBMSG_TYPE_STRING },
	[R_NAME] = { .name = "name", .type = BLOBMSG_TYPE_STRING },
};

int zam_rpc_parse_mac(const char *str, uint8_t mac[6])
{
	if (!str || !mac)
		return -1;
	return zam_parse_mac(str, mac);
}

int zam_rpc_parse_rename(struct blob_attr *msg, uint8_t mac[6], char *name,
			 size_t name_len)
{
	struct blob_attr *tb[__R_MAX];
	const char *nm;

	if (!msg || !mac || !name || name_len < 2)
		return -1;
	if (blobmsg_parse(rename_policy, __R_MAX, tb, blobmsg_data(msg),
			  blobmsg_data_len(msg)) < 0)
		return -1;
	if (!tb[R_MAC] || !tb[R_NAME])
		return -1;
	if (zam_rpc_parse_mac(blobmsg_get_string(tb[R_MAC]), mac) != 0)
		return -1;
	nm = blobmsg_get_string(tb[R_NAME]);
	if (!nm)
		nm = "";
	/* Empty name is valid and means "delete the alias of this MAC" (V1
	 * W18); MAC validity is still enforced above.  For non-empty names cap
	 * them UTF-8 safely (never cut a Chinese character in half). */
	if (zam_utf8_truncate(name, name_len, nm) == 0 && *nm)
		return -1;
	return 0;
}

/* ------------------------------------------------------------------ reply */

bool zam_rpc_blob_from_json(struct blob_buf *b, const char *json)
{
	if (!b || !json)
		return false;
	return blobmsg_add_json_from_string(b, json);
}

bool zam_rpc_validate_json(const char *json)
{
	struct blob_buf b;
	bool ok;

	if (!json)
		return false;
	memset(&b, 0, sizeof(b));
	if (blob_buf_init(&b, 0) != 0)
		return false;
	ok = blobmsg_add_json_from_string(&b, json);
	blob_buf_free(&b);
	return ok;
}
