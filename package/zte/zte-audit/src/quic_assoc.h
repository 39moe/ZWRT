/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * quic_assoc.h - per-flow QUIC Initial sample association pool (P2-c, P2-7)
 *
 * The kernel audit sampler publishes raw UDP/443 payload samples tagged with
 * the audit record seq (first 1..4 datagrams of a flow).  This module keeps a
 * small LRU-ish pool of qi_stream states so the daemon can feed the samples of
 * one flow across its 200 ms sample poll cycles, reassemble the CRYPTO stream
 * and recover the TLS ClientHello SNI.  It is deliberately independent of the
 * kernel uapi (raw payload + seq only) so it can be unit tested without a
 * device and so the ABI v3 ioctl plumbing stays in zte_auditd.c.
 */
#ifndef ZTE_AUDIT_QUIC_ASSOC_H
#define ZTE_AUDIT_QUIC_ASSOC_H

#include <stddef.h>
#include <stdint.h>

#include "audit_core.h"
#include "quic_initial.h"
#include "zte_audit_uapi.h"

/* Each state is ~sizeof(struct qi_stream) (~9.3 KiB); 16 concurrent handshakes
 * is plenty for a home router and bounds the daemon RSS. */
#define QA_MAX_FLOWS	16
#define QA_TTL_NS	(5ULL * 1000000000ULL)

struct qa_flow {
	int used;
	uint64_t seq;
	uint64_t last_ns;
	struct qi_stream st;
};

struct qa_pool {
	uint32_t active;	/* used entries */
	uint32_t created;	/* total flows started */
	uint32_t matched;	/* flows whose SNI was recovered */
	uint32_t evicted;	/* flows dropped because the pool was full */
	uint32_t expired;	/* flows dropped by TTL */
	struct qa_flow flows[QA_MAX_FLOWS];
};

/* malloc/free the pool (16 x ~9.3 KiB); NULL on OOM. */
struct qa_pool *qa_pool_create(void);
void qa_pool_destroy(struct qa_pool *p);

/* Feed one sampled payload for audit record "seq".
 *   1  -> SNI recovered, *ch filled (session done, entry released)
 *   0  -> Initial accepted, needs another sample of the same flow
 *  -1  -> not a decodable client Initial / truncated / pool OOM (degrade)
 * Entries older than QA_TTL_NS are expired on each call and when the pool is
 * full the oldest entry is evicted (best effort, never blocks).
 */
int qa_feed(struct qa_pool *p, uint64_t seq, const uint8_t *payload,
	    size_t len, uint64_t now_ns, struct qi_ch *ch);

/* Drop entries older than QA_TTL_NS; returns the number expired. */
uint32_t qa_expire(struct qa_pool *p, uint64_t now_ns);

/* Counters for one GET_SAMPLE batch (status/log/report). */
struct qa_stats {
	uint32_t samples;	/* samples inspected */
	uint32_t zeros;		/* payload_len==0 (ordering only) */
	uint32_t failed;	/* not a decodable client Initial */
	uint32_t decoded;	/* SNI found and written back to the ring */
	uint32_t stale;		/* SNI found but audit record already gone */
};

/* Process one batch of kernel payload samples: feed them to the per-flow
 * pool and, when the SNI is recovered, rewrite the associated audit record
 * (domain + engine=quic).  This is the pure, ioctl-free core of the daemon's
 * sample poll, so it can be exercised by --selftest with fabricated samples.
 * Returns the number of samples inspected (stats may be NULL). */
uint32_t qa_process_ring_samples(struct qa_pool *p, struct zam_ring *r,
				 const struct zte_sqm_audit_sample *smp,
				 uint32_t n, uint64_t now_ns,
				 struct qa_stats *st);

#endif /* ZTE_AUDIT_QUIC_ASSOC_H */
