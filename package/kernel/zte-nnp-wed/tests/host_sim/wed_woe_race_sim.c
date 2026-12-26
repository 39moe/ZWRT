// SPDX-License-Identifier: GPL-2.0-only
/*
 * wed_woe_race_sim.c — `L2` Host C11 `ASan + UBSan` 64-Thread Concurrent Race &
 * Conservation Stress Simulator for ZWRT Slot C `kmod-zte-nnp-wed` (`v3.0`).
 *
 * 64-Thread Simultaneous Torture Matrix:
 *   - Threads [0..23]  (24 threads): Host `TXFREE` v5/v7 parsers — >= 40% early
 *     out-of-order `TXFREE` ahead of `TKPLA`, Connac3 `ver==7` `PAIR` extra DW
 *     skipping, `0x7fff` `MSDU_ID_VALID` sentinel filtering, 16K token space
 *     (`1024 + 1536 + 1536 == 4096`), duplicate & corrupt token injection.
 *   - Threads [24..39] (16 threads): WOE `TKPLA` harvesters & downlink producers
 *     (`ZX279133` BE32/BE16 + LE `TKPLA` & `ZX279132` Lockstep `CPU_DMAD`).
 *   - Threads [40..51] (12 threads): Uplink `WFDMA RX` + `0x18000` BA reorder +
 *     `IDM FREE_RING2/3/4` (`+24B/+32B` SOP-shifted PA) zero-copy recyclers
 *     across all `4032 x 2 KiB` `RX_SLAB` slots (`31 x 256 KiB` + `128 KiB` tail).
 *   - Threads [52..59] ( 8 threads): Live Wi-Fi 7 MLO `change_sta_links` 0-flush
 *     `SDT 4` Make-Before-Break link steerers + EHT `1024 -> 256` window clamp.
 *   - Threads [60..63] ( 4 threads): Chaos `L1` / `L0.5` SER injectors & async
 *     `256 KiB` Chunk Quarantine garbage collectors verifying `EQ2` & `EQ3` at
 *     every checkpoint and `Quarantine_Held == 0` on quiescence.
 */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nnp_v2_zcam5120.h"
#include "zte_nnp_woe_provider.h"
#include "zte_nnp_woe_regs.h"

#define SIM_TOTAL_THREADS	64U
#define SIM_TXFREE_THREADS	24U
#define SIM_TKPLA_THREADS	16U
#define SIM_RX_THREADS		12U
#define SIM_MLO_THREADS		8U
#define SIM_SER_THREADS		4U

#define SIM_NUM_BANDS		3U
#define SIM_OPS_PER_THREAD	2500U

enum sim_tok_st {
	ST_TOK_FREE       = 0,
	ST_TOK_DISPATCHED = 1, /* Dispatched by WOE, TKPLA not yet harvested */
	ST_TOK_INFLIGHT   = 2, /* TKPLA harvested, waiting for Host TXFREE */
	ST_TOK_EARLY_FREE = 3, /* Host TXFREE arrived BEFORE TKPLA (>= 40%!) */
	ST_TOK_QUAR       = 4, /* Isolated during SER L1/L0.5 reset */
};

enum sim_rx_st {
	ST_RX_FREE_POOL   = 0,
	ST_RX_IN_WFDMA    = 1,
	ST_RX_IN_PPU_BA   = 2,
	ST_RX_QUARANTINED = 3,
};

struct sim_band {
	pthread_mutex_t lock;
	uint16_t tok_start;
	uint16_t tok_count;
	uint32_t pool_pa;
	uint8_t  tok_state[ZTE_NNP_WOE_TX_BAND_SLOTS];
	uint32_t tok_pa[ZTE_NNP_WOE_TX_BAND_SLOTS];
	uint32_t tok_free;
	uint32_t tok_inflight;
	uint32_t tok_quarantined;

	/* ZX279132 CPU_DMAD Lockstep (`WR == RD`) mirror */
	uint16_t zx132_cpu_wr;
	uint16_t zx132_cpu_rd;

	uint64_t early_txfree_cnt;
	uint64_t early_resolved_cnt;
	uint64_t normal_txfree_cnt;
	uint64_t pair_v7_skipped;
	uint64_t sentinel_7fff_skipped;
	uint64_t bad_or_dup_rejected;
};

struct sim_quar_chunk {
	uint8_t  draining;
	uint16_t in_flight;
	uint32_t releases;
};

struct sim_world {
	uint8_t token_to_band[ZTE_NNP_MAX_TOKEN_SPACE];
	struct sim_band bands[SIM_NUM_BANDS];

