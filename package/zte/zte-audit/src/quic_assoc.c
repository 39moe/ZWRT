/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * quic_assoc.c - per-flow QUIC Initial sample association pool (P2-7)
 */
#include <stdlib.h>
#include <string.h>

#include "quic_assoc.h"

struct qa_pool *qa_pool_create(void)
{
	struct qa_pool *p = calloc(1, sizeof(*p));

	return p;
}

void qa_pool_destroy(struct qa_pool *p)
{
	free(p);
}

static struct qa_flow *flow_find(struct qa_pool *p, uint64_t seq)
{
	uint32_t i;

	for (i = 0; i < QA_MAX_FLOWS; i++)
		if (p->flows[i].used && p->flows[i].seq == seq)
			return &p->flows[i];
	return NULL;
}

uint32_t qa_expire(struct qa_pool *p, uint64_t now_ns)
{
	uint32_t i;
	uint32_t n = 0;

	if (!p)
		return 0;
	for (i = 0; i < QA_MAX_FLOWS; i++) {
		struct qa_flow *f = &p->flows[i];

		if (!f->used)
			continue;
		if (now_ns && f->last_ns && now_ns - f->last_ns <= QA_TTL_NS)
			continue;
		f->used = 0;
		p->active--;
		p->expired++;
		n++;
	}
	return n;
}

static void flow_release(struct qa_pool *p, struct qa_flow *f)
{
	if (f->used) {
		f->used = 0;
		p->active--;
	}
}

static struct qa_flow *flow_alloc(struct qa_pool *p, uint64_t seq,
				  uint64_t now_ns)
{
	struct qa_flow *oldest = NULL;
	uint32_t i;

	for (i = 0; i < QA_MAX_FLOWS; i++) {
		struct qa_flow *f = &p->flows[i];

		if (!f->used) {
			memset(f, 0, sizeof(*f));
			f->used = 1;
			f->seq = seq;
			f->last_ns = now_ns;
			qi_stream_init(&f->st);
			p->active++;
			p->created++;
			return f;
		}
		if (!oldest || f->last_ns < oldest->last_ns)
			oldest = f;
	}
	/* pool full: evict the oldest handshake (best effort, never block) */
	if (oldest) {
		flow_release(p, oldest);
		p->evicted++;
		memset(oldest, 0, sizeof(*oldest));
		oldest->used = 1;
		oldest->seq = seq;
		oldest->last_ns = now_ns;
		qi_stream_init(&oldest->st);
		p->active++;
		p->created++;
		return oldest;
	}
	return NULL;
}

int qa_feed(struct qa_pool *p, uint64_t seq, const uint8_t *payload,
	    size_t len, uint64_t now_ns, struct qi_ch *ch)
{
	struct qa_flow *f;
	int rc;

	if (!p || !payload || !len || !ch)
		return -1;
	(void)qa_expire(p, now_ns);
	f = flow_find(p, seq);
	if (!f) {
		f = flow_alloc(p, seq, now_ns);
		if (!f)
			return -1;
	}
	f->last_ns = now_ns;
	rc = qi_stream_feed(&f->st, payload, len, ch);
	if (rc == 1) {
		flow_release(p, f);
		p->matched++;
		return 1;
	}
	if (rc < 0) {
		flow_release(p, f);
		return -1;
	}
	return 0;
}

uint32_t qa_process_ring_samples(struct qa_pool *p, struct zam_ring *r,
				 const struct zte_sqm_audit_sample *smp,
				 uint32_t n, uint64_t now_ns,
				 struct qa_stats *st)
{
	uint32_t i;
	uint32_t seen = 0;

	if (!p || !smp)
		return 0;
	if (st)
		memset(st, 0, sizeof(*st));
	for (i = 0; i < n; i++) {
		const struct zte_sqm_audit_sample *s = &smp[i];
		struct qi_ch ch;
		int rc;

		seen++;
		if (st)
			st->samples++;
		if (s->payload_len > ZTE_SQM_AUDIT_SAMPLE_MAX) {
			if (st)
				st->failed++;
			continue;
		}
		if (!s->payload_len) {
			/* Valid ordering sample (packet without payload);
			 * nothing to decrypt, the flow continues. */
			if (st)
				st->zeros++;
			continue;
		}
		rc = qa_feed(p, s->rec_seq, s->payload, s->payload_len,
			     now_ns, &ch);
		if (rc == 1) {
			if (r && zam_ring_update_quic(r, s->rec_seq, ch.sni)) {
				if (st)
					st->decoded++;
			} else if (st) {
				st->stale++;
			}
		} else if (rc < 0 && st) {
			st->failed++;
		}
	}
	(void)qa_expire(p, now_ns);
	return seen;
}