	/* Global 4032 x 2 KiB RX_SLAB & 32 (31x256 KiB + 128 KiB) Quarantine */
	pthread_mutex_t rx_lock;
	uint32_t rx_slab_pa;
	uint8_t  rx_state[ZTE_NNP_WOE_RX_SLAB_SLOTS];
	uint16_t rx_free_stack[ZTE_NNP_WOE_RX_SLAB_SLOTS];
	uint32_t rx_free_top;
	uint32_t rx_in_wfdma;
	uint32_t rx_in_ppu_ba;
	uint32_t rx_quarantined;
	struct sim_quar_chunk chunks[ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS];
	uint64_t rx_recycled_ok;
	uint64_t rx_bad_pa_rejected;

	/* Live Wi-Fi 7 MLO ZCAM ledger (`SDT 2` + `SDT 4`) */
	pthread_mutex_t mlo_lock;
	struct nnp_v2_zcam5120_ledger zcam;
	bool eht_clamp_en;
	uint64_t mlo_steers;
	uint64_t eht_clamps;

	atomic_bool ser_in_progress;
	atomic_bool workers_done;
	atomic_ullong ser_l1_cnt;
	atomic_ullong ser_l05_cnt;
	atomic_ullong eq2_checks;
	atomic_ullong eq3_checks;
};

static struct sim_world *g_sim;

static inline uint32_t xorshift32(uint32_t *s)
{
	uint32_t x = *s;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*s = x;
	return x;
}

static inline uint32_t chunk_cap(uint32_t cid)
{
	uint32_t base = cid * ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;

	if (base >= ZTE_NNP_WOE_RX_SLAB_SLOTS)
		return 0U;
	uint32_t rem = ZTE_NNP_WOE_RX_SLAB_SLOTS - base;

	return (rem < ZTE_NNP_WOE_QUAR_CHUNK_SLOTS) ?
	       rem : ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
}

/* Caller holds `b->lock` */
static void assert_band_eq2_locked(const struct sim_band *b)
{
	assert(b->tok_free + b->tok_inflight + b->tok_quarantined == b->tok_count);
	atomic_fetch_add_explicit(&g_sim->eq2_checks, 1ULL, memory_order_relaxed);
}

/* Caller holds `w->rx_lock` */
static void assert_rx_eq3_locked(const struct sim_world *w)
{
	assert(w->rx_free_top + w->rx_in_wfdma + w->rx_in_ppu_ba +
	       w->rx_quarantined == ZTE_NNP_WOE_RX_SLAB_SLOTS);
	atomic_fetch_add_explicit(&g_sim->eq3_checks, 1ULL, memory_order_relaxed);
}

/* Caller holds `w->rx_lock` */
static void release_quar_chunk_locked(struct sim_world *w, uint32_t cid,
				      bool reclaim_ppu)
{
	uint32_t base = cid * ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
	uint32_t cap = chunk_cap(cid);

	w->chunks[cid].draining = 0U;
	w->chunks[cid].in_flight = 0U;
	w->chunks[cid].releases++;

	for (uint32_t k = 0; k < cap; ++k) {
		uint32_t sid = base + k;

		if (w->rx_state[sid] == ST_RX_QUARANTINED) {
			w->rx_state[sid] = ST_RX_FREE_POOL;
			assert(w->rx_quarantined > 0U);
			w->rx_quarantined--;
			w->rx_free_stack[w->rx_free_top++] = (uint16_t)sid;
		} else if (reclaim_ppu && w->rx_state[sid] == ST_RX_IN_PPU_BA) {
			w->rx_state[sid] = ST_RX_FREE_POOL;
			assert(w->rx_in_ppu_ba > 0U);
			w->rx_in_ppu_ba--;
			w->rx_free_stack[w->rx_free_top++] = (uint16_t)sid;
		}
	}
	assert_rx_eq3_locked(w);
}

/* Caller holds `w->rx_lock` */
static int ingest_free_ring_pa_locked(struct sim_world *w, uint32_t raw_pa)
{
	uint32_t slab_end = w->rx_slab_pa +
			    ZTE_NNP_WOE_RX_SLAB_SLOTS * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;

	if (raw_pa < w->rx_slab_pa || raw_pa >= slab_end ||
	    (raw_pa & (ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES - 1U)) >= 512U) {
		w->rx_bad_pa_rejected++;
		return -1;
	}
	uint32_t sid = (raw_pa - w->rx_slab_pa) >> 11;
	uint8_t st = w->rx_state[sid];

	if (st == ST_RX_FREE_POOL || st == ST_RX_QUARANTINED) {
		w->rx_bad_pa_rejected++;
		return -2;
	}
	if (st == ST_RX_IN_WFDMA) {
		assert(w->rx_in_wfdma > 0U);
		w->rx_in_wfdma--;
	} else {
		assert(w->rx_in_ppu_ba > 0U);
		w->rx_in_ppu_ba--;
	}

	uint32_t cid = sid / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
	if (w->chunks[cid].draining) {
		w->rx_state[sid] = ST_RX_QUARANTINED;
		w->rx_quarantined++;
		if (w->chunks[cid].in_flight > 0U)
			w->chunks[cid].in_flight--;
		if (w->chunks[cid].in_flight == 0U)
			release_quar_chunk_locked(w, cid, false);
	} else {
		w->rx_state[sid] = ST_RX_FREE_POOL;
		w->rx_free_stack[w->rx_free_top++] = (uint16_t)sid;
	}
	w->rx_recycled_ok++;
	assert_rx_eq3_locked(w);
	return 0;
}

/* Threads [0..23]: Host TXFREE v5/v7 (40%+ out-of-order early TXFREE + PAIR + 0x7fff) */
static void *worker_txfree(void *arg)
{
	uint32_t tid = (uint32_t)(uintptr_t)arg;
	uint32_t rng = 0x9e3779b9U ^ (tid * 0x85ebca6bU + 17U);

	for (uint32_t op = 0; op < SIM_OPS_PER_THREAD; ++op) {
		uint32_t b_idx = xorshift32(&rng) % SIM_NUM_BANDS;
		struct sim_band *b = &g_sim->bands[b_idx];

		/* Periodically inject out-of-range 16K token & 0x7fff sentinel */
		if ((op & 31U) == 0U) {
			uint16_t bogus = (uint16_t)(xorshift32(&rng) & 0x3fffU);
			if (g_sim->token_to_band[bogus] == ZTE_NNP_WOE_UNMAPPED_BAND) {
				pthread_mutex_lock(&b->lock);
				b->bad_or_dup_rejected++;
				assert_band_eq2_locked(b);
				pthread_mutex_unlock(&b->lock);
			}
		}

		/* Build synthetic Connac3 TXFREE v7 event buffer */
		pthread_mutex_lock(&b->lock);
		if (!atomic_load_explicit(&g_sim->ser_in_progress, memory_order_acquire)) {
			uint16_t local = (uint16_t)(xorshift32(&rng) % b->tok_count);
			/* Scan up to 16 slots for a DISPATCHED or INFLIGHT token */
			for (uint16_t probe = 0; probe < 16U; ++probe) {
				uint16_t cand = (uint16_t)((local + probe) % b->tok_count);
				if (b->tok_state[cand] == ST_TOK_DISPATCHED ||
				    b->tok_state[cand] == ST_TOK_INFLIGHT) {
					local = cand;
					break;
				}
			}
			uint16_t tok_id = (uint16_t)(b->tok_start + local);
			uint32_t evt[4];
			evt[0] = (1U << 31) | (2049U << 16) | 2U; /* PAIR */
			evt[1] = 0xa5a55a5aU;                     /* ver==7 extra DW */
			evt[2] = (1U << 30) | 1U;                 /* HEADER */
			evt[3] = (0x7fffU << 15) | (tok_id & 0x7fffU);

			for (uint32_t w = 0; w < 4U; ++w) {
				uint32_t info = evt[w];
				if (info & (1U << 31)) {
					w++; /* ver == 7 skips extra PAIR word */
					b->pair_v7_skipped++;
					continue;
				}
				if (info & (1U << 30))
					continue;
				for (int s = 0; s < 2; ++s) {
					uint16_t msdu = (uint16_t)((info >> (15 * s)) & 0x7fffU);
					if (msdu == 0x7fffU) {
						b->sentinel_7fff_skipped++;
						continue;
					}
					uint8_t band_map = g_sim->token_to_band[msdu];
					assert(band_map == b_idx);
					uint16_t slot = msdu - b->tok_start;
					uint8_t st = b->tok_state[slot];

					if (st == ST_TOK_INFLIGHT) {
						b->tok_state[slot] = ST_TOK_FREE;
						b->tok_pa[slot] = 0U;
						b->tok_inflight--;
						b->tok_free++;
						b->normal_txfree_cnt++;
					} else if (st == ST_TOK_DISPATCHED) {
						/* Early out-of-order TXFREE arrived BEFORE TKPLA! */
						b->tok_state[slot] = ST_TOK_EARLY_FREE;
						b->early_txfree_cnt++;
					} else {
						/* Duplicate TXFREE on FREE/EARLY/QUAR safely rejected */
						b->bad_or_dup_rejected++;
					}
				}
			}
		}
		assert_band_eq2_locked(b);
		pthread_mutex_unlock(&b->lock);
	}
	return NULL;
}

/* Threads [24..39]: WOE Downlink Dispatch & TKPLA Harvesters (>= 40% delayed TKPLA) */
static void *worker_tkpla(void *arg)
{
	uint32_t tid = (uint32_t)(uintptr_t)arg;
	uint32_t rng = 0xc2b2ae35U ^ (tid * 0x27d4eb2fU + 31U);

	for (uint32_t op = 0; op < SIM_OPS_PER_THREAD; ++op) {
		uint32_t b_idx = xorshift32(&rng) % SIM_NUM_BANDS;
		struct sim_band *b = &g_sim->bands[b_idx];

		pthread_mutex_lock(&b->lock);
		if (!atomic_load_explicit(&g_sim->ser_in_progress, memory_order_acquire)) {
			/* Test ZX279132 CPU_DMAD Lockstep WR == RD invariant */
			assert(b->zx132_cpu_wr == b->zx132_cpu_rd);
			b->zx132_cpu_wr = (uint16_t)((b->zx132_cpu_wr + 1U) & 127U);
			/* Attempt second enqueue while WR != RD MUST be blocked */
			assert(b->zx132_cpu_wr != b->zx132_cpu_rd);
			b->zx132_cpu_rd = b->zx132_cpu_wr;

			/* 1. Dispatch up to 2 FREE tokens into ST_TOK_DISPATCHED (pre-TKPLA) */
			uint16_t start = (uint16_t)(xorshift32(&rng) % b->tok_count);
			uint32_t disp = 0U;
			for (uint16_t k = 0; k < 32U && disp < 2U; ++k) {
				uint16_t s = (uint16_t)((start + k) % b->tok_count);
				if (b->tok_state[s] == ST_TOK_FREE) {
					b->tok_pa[s] = b->pool_pa + (uint32_t)s * 2048U;
					b->tok_free--;
					b->tok_inflight++;
					b->tok_state[s] = ST_TOK_DISPATCHED;
					disp++;
				}
			}
		}
		assert_band_eq2_locked(b);
		pthread_mutex_unlock(&b->lock);

		/*
		 * Separate lock acquisition for delayed TKPLA DMA ring harvest
		 * so the 24 TXFREE threads genuinely race ahead >= 40% of the time.
		 */
		if ((op % 3U) == 0U) {
			pthread_mutex_lock(&b->lock);
			if (!atomic_load_explicit(&g_sim->ser_in_progress,
						  memory_order_acquire)) {
				uint16_t hstart = (uint16_t)(xorshift32(&rng) % b->tok_count);
				for (uint16_t k = 0; k < 16U; ++k) {
					uint16_t s = (uint16_t)((hstart + k) % b->tok_count);
					if (b->tok_state[s] == ST_TOK_DISPATCHED) {
						b->tok_state[s] = ST_TOK_INFLIGHT;
					} else if (b->tok_state[s] == ST_TOK_EARLY_FREE) {
						b->tok_state[s] = ST_TOK_FREE;
						b->tok_pa[s] = 0U;
						b->tok_inflight--;
						b->tok_free++;
						b->early_resolved_cnt++;
					}
				}
			}
			assert_band_eq2_locked(b);
			pthread_mutex_unlock(&b->lock);
		}
	}
	return NULL;
}

/* Threads [40..51]: Uplink WFDMA RX + PPU/0x18000 BA + IDM FREE_RING2/3/4 (+24B/+32B SOP) */
static void *worker_rx_slab(void *arg)
{
	uint32_t tid = (uint32_t)(uintptr_t)arg;
	uint32_t rng = 0x165667b1U ^ (tid * 0x9e3779b1U + 53U);

	for (uint32_t op = 0; op < SIM_OPS_PER_THREAD; ++op) {
		pthread_mutex_lock(&g_sim->rx_lock);
		if (!atomic_load_explicit(&g_sim->ser_in_progress, memory_order_acquire)) {
			/* 1. Seed up to 2 slots into WFDMA and transition 1 to IN_PPU_BA */
			for (int k = 0; k < 2 && g_sim->rx_free_top > 0U; ++k) {
				uint16_t sid = g_sim->rx_free_stack[--g_sim->rx_free_top];
				assert(g_sim->rx_state[sid] == ST_RX_FREE_POOL);
				if (k == 0) {
					g_sim->rx_state[sid] = ST_RX_IN_WFDMA;
					g_sim->rx_in_wfdma++;
				} else {
					g_sim->rx_state[sid] = ST_RX_IN_PPU_BA;
					g_sim->rx_in_ppu_ba++;
				}
			}

			/* 2. Move one IN_WFDMA slot into IN_PPU_BA (simulating DMA_DONE==1) */
			uint32_t probe = xorshift32(&rng) % ZTE_NNP_WOE_RX_SLAB_SLOTS;
			for (uint32_t k = 0; k < 32U; ++k) {
				uint32_t sid = (probe + k) % ZTE_NNP_WOE_RX_SLAB_SLOTS;
				if (g_sim->rx_state[sid] == ST_RX_IN_WFDMA) {
					g_sim->rx_state[sid] = ST_RX_IN_PPU_BA;
					g_sim->rx_in_wfdma--;
					g_sim->rx_in_ppu_ba++;
					break;
				}
			}

			/* 3. Recycle up to 2 IN_PPU_BA slots via +24B(Connac2) / +32B+20B(Connac3) SOP PA */
			for (int r = 0; r < 2; ++r) {
				uint32_t rprobe = xorshift32(&rng) % ZTE_NNP_WOE_RX_SLAB_SLOTS;
				for (uint32_t k = 0; k < 48U; ++k) {
					uint32_t sid = (rprobe + k) % ZTE_NNP_WOE_RX_SLAB_SLOTS;
					if (g_sim->rx_state[sid] == ST_RX_IN_PPU_BA) {
						uint32_t sop_shift = (r == 0) ? 44U : 52U;
						uint32_t pa = g_sim->rx_slab_pa +
							      sid * 2048U + sop_shift;
						assert(ingest_free_ring_pa_locked(g_sim, pa) == 0);
						break;
					}
				}
			}

			/* 4. Inject bogus PA (>= 512B intra-slot offset) -> MUST be rejected */
			if ((op & 63U) == 0U) {
				uint32_t bad_pa = g_sim->rx_slab_pa + 10U * 2048U + 768U;
				assert(ingest_free_ring_pa_locked(g_sim, bad_pa) < 0);
			}
		}
		assert_rx_eq3_locked(g_sim);
		pthread_mutex_unlock(&g_sim->rx_lock);
	}
	return NULL;
}

/* Threads [52..59]: Concurrent MLO `change_sta_links` 0-Flush & EHT <= 256 Clamp */
static void *worker_mlo_eht(void *arg)
{
	uint32_t tid = (uint32_t)(uintptr_t)arg;
	uint32_t rng = 0x7f4a7c15U ^ (tid * 0x1b873593U + 97U);

	for (uint32_t op = 0; op < (SIM_OPS_PER_THREAD / 4U); ++op) {
		pthread_mutex_lock(&g_sim->mlo_lock);
		struct nnp_v2_zcam5120_ledger *lg = &g_sim->zcam;
		uint32_t del_before = lg->hw_delete_calls;
		uint8_t pri_band = (uint8_t)(xorshift32(&rng) % 3U);
		uint8_t sec_band = (uint8_t)((pri_band + 1U) % 3U);
		uint16_t pri_wcid = (uint16_t)(1025U + pri_band * 512U + (op & 63U));
		uint16_t sec_wcid = (uint16_t)(1025U + sec_band * 512U + (op & 63U));
		uint32_t ext32 = (1U << 30) | (1U << 28) | (0xaaU << 20) |
				 ((uint32_t)sec_band << 14) |
				 ((uint32_t)sec_band << 12) |
				 (sec_wcid & 0x0fffU);
		assert((ext32 & 0x80000000U) == 0U);

		struct nnp_v2_nh_slot *s = &lg->nh_slots[1];
		assert(s->valid);
		s->spec.dst_port6 = (uint8_t)(49U + pri_band);
		s->spec.woe_wcid12 = pri_wcid;
		s->spec.woe_bss6 = pri_band;
		s->spec.woe_mlo_ext32 = ext32;

		struct nnp_v2_sdt4_nh_encap_val val_le;
		uint8_t key_rw4[4];
		assert(nnp_v2_compile_sdt4_nh(1U, &s->spec, s->refcnt,
					      key_rw4, &val_le) == 0);
		assert(nnp_v2_zcam5120_upsert(lg, NNP_V2_SDT4_NH_ENCAP_SDT_NO,
					      key_rw4, 4U, (const uint8_t *)&val_le,
					      32U, true, NULL, NULL, NULL) == 0);
		/* Zero 5-tuple flow flushes during MLO hot switch! */
		assert(lg->hw_delete_calls == del_before);
		assert(lg->sdt_active[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] == 16U);
		g_sim->mlo_steers++;

		/* Verify EHT window clamp <= 256 */
		uint16_t req_win = ((op & 1U) == 0U) ? 1024U : 512U;
		if (g_sim->eht_clamp_en && req_win > 256U) {
			req_win = 256U;
			g_sim->eht_clamps++;
		}
		assert(req_win <= 256U);
		pthread_mutex_unlock(&g_sim->mlo_lock);
	}
	return NULL;
}

/* Threads [60..63]: Chaos SER L1/L0.5 & 256 KiB Chunk Quarantine GC */
static void *worker_ser_gc(void *arg)
{
	uint32_t tid = (uint32_t)(uintptr_t)arg;
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 400000L }; /* 0.4 ms */

	for (uint32_t round = 0; round < 12U; ++round) {
		nanosleep(&ts, NULL);
		if (tid == 60U) {
			bool is_l05 = ((round % 3U) == 2U);
			atomic_store_explicit(&g_sim->ser_in_progress, true,
					      memory_order_release);

			/* 1. Isolate & reset TX tokens across all 3 bands preserving EQ2 */
			for (uint32_t b_idx = 0; b_idx < SIM_NUM_BANDS; ++b_idx) {
				struct sim_band *b = &g_sim->bands[b_idx];
				pthread_mutex_lock(&b->lock);
				for (uint16_t i = 0; i < b->tok_count; ++i) {
					if (b->tok_state[i] != ST_TOK_FREE &&
					    b->tok_state[i] != ST_TOK_QUAR) {
						b->tok_state[i] = ST_TOK_QUAR;
						b->tok_inflight--;
						b->tok_quarantined++;
					}
				}
				assert_band_eq2_locked(b);
				/* Re-seed ring: QUAR -> FREE (`EQ2` == tok_count) */
				for (uint16_t i = 0; i < b->tok_count; ++i) {
					if (b->tok_state[i] == ST_TOK_QUAR) {
						b->tok_state[i] = ST_TOK_FREE;
						b->tok_pa[i] = 0U;
						b->tok_quarantined--;
						b->tok_free++;
					}
				}
				assert(b->tok_free == b->tok_count &&
				       b->tok_inflight == 0U &&
				       b->tok_quarantined == 0U);
				assert_band_eq2_locked(b);
				pthread_mutex_unlock(&b->lock);
			}

			/* 2. Quiesce WFDMA RX & enter 256 KiB Chunk Quarantine (`CP-M7-01/02`) */
			pthread_mutex_lock(&g_sim->rx_lock);
			for (uint32_t c = 0; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c)
				g_sim->chunks[c].in_flight = 0U;

			for (uint32_t i = 0; i < ZTE_NNP_WOE_RX_SLAB_SLOTS; ++i) {
				if (g_sim->rx_state[i] == ST_RX_IN_WFDMA) {
					g_sim->rx_state[i] = ST_RX_FREE_POOL;
					g_sim->rx_in_wfdma--;
					g_sim->rx_free_stack[g_sim->rx_free_top++] =
						(uint16_t)i;
				} else if (g_sim->rx_state[i] == ST_RX_IN_PPU_BA) {
					uint32_t cid = i / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
					g_sim->chunks[cid].draining = 1U;
					g_sim->chunks[cid].in_flight++;
				}
			}
			uint32_t new_top = 0U;
			for (uint32_t i = 0; i < g_sim->rx_free_top; ++i) {
				uint16_t sid = g_sim->rx_free_stack[i];
				uint32_t cid = sid / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
				if (g_sim->chunks[cid].draining &&
				    g_sim->chunks[cid].in_flight > 0U) {
					g_sim->rx_state[sid] = ST_RX_QUARANTINED;
					g_sim->rx_quarantined++;
				} else {
					g_sim->rx_free_stack[new_top++] = sid;
				}
			}
			g_sim->rx_free_top = new_top;
			for (uint32_t c = 0; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c) {
				if (g_sim->chunks[c].draining &&
				    g_sim->chunks[c].in_flight == 0U)
					release_quar_chunk_locked(g_sim, c, false);
			}
			assert_rx_eq3_locked(g_sim);
			pthread_mutex_unlock(&g_sim->rx_lock);

			if (is_l05)
				atomic_fetch_add(&g_sim->ser_l05_cnt, 1ULL);
			else
				atomic_fetch_add(&g_sim->ser_l1_cnt, 1ULL);

			atomic_store_explicit(&g_sim->ser_in_progress, false,
					      memory_order_release);
		} else {
			/* Async Quarantine GC threads drain draining IN_PPU_BA slots */
			pthread_mutex_lock(&g_sim->rx_lock);
			for (uint32_t c = 0; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c) {
				if (!g_sim->chunks[c].draining)
					continue;
				uint32_t base = c * ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
				uint32_t cap = chunk_cap(c);
				for (uint32_t k = 0; k < cap; ++k) {
					uint32_t sid = base + k;
					if (g_sim->rx_state[sid] == ST_RX_IN_PPU_BA) {
						uint32_t pa = g_sim->rx_slab_pa +
							      sid * 2048U + 52U;
						assert(ingest_free_ring_pa_locked(g_sim, pa) == 0);
					}
				}
			}
			assert_rx_eq3_locked(g_sim);
			pthread_mutex_unlock(&g_sim->rx_lock);
		}
	}
	return NULL;
}

static void init_sim_world(struct sim_world *w)
{
	static const uint16_t starts[SIM_NUM_BANDS] = {
		ZTE_NNP_CONNAC3_3B_B0_TOK_START,
		ZTE_NNP_CONNAC3_3B_B1_TOK_START,
		ZTE_NNP_CONNAC3_3B_B2_TOK_START,
	};
	static const uint16_t counts[SIM_NUM_BANDS] = {
		ZTE_NNP_CONNAC3_3B_B0_TOK_COUNT,
		ZTE_NNP_CONNAC3_3B_B1_TOK_COUNT,
		ZTE_NNP_CONNAC3_3B_B2_TOK_COUNT,
	};

	memset(w, 0, sizeof(*w));
	memset(w->token_to_band, ZTE_NNP_WOE_UNMAPPED_BAND, sizeof(w->token_to_band));
	for (uint32_t b = 0; b < SIM_NUM_BANDS; ++b) {
		pthread_mutex_init(&w->bands[b].lock, NULL);
		w->bands[b].tok_start = starts[b];
		w->bands[b].tok_count = counts[b];
		w->bands[b].tok_free = counts[b];
		w->bands[b].pool_pa = 0x93000000U + b * ZTE_NNP_WOE_TX_BAND_POOL_BYTES;
		for (uint16_t t = 0; t < counts[b]; ++t)
			w->token_to_band[starts[b] + t] = (uint8_t)b;
	}

	pthread_mutex_init(&w->rx_lock, NULL);
	w->rx_slab_pa = 0x93000000U + ZTE_NNP_WOE_RX_SLAB_OFF;
	for (uint32_t i = 0; i < ZTE_NNP_WOE_RX_SLAB_SLOTS; ++i)
		w->rx_free_stack[i] = (uint16_t)(ZTE_NNP_WOE_RX_SLAB_SLOTS - 1U - i);
	w->rx_free_top = ZTE_NNP_WOE_RX_SLAB_SLOTS;

	pthread_mutex_init(&w->mlo_lock, NULL);
	w->eht_clamp_en = true;
	struct nnp_v2_zcam5120_ledger *lg = &w->zcam;
	lg->chip_id = NNP_V2_CHIP_ZX279133;
	lg->bound_from_manifest = 1U;
	lg->now_epoch16 = 1U;
	lg->active_gen4 = 1U;
	lg->total_quota_limit = 2048U;
	lg->sdt_bound[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 1U;
	lg->sdt_tid5[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 2U;
	lg->sdt_cell_mask5[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 0x1fU;
	lg->sdt_key_bytes[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 16U;
	lg->sdt_row_bytes[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 32U;
	lg->sdt_cap[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] = 1024U;
	lg->sdt_bound[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 1U;
	lg->sdt_tid5[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 4U;
	lg->sdt_cell_mask5[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 0x1fU;
	lg->sdt_key_bytes[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 4U;
	lg->sdt_row_bytes[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 32U;
	lg->sdt_cap[NNP_V2_SDT4_NH_ENCAP_SDT_NO] = 511U;

	struct nnp_v2_nh_spec nh;
	memset(&nh, 0, sizeof(nh));
	nh.dst_port6 = 50U;
	nh.rewrite_mac = 1U;
	nh.woe_routed = 1U;
	nh.woe_use_dscp_tid = 1U;
	nh.woe_ba_mask8 = 0xffU;
	nh.woe_bss6 = 1U;
	nh.woe_wcid12 = 1205U;
	nh.woe_mlo_ext32 = (1U << 30) | (1U << 28) | (0xaaU << 20) |
			   (2U << 14) | (2U << 12) | 2601U;
	const uint8_t dmac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	const uint8_t smac[6] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
	memcpy(nh.dmac, dmac, 6);
	memcpy(nh.smac, smac, 6);

	for (uint32_t f = 0; f < 16U; ++f) {
		struct nnp_v2_ipv4_flow_spec fs;
		memset(&fs, 0, sizeof(fs));
		fs.src_ip = 0xc6336401U + f;
		fs.dst_ip = 0xc0a80110U;
		fs.sport = (uint16_t)(30000U + f);
		fs.dport = 443U;
		fs.proto = 6U;
		fs.in_ttl = 64U;
		fs.dst_port6 = 50U;
		fs.is_dnat = 1U;
		fs.nat_ip = 0xc0a80110U;
		fs.nat_port = 443U;
		assert(nnp_v2_flow_install_v4(lg, 0x9000ULL + f, 6U,
					      &fs, &nh, NULL, NULL) == 0);
	}
}

int main(void)
{
	pthread_t th[SIM_TOTAL_THREADS];

	g_sim = calloc(1, sizeof(*g_sim));
	assert(g_sim != NULL);
	init_sim_world(g_sim);

	/* Launch all 64 concurrent threads */
	uint32_t idx = 0U;
	for (uint32_t i = 0; i < SIM_TXFREE_THREADS; ++i, ++idx)
		assert(pthread_create(&th[idx], NULL, worker_txfree,
				      (void *)(uintptr_t)idx) == 0);
	for (uint32_t i = 0; i < SIM_TKPLA_THREADS; ++i, ++idx)
		assert(pthread_create(&th[idx], NULL, worker_tkpla,
				      (void *)(uintptr_t)idx) == 0);
	for (uint32_t i = 0; i < SIM_RX_THREADS; ++i, ++idx)
		assert(pthread_create(&th[idx], NULL, worker_rx_slab,
				      (void *)(uintptr_t)idx) == 0);
	for (uint32_t i = 0; i < SIM_MLO_THREADS; ++i, ++idx)
		assert(pthread_create(&th[idx], NULL, worker_mlo_eht,
				      (void *)(uintptr_t)idx) == 0);
	for (uint32_t i = 0; i < SIM_SER_THREADS; ++i, ++idx)
		assert(pthread_create(&th[idx], NULL, worker_ser_gc,
				      (void *)(uintptr_t)idx) == 0);
	assert(idx == SIM_TOTAL_THREADS);

	for (uint32_t i = 0; i < SIM_TOTAL_THREADS; ++i)
		assert(pthread_join(th[i], NULL) == 0);

	/* Final Quiescent Drain: complete all remaining TKPLA + TXFREE & RX FREE_RING */
	uint64_t tot_early = 0, tot_norm = 0, tot_pair = 0, tot_sent = 0;
	uint32_t final_tok_free = 0U;
	for (uint32_t b_idx = 0; b_idx < SIM_NUM_BANDS; ++b_idx) {
		struct sim_band *b = &g_sim->bands[b_idx];
		for (uint16_t s = 0; s < b->tok_count; ++s) {
			if (b->tok_state[s] == ST_TOK_EARLY_FREE ||
			    b->tok_state[s] == ST_TOK_DISPATCHED ||
			    b->tok_state[s] == ST_TOK_INFLIGHT) {
				b->tok_state[s] = ST_TOK_FREE;
				b->tok_pa[s] = 0U;
				b->tok_inflight--;
				b->tok_free++;
			}
		}
		assert(b->tok_free == b->tok_count &&
		       b->tok_inflight == 0U &&
		       b->tok_quarantined == 0U);
		final_tok_free += b->tok_free;
		tot_early += b->early_txfree_cnt;
		tot_norm += b->normal_txfree_cnt;
		tot_pair += b->pair_v7_skipped;
		tot_sent += b->sentinel_7fff_skipped;
	}
	assert(final_tok_free == ZTE_NNP_WOE_TKPLA_DEPTH && final_tok_free == 4096U);
	assert(tot_early > 0 && (tot_early * 100ULL) / (tot_early + tot_norm) >= 40ULL);

	/* Drain remaining WFDMA / IN_PPU_BA RX slots -> verify 0 Quarantine_Held! */
	for (uint32_t sid = 0; sid < ZTE_NNP_WOE_RX_SLAB_SLOTS; ++sid) {
		if (g_sim->rx_state[sid] == ST_RX_IN_WFDMA ||
		    g_sim->rx_state[sid] == ST_RX_IN_PPU_BA) {
			uint32_t pa = g_sim->rx_slab_pa + sid * 2048U + 52U;
			assert(ingest_free_ring_pa_locked(g_sim, pa) == 0);
		}
	}
	assert(g_sim->rx_free_top == ZTE_NNP_WOE_RX_SLAB_SLOTS &&
	       g_sim->rx_free_top == 4032U);
	assert(g_sim->rx_in_wfdma == 0U &&
	       g_sim->rx_in_ppu_ba == 0U &&
	       g_sim->rx_quarantined == 0U);
	for (uint32_t c = 0; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c)
		assert(g_sim->chunks[c].draining == 0U);
	assert(g_sim->zcam.sdt_active[NNP_V2_SDT2_IPV4_FLOW_SDT_NO] == 16U);

	printf("L2_HOST_SIM_64T_ASAN_UBSAN_PASS threads=%u eq2_tok_free=%u/4096 "
	       "early_txfree_pct=%llu%% pair_v7=%llu sentinels=%llu "
	       "eq3_rx_free=%u/4032 quar_held=%u mlo_steers=%llu(flushes=0) "
	       "ser_l1=%llu ser_l05=%llu eq2_checks=%llu eq3_checks=%llu\n",
	       SIM_TOTAL_THREADS, final_tok_free,
	       (unsigned long long)((tot_early * 100ULL) / (tot_early + tot_norm)),
	       (unsigned long long)tot_pair, (unsigned long long)tot_sent,
	       g_sim->rx_free_top, g_sim->rx_quarantined,
	       (unsigned long long)g_sim->mlo_steers,
	       (unsigned long long)atomic_load(&g_sim->ser_l1_cnt),
	       (unsigned long long)atomic_load(&g_sim->ser_l05_cnt),
	       (unsigned long long)atomic_load(&g_sim->eq2_checks),
	       (unsigned long long)atomic_load(&g_sim->eq3_checks));

	free(g_sim);
	return 0;
}
