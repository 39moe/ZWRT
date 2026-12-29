// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_woe_rx.c — `M4/M7` Zero-CPU Hardware RX Datapath, `4032 x 2 KiB RX_SLAB`
 * Static Pool, `WFDMA RX4/RX5` Direct-WFDMA Seeding, `IDM FREE_RING2/3/4`
 * (`__be32`) Batch Zero-Copy Recycler, `31 x 256 KiB` (+ `128 KiB` tail) SER
 * Chunk Quarantine GC, and `EQ3` Slab Conservation Ledger.
 *
 * Silicon Laws & Anti-Hallucination Invariants:
 *   - `EQ3`: `rx_free_top + rx_in_wfdma + rx_in_ppu_ba + rx_quarantined_slots`
 *     equals `ledger.rx_slab_slots` (`4032` on `32 MiB ZX279133`) at all times.
 *   - `CP-M4-01`: Per-band initial `WFDMA RX` pre-seed caps cleanly to
 *     `min(depth - 1, total_slots / active_bands)`.
 *   - `CP-M4-02`: `IDM FREE_RING2/3/4` (`__be32`) PAs are canonicalized via
 *     `slot_id = (pa - rx_slab_pa) >> 11` with `(pa & 0x7ff) < 512` SOP check.
 *   - `CP-M7-01`: `zte_nnp_woe_rx_band_quiesce()` syncs `DMA_DONE == 1` WFDMA
 *     descriptors to `IN_PPU_BA` FIRST so frames already DMA'd into PPU/Reorder
 *     are never prematurely pushed back onto `rx_free_stack`.
 *   - `CP-M7-02`: `zte_nnp_woe_rx_enter_ser_quarantine()` isolates every `256 KiB`
 *     chunk holding `IN_PPU_BA` slots (evicting sibling `FREE_POOL` slots of that
 *     chunk into `QUARANTINED`), and `zte_nnp_woe_ser_quar_gc_work_fn()` drains
 *     `FREE_RING2/3/4` + releases all chunks within `<= 500 ms` idle (`AC-15`).
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/types.h>
#include <asm/byteorder.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "zte_nnp_woe_core.h"

#define ZTE_WFDMA_RING_CIDX_OFF		0x08U
#define ZTE_WFDMA_RING_DIDX_OFF		0x0cU
#define ZTE_RX_RECYCLE_BATCH		32U  /* 128 B on stack (< 512 B .su gate) */
#define ZTE_SER_QUAR_TIMEOUT_MS		450U /* Guarantees <= 500 ms full idle drain */

void zte_nnp_woe_rx_slab_init(struct zte_nnp_woe_dev *w)
{
	unsigned long flags;
	u32 total, i;

	if (!w)
		return;
	total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	memset(w->rx_slot_state, ZTE_RX_SLOT_FREE_POOL, sizeof(w->rx_slot_state));
	memset(w->rx_slot_band, ZTE_NNP_WOE_UNMAPPED_BAND, sizeof(w->rx_slot_band));
	memset(w->quar_chunks, 0, sizeof(w->quar_chunks));

	for (i = 0U; i < total; ++i)
		w->rx_free_stack[i] = (u16)(total - 1U - i);

	w->rx_free_top = total;
	w->rx_in_wfdma = 0U;
	w->rx_in_ppu_ba = 0U;
	w->rx_quarantined_slots = 0U;
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
}

static inline u32 zte_rx_chunk_capacity(u32 total_slots, u32 chunk_id)
{
	u32 base_slot = chunk_id * ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;

	if (base_slot >= total_slots)
		return 0U;
	return min_t(u32, ZTE_NNP_WOE_QUAR_CHUNK_SLOTS, total_slots - base_slot);
}

/* Caller holds `w->rx_slab_lock` */
static void zte_rx_release_chunk_locked(struct zte_nnp_woe_dev *w,
					u32 total, u32 chunk_id,
					bool reclaim_stranded_ppu)
{
	u32 c_start = chunk_id * ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
	u32 c_cnt = zte_rx_chunk_capacity(total, chunk_id);
	u32 k;

	w->quar_chunks[chunk_id].draining = 0U;
	w->quar_chunks[chunk_id].in_flight_slots = 0U;
	w->quar_chunks[chunk_id].drain_cycles++;
	w->ser_quar_chunk_releases++;

	for (k = 0U; k < c_cnt; ++k) {
		u32 sid = c_start + k;
		u8 st = w->rx_slot_state[sid];

		if (st == ZTE_RX_SLOT_QUARANTINED) {
			w->rx_slot_state[sid] = ZTE_RX_SLOT_FREE_POOL;
			w->rx_slot_band[sid] = ZTE_NNP_WOE_UNMAPPED_BAND;
			if (w->rx_quarantined_slots > 0U)
				w->rx_quarantined_slots--;
			w->rx_free_stack[w->rx_free_top++] = (u16)sid;
		} else if (reclaim_stranded_ppu &&
			   st == ZTE_RX_SLOT_IN_PPU_BA) {
			w->rx_slot_state[sid] = ZTE_RX_SLOT_FREE_POOL;
			w->rx_slot_band[sid] = ZTE_NNP_WOE_UNMAPPED_BAND;
			if (w->rx_in_ppu_ba > 0U)
				w->rx_in_ppu_ba--;
			w->rx_free_stack[w->rx_free_top++] = (u16)sid;
			w->ser_quar_timeout_releases++;
		}
	}
}

/* Caller holds `w->rx_slab_lock` */
static void zte_rx_sync_hw_consumed_locked(struct zte_nnp_woe_band_ctx *bc,
					   bool full_sweep)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	struct zte_nnp_wfdma_desc *descs = bc->wfdma_rx_desc_va;
	u32 total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);
	u16 depth = bc->rx_ring_depth;
	u16 i, hw_rd, steps;

	if (!descs || !depth || !bc->rx_seeded)
		return;

	if (!full_sweep && w->regs) {
		if (!w->is_zx279132) {
			hw_rd = (u16)(readl(w->regs +
					    ZX133_WOE_RX_DESC_Q_RD(bc->hw_ring_idx)) %
				      depth);
		} else {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

			hw_rd = (u16)(readl(w->regs + cbase +
					    ZX132_WOE_RX_DESC_Q_RD) % depth);
		}

		for (steps = 0U; bc->rx_sync_idx != hw_rd && steps < depth;
		     ++steps) {
			u16 idx = bc->rx_sync_idx;
			u32 pa = le32_to_cpu(READ_ONCE(descs[idx].buf0));

			if (pa >= w->ledger.rx_slab_pa &&
			    pa < w->ledger.rx_slab_pa +
				  total * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES) {
				u32 slot_id = (pa - w->ledger.rx_slab_pa) >> 11;

				if (w->rx_slot_state[slot_id] ==
				    ZTE_RX_SLOT_IN_WFDMA) {
					w->rx_slot_state[slot_id] =
						ZTE_RX_SLOT_IN_PPU_BA;
					if (w->rx_in_wfdma > 0U)
						w->rx_in_wfdma--;
					w->rx_in_ppu_ba++;
				}
			}
			WRITE_ONCE(descs[idx].buf0, cpu_to_le32(0U));
			WRITE_ONCE(descs[idx].ctrl,
				   cpu_to_le32(ZTE_WFDMA_CTL_DMA_DONE));
			bc->rx_sync_idx = (u16)((idx + 1U) % depth);
		}
		if (w->is_zx279132) {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

			writel((u32)hw_rd,
			       w->regs + cbase + ZX132_WOE_RX_DESC_Q_CPU_RD_PTR);
		}
		return;
	}

	for (i = 0U; i < depth; ++i) {
		u32 ctrl = le32_to_cpu(READ_ONCE(descs[i].ctrl));
		u32 pa;
		u32 slot_id;

		if (!(ctrl & ZTE_WFDMA_CTL_DMA_DONE))
			continue;
		pa = le32_to_cpu(READ_ONCE(descs[i].buf0));
		if (pa < w->ledger.rx_slab_pa ||
		    pa >= w->ledger.rx_slab_pa +
			  total * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES)
			continue;
		slot_id = (pa - w->ledger.rx_slab_pa) >> 11;
		if (w->rx_slot_state[slot_id] == ZTE_RX_SLOT_IN_WFDMA) {
			w->rx_slot_state[slot_id] = ZTE_RX_SLOT_IN_PPU_BA;
			if (w->rx_in_wfdma > 0U)
				w->rx_in_wfdma--;
			w->rx_in_ppu_ba++;
			WRITE_ONCE(descs[i].buf0, cpu_to_le32(0U));
		}
	}
}

/* Caller holds `w->rx_slab_lock` */
static u32 zte_rx_refill_band_ring_locked(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	struct zte_nnp_wfdma_desc *descs = bc->wfdma_rx_desc_va;
	u16 depth = bc->rx_ring_depth;
	u16 idx, next;
	u32 refilled = 0U, steps;

	if (!descs || !depth || !bc->rx_seeded || READ_ONCE(w->ser_in_progress))
		return 0U;

	idx = bc->rx_fill_idx % depth;
	for (steps = 0U; steps < depth && w->rx_free_top > 0U; ++steps) {
		u16 slot_id;
		u32 pa;

		next = (u16)((idx + 1U) % depth);
		/* Keep 1 empty guard slot between `rx_fill_idx` and `rx_sync_idx` */
		if (next == bc->rx_sync_idx ||
		    READ_ONCE(descs[idx].buf0) != 0)
			break;

		slot_id = w->rx_free_stack[--w->rx_free_top];
		pa = w->ledger.rx_slab_pa +
		     (u32)slot_id * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;
		w->rx_slot_state[slot_id] = ZTE_RX_SLOT_IN_WFDMA;
		w->rx_slot_band[slot_id] = bc->band_idx;
		w->rx_in_wfdma++;

		WRITE_ONCE(descs[idx].buf0, cpu_to_le32(pa));
		WRITE_ONCE(descs[idx].buf1, cpu_to_le32(0U));
		WRITE_ONCE(descs[idx].info, cpu_to_le32(0U));
		wmb();
		WRITE_ONCE(descs[idx].ctrl,
			   cpu_to_le32((ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES &
					0x3fffU) <<
				       ZTE_WFDMA_CTL_SD_LEN0_SHIFT));

		idx = next;
		refilled++;
	}

	if (refilled > 0U) {
		bc->rx_fill_idx = idx;
		bc->rx_refilled_descs += refilled;
		wmb();
		(void)READ_ONCE(descs[0].ctrl);
		/*
		 * ONLY advance WFDMA RX4/RX5 CIDX here! `RX_DESC_Q_WR` tracks
		 * completed WFDMA `DIDX` frames forwarded to WOE, NOT empty
		 * refill descriptors!
		 */
		if (bc->wfdma_rx_regs)
			writel((u32)bc->rx_fill_idx,
			       bc->wfdma_rx_regs + ZTE_WFDMA_RING_CIDX_OFF);
	}
	return refilled;
}

/*
 * Forward MT7916 WFDMA RX `DIDX` completions (`DMA_DONE == 1`) into WOE
 * `RX_DESC_Q_WR`. Caller holds `w->rx_slab_lock`.
 */
static u32 zte_rx_forward_didx_locked(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	struct zte_nnp_wfdma_desc *descs = bc->wfdma_rx_desc_va;
	u16 depth = bc->rx_ring_depth;
	u32 didx, moved = 0U;
	u16 wr, steps;

	if (!descs || !depth || !bc->rx_seeded || !bc->started ||
	    !bc->wfdma_rx_regs || !w->regs || READ_ONCE(w->ser_in_progress))
		return 0U;

	didx = readl(bc->wfdma_rx_regs + ZTE_WFDMA_RING_DIDX_OFF);
	if (didx >= (u32)depth)
		return 0U;

	wr = bc->rx_woe_wr % depth;
	if (wr == (u16)didx) {
		bc->rx_ddone_wait_since_ns = 0ULL;
		return 0U;
	}

	rmb();
	for (steps = 0U; wr != (u16)didx && steps < depth; ++steps) {
		u32 ctrl = le32_to_cpu(READ_ONCE(descs[wr].ctrl));

		if (!(ctrl & ZTE_WFDMA_CTL_DMA_DONE)) {
			u64 now_ns = ktime_get_ns();

			bc->rx_ddone_wait_cnt++;
			if (!bc->rx_ddone_wait_since_ns) {
				bc->rx_ddone_wait_since_ns = now_ns;
			} else if (now_ns > bc->rx_ddone_wait_since_ns) {
				u32 wait_us = (u32)((now_ns -
						     bc->rx_ddone_wait_since_ns) /
						    1000ULL);

				if (wait_us > bc->rx_ddone_max_us)
					bc->rx_ddone_max_us = wait_us;
			}
			break;
		}
		bc->rx_ddone_wait_since_ns = 0ULL;
		wr = (u16)((wr + 1U) % depth);
		moved++;
	}

	if (moved > 0U) {
		bc->rx_woe_wr = wr;
		bc->rx_didx_fwd += moved;
		wmb();
		if (!w->is_zx279132) {
			writel((u32)wr,
			       w->regs + ZX133_WOE_RX_DESC_Q_WR(bc->hw_ring_idx));
		} else {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

			writel((u32)wr,
			       w->regs + cbase + ZX132_WOE_RX_DESC_Q_WR);
		}
	}
	return moved;
}

int zte_nnp_woe_rx_band_seed(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w;
	struct zte_nnp_wfdma_desc *descs;
	unsigned long flags;
	u32 total, share, seed_cnt, i;

	if (!bc || !bc->parent || !bc->rx_ring_ready ||
	    bc->rx_ring_depth < 4U || !bc->wfdma_rx_desc_va)
		return -EINVAL;
	w = bc->parent;
	descs = bc->wfdma_rx_desc_va;
	total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);
	if (total == 0U)
		return -ENOSPC;

	share = total / max_t(u32, w->active_num_bands, 1U);
	seed_cnt = min_t(u32, (u32)(bc->rx_ring_depth - 1U), share);
	if (seed_cnt == 0U)
		return -ENOSPC;

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	if (w->rx_free_top < seed_cnt)
		seed_cnt = w->rx_free_top;
	if (seed_cnt == 0U) {
		spin_unlock_irqrestore(&w->rx_slab_lock, flags);
		return -ENOSPC;
	}

	for (i = 0U; i < seed_cnt; ++i) {
		u16 slot_id = w->rx_free_stack[--w->rx_free_top];
		u32 pa = w->ledger.rx_slab_pa +
			 (u32)slot_id * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;

		w->rx_slot_state[slot_id] = ZTE_RX_SLOT_IN_WFDMA;
		w->rx_slot_band[slot_id] = bc->band_idx;
		w->rx_in_wfdma++;

		WRITE_ONCE(descs[i].buf0, cpu_to_le32(pa));
		WRITE_ONCE(descs[i].buf1, cpu_to_le32(0U));
		WRITE_ONCE(descs[i].info, cpu_to_le32(0U));
		WRITE_ONCE(descs[i].ctrl,
			   cpu_to_le32((ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES &
					0x3fffU) <<
				       ZTE_WFDMA_CTL_SD_LEN0_SHIFT));
	}
	for (i = seed_cnt; i < bc->rx_ring_depth; ++i) {
		WRITE_ONCE(descs[i].buf0, cpu_to_le32(0U));
		WRITE_ONCE(descs[i].buf1, cpu_to_le32(0U));
		WRITE_ONCE(descs[i].info, cpu_to_le32(0U));
		WRITE_ONCE(descs[i].ctrl, cpu_to_le32(ZTE_WFDMA_CTL_DMA_DONE));
	}
	bc->rx_sync_idx = 0U;
	bc->rx_woe_wr = 0U;
	bc->rx_fill_idx = (u16)(seed_cnt % bc->rx_ring_depth);
	bc->rx_irq_last_rd = 0U;
	bc->rx_irq_empty_streak = 0U;
	bc->rx_irq_throttled = false;
	bc->rx_seeded = true;
	wmb();
	(void)READ_ONCE(descs[0].ctrl);

	if (bc->wfdma_rx_regs) {
		writel(bc->wfdma_rx_desc_pa, bc->wfdma_rx_regs + 0x00U);
		writel((u32)bc->rx_ring_depth, bc->wfdma_rx_regs + 0x04U);
		writel(0U, bc->wfdma_rx_regs + ZTE_WFDMA_RING_DIDX_OFF);
		writel((u32)bc->rx_fill_idx,
		       bc->wfdma_rx_regs + ZTE_WFDMA_RING_CIDX_OFF);
	}
	if (w->regs) {
		/*
		 * `RX_DESC_Q_WR` starts at `0` (DIDX = 0, no completed frames yet).
		 * Completed WFDMA frames are forwarded via `zte_rx_forward_didx_locked`.
		 */
		if (!w->is_zx279132) {
			writel(0U,
			       w->regs + ZX133_WOE_RX_DESC_Q_RD(bc->hw_ring_idx));
			writel(0U,
			       w->regs + ZX133_WOE_RX_DESC_Q_WR(bc->hw_ring_idx));
		} else {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

			writel(0U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_CPU_RD_PTR);
			writel(0U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_WR);
		}
	}
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
	return 0;
}

void zte_nnp_woe_rx_band_quiesce(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w;
	struct zte_nnp_wfdma_desc *descs;
	unsigned long flags;
	u32 total, i;

	if (!bc || !bc->parent)
		return;
	w = bc->parent;
	descs = bc->wfdma_rx_desc_va;
	total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);

	/* Drain any batched punt-recycled PAs before quiescing `rx_slab_lock` */
	{
		u32 pas[ZTE_WOE_RX_PEND_BATCH];
		u16 n = 0U, k;

		spin_lock_irqsave(&bc->rx_pend_lock, flags);
		n = bc->rx_pend_cnt;
		if (n > 0U) {
			memcpy(pas, bc->rx_pend_pa, n * sizeof(pas[0]));
			bc->rx_pend_cnt = 0U;
		}
		spin_unlock_irqrestore(&bc->rx_pend_lock, flags);

		if (n > 0U) {
			spin_lock_irqsave(&w->rx_slab_lock, flags);
			zte_rx_sync_hw_consumed_locked(bc, false);
			for (k = 0U; k < n; ++k)
				(void)zte_nnp_woe_rx_ingest_free_pa_locked(
					w, bc->band_idx, pas[k]);
			spin_unlock_irqrestore(&w->rx_slab_lock, flags);
		}
	}

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	if (descs && bc->rx_seeded) {
		/*
		 * `CP-M7-01`: Sync all `DMA_DONE == 1` descriptors to `IN_PPU_BA`
		 * FIRST so already-DMA'd frames in flight inside PPU / `0x18000`
		 * BA reorder are NEVER prematurely returned to `rx_free_stack`!
		 */
		zte_rx_sync_hw_consumed_locked(bc, true);

		for (i = 0U; i < bc->rx_ring_depth; ++i) {
			u32 pa = le32_to_cpu(READ_ONCE(descs[i].buf0));

			WRITE_ONCE(descs[i].buf0, cpu_to_le32(0U));
			WRITE_ONCE(descs[i].ctrl,
				   cpu_to_le32(ZTE_WFDMA_CTL_DMA_DONE));
			if (pa >= w->ledger.rx_slab_pa &&
			    pa < w->ledger.rx_slab_pa +
				 total * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES) {
				u32 slot_id = (pa - w->ledger.rx_slab_pa) >> 11;

				if (w->rx_slot_state[slot_id] ==
				    ZTE_RX_SLOT_IN_WFDMA) {
					w->rx_slot_state[slot_id] =
						ZTE_RX_SLOT_FREE_POOL;
					w->rx_slot_band[slot_id] =
						ZTE_NNP_WOE_UNMAPPED_BAND;
					if (w->rx_in_wfdma > 0U)
						w->rx_in_wfdma--;
					w->rx_free_stack[w->rx_free_top++] =
						(u16)slot_id;
				}
			}
		}
	}
	bc->rx_seeded = false;
	bc->rx_fill_idx = 0U;
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
}

/*
 * `M7` `31 x 256 KiB` (+ `128 KiB` tail) Chunk Quarantine Entry (`CP-M7-02`):
 * Marks every `256 KiB` chunk holding `IN_PPU_BA` slots as `draining = 1` and
 * evicts sibling `FREE_POOL` slots of draining chunks into `ZTE_RX_SLOT_QUARANTINED`
 * so post-SER `rx_band_seed()` never allocates from a chunk with in-flight DMA.
 */
void zte_nnp_woe_rx_enter_ser_quarantine(struct zte_nnp_woe_dev *w)
{
	unsigned long flags;
	u32 total, i, c, new_top = 0U;
	bool any_draining = false;

	if (!w)
		return;
	total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	for (c = 0U; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c)
		w->quar_chunks[c].in_flight_slots = 0U;

	for (i = 0U; i < total; ++i) {
		if (w->rx_slot_state[i] == ZTE_RX_SLOT_IN_PPU_BA) {
			c = i / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
			if (c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS) {
				w->quar_chunks[c].draining = 1U;
				w->quar_chunks[c].in_flight_slots++;
				any_draining = true;
			}
		}
	}

	/* Evict `FREE_POOL` sibling slots of draining `256 KiB` chunks */
	for (i = 0U; i < w->rx_free_top; ++i) {
		u16 sid = w->rx_free_stack[i];

		c = (u32)sid / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
		if (c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS &&
		    w->quar_chunks[c].draining &&
		    w->quar_chunks[c].in_flight_slots > 0U) {
			w->rx_slot_state[sid] = ZTE_RX_SLOT_QUARANTINED;
			w->rx_quarantined_slots++;
		} else {
			w->rx_free_stack[new_top++] = sid;
		}
	}
	w->rx_free_top = new_top;

	/* Release any previously draining chunk whose `in_flight_slots` is now 0 */
	for (c = 0U; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c) {
		if (w->quar_chunks[c].draining &&
		    w->quar_chunks[c].in_flight_slots == 0U)
			zte_rx_release_chunk_locked(w, total, c, false);
	}

	if (any_draining) {
		w->ser_quar_deadline =
			jiffies + msecs_to_jiffies(ZTE_SER_QUAR_TIMEOUT_MS);
	}
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
}

int zte_nnp_woe_rx_ingest_free_pa_locked(struct zte_nnp_woe_dev *w,
					 u8 band_idx, u32 raw_pa)
{
	u32 total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);
	u32 slab_end = w->ledger.rx_slab_pa +
		       total * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;
	u32 slot_id, chunk_id;
	u8 st;

	if (raw_pa < w->ledger.rx_slab_pa || raw_pa >= slab_end ||
	    (raw_pa & (ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES - 1U)) >= 512U) {
		w->rx_bad_pa_drops++;
		return -ERANGE;
	}

	slot_id = (raw_pa - w->ledger.rx_slab_pa) >> 11;
	st = w->rx_slot_state[slot_id];
	if (st == ZTE_RX_SLOT_FREE_POOL || st == ZTE_RX_SLOT_QUARANTINED) {
		w->rx_bad_pa_drops++;
		return -EALREADY;
	}

	if (st == ZTE_RX_SLOT_IN_WFDMA) {
		if (w->rx_in_wfdma > 0U)
			w->rx_in_wfdma--;
	} else if (st == ZTE_RX_SLOT_IN_PPU_BA) {
		if (w->rx_in_ppu_ba > 0U)
			w->rx_in_ppu_ba--;
	}

	chunk_id = slot_id / ZTE_NNP_WOE_QUAR_CHUNK_SLOTS;
	if (chunk_id < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS &&
	    w->quar_chunks[chunk_id].draining) {
		w->rx_slot_state[slot_id] = ZTE_RX_SLOT_QUARANTINED;
		w->rx_quarantined_slots++;
		if (w->quar_chunks[chunk_id].in_flight_slots > 0U)
			w->quar_chunks[chunk_id].in_flight_slots--;
		if (w->quar_chunks[chunk_id].in_flight_slots == 0U)
			zte_rx_release_chunk_locked(w, total, chunk_id, false);
	} else {
		w->rx_slot_state[slot_id] = ZTE_RX_SLOT_FREE_POOL;
		w->rx_slot_band[slot_id] = ZTE_NNP_WOE_UNMAPPED_BAND;
		w->rx_free_stack[w->rx_free_top++] = (u16)slot_id;
	}

	if (band_idx < w->max_bands)
		w->bands[band_idx].rx_recycled_slots++;
	return 0;
}

void zte_nnp_woe_rx_recycle_direct_pa(struct zte_nnp_woe_dev *w,
				      u8 band_idx, u32 raw_pa)
{
	unsigned long flags;

	if (!w || band_idx >= w->max_bands)
		return;
	spin_lock_irqsave(&w->rx_slab_lock, flags);
	zte_rx_sync_hw_consumed_locked(&w->bands[band_idx], false);
	(void)zte_nnp_woe_rx_ingest_free_pa_locked(w, band_idx, raw_pa);
	(void)zte_rx_refill_band_ring_locked(&w->bands[band_idx]);
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
}

static u32 zte_rx_flush_pend_band(struct zte_nnp_woe_dev *w,
				  struct zte_nnp_woe_band_ctx *bc)
{
	u32 pas[ZTE_WOE_RX_PEND_BATCH];
	unsigned long flags;
	u16 n, i;

	spin_lock_irqsave(&bc->rx_pend_lock, flags);
	n = bc->rx_pend_cnt;
	if (n > 0U) {
		memcpy(pas, bc->rx_pend_pa, n * sizeof(pas[0]));
		bc->rx_pend_cnt = 0U;
	}
	spin_unlock_irqrestore(&bc->rx_pend_lock, flags);

	if (n == 0U)
		return 0U;

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	zte_rx_sync_hw_consumed_locked(bc, false);
	for (i = 0U; i < n; ++i)
		(void)zte_nnp_woe_rx_ingest_free_pa_locked(w, bc->band_idx,
							   pas[i]);
	(void)zte_rx_forward_didx_locked(bc);
	(void)zte_rx_refill_band_ring_locked(bc);
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);
	return n;
}

void zte_nnp_woe_rx_recycle_punt_pa(struct zte_nnp_woe_dev *w,
				    u8 band_idx, u32 raw_pa)
{
	struct zte_nnp_woe_band_ctx *bc;
	u32 pas[ZTE_WOE_RX_PEND_BATCH];
	unsigned long flags;
	u16 n = 0U, i;

	if (!w || band_idx >= w->max_bands)
		return;
	bc = &w->bands[band_idx];

	spin_lock_irqsave(&bc->rx_pend_lock, flags);
	if (bc->rx_pend_cnt < ZTE_WOE_RX_PEND_BATCH)
		bc->rx_pend_pa[bc->rx_pend_cnt++] = raw_pa;
	if (bc->rx_pend_cnt >= ZTE_WOE_RX_PEND_FLUSH_TH) {
		n = bc->rx_pend_cnt;
		memcpy(pas, bc->rx_pend_pa, n * sizeof(pas[0]));
		bc->rx_pend_cnt = 0U;
	}
	spin_unlock_irqrestore(&bc->rx_pend_lock, flags);

	if (n > 0U) {
		spin_lock_irqsave(&w->rx_slab_lock, flags);
		zte_rx_sync_hw_consumed_locked(bc, false);
		for (i = 0U; i < n; ++i)
			(void)zte_nnp_woe_rx_ingest_free_pa_locked(w, band_idx,
								   pas[i]);
		(void)zte_rx_forward_didx_locked(bc);
		(void)zte_rx_refill_band_ring_locked(bc);
		spin_unlock_irqrestore(&w->rx_slab_lock, flags);
	} else {
		zte_nnp_woe_rx_napi_schedule(w);
	}
}

u32 zte_nnp_woe_rx_poll_band(struct zte_nnp_woe_band_ctx *bc, u32 budget)
{
	u32 pas[ZTE_RX_RECYCLE_BATCH];
	struct zte_nnp_woe_dev *w;
	unsigned long flags;
	u32 total_popped = 0U;

	if (!bc || !bc->parent || !bc->parent->nnp_ops ||
	    !bc->parent->nnp_ops->tm_free_ring_poll || budget == 0U)
		return 0U;
	w = bc->parent;

	while (total_popped < budget) {
		u32 ask = min_t(u32, budget - total_popped, ZTE_RX_RECYCLE_BATCH);
		int n = w->nnp_ops->tm_free_ring_poll(bc->band_idx, pas, ask);
		int i;

		if (n <= 0)
			break;

		spin_lock_irqsave(&w->rx_slab_lock, flags);
		zte_rx_sync_hw_consumed_locked(bc, false);
		for (i = 0; i < n; ++i)
			(void)zte_nnp_woe_rx_ingest_free_pa_locked(
				w, bc->band_idx, pas[i]);
		(void)zte_rx_refill_band_ring_locked(bc);
		spin_unlock_irqrestore(&w->rx_slab_lock, flags);

		total_popped += (u32)n;
		if ((u32)n < ask)
			break;
	}
	return total_popped;
}

#define ZTE_WOE_132_RX_HEAL_MS		50U

irqreturn_t zte_nnp_woe_132_rx_irq_handler(int irq, void *data)
{
	struct zte_nnp_woe_band_ctx *bc = data;
	struct zte_nnp_woe_dev *w;
	unsigned long flags;
	u32 cbase, rd;

	if (!bc || !bc->parent || !bc->parent->regs || !bc->parent->is_zx279132)
		return IRQ_NONE;
	w = bc->parent;
	cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

	spin_lock_irqsave(&bc->rx_irq_lock, flags);
	if (unlikely(bc->rx_irq_throttled || !READ_ONCE(bc->started))) {
		writel(0U, w->regs + cbase + ZX132_WOE_RX_INT_CFG);
		writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		spin_unlock_irqrestore(&bc->rx_irq_lock, flags);
		return IRQ_HANDLED;
	}

	bc->rx_irq_cnt++;
	rd = readl(w->regs + cbase + ZX132_WOE_RX_DESC_Q_RD);
	writel(rd, w->regs + cbase + ZX132_WOE_RX_DESC_Q_CPU_RD_PTR);
	writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
	(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);

	if (rd != bc->rx_irq_last_rd) {
		bc->rx_irq_last_rd = rd;
		bc->rx_irq_empty_streak = 0U;
	} else if (++bc->rx_irq_empty_streak >= 2000U) {
		bc->rx_irq_throttled = true;
		bc->rx_irq_heals++;
		writel(0U, w->regs + cbase + ZX132_WOE_RX_INT_CFG);
		writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		if (!bc->rx_irq_disabled) {
			disable_irq_nosync((unsigned int)irq);
			bc->rx_irq_disabled = true;
		}
		dev_warn_ratelimited(w->dev,
				     "zx132 band%u rx irq storm guarded (rd=%u), re-arm in %ums\n",
				     bc->band_idx, rd, ZTE_WOE_132_RX_HEAL_MS);
		queue_delayed_work(system_percpu_wq, &bc->rx_irq_heal_work,
				   msecs_to_jiffies(ZTE_WOE_132_RX_HEAL_MS));
	}
	spin_unlock_irqrestore(&bc->rx_irq_lock, flags);

	zte_nnp_woe_rx_napi_schedule(w);
	return IRQ_HANDLED;
}

void zte_nnp_woe_132_rx_irq_heal_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_band_ctx *bc =
		container_of(to_delayed_work(work), struct zte_nnp_woe_band_ctx,
			     rx_irq_heal_work);
	struct zte_nnp_woe_dev *w = bc->parent;
	unsigned long flags;
	bool reenable;
	u32 cbase;

	if (!w || !w->regs || !w->is_zx279132)
		return;
	cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

	spin_lock_irqsave(&bc->rx_irq_lock, flags);
	bc->rx_irq_empty_streak = 0U;
	bc->rx_irq_throttled = false;
	writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
	if (READ_ONCE(bc->started)) {
		writel(BIT(1), w->regs + cbase + ZX132_WOE_RX_INT_CFG);
		(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CFG);
	}
	reenable = bc->rx_irq_disabled;
	bc->rx_irq_disabled = false;
	spin_unlock_irqrestore(&bc->rx_irq_lock, flags);

	if (reenable && w->rx_irqs[bc->band_idx] > 0)
		enable_irq((unsigned int)w->rx_irqs[bc->band_idx]);
}

static int zte_nnp_woe_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct zte_nnp_woe_dev *w = container_of(napi, struct zte_nnp_woe_dev,
						 rx_napi);
	unsigned long flags;
	unsigned int b;
	u32 work = 0U;
	int work_done;

	if (READ_ONCE(w->ser_in_progress)) {
		napi_complete_done(napi, 0);
		return 0;
	}

	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || !bc->started || !bc->rx_seeded)
			continue;
		work += zte_rx_flush_pend_band(w, bc);
		if (!w->is_zx279132 || w->ext_rx_spa_active)
			work += zte_nnp_woe_rx_poll_band(
				bc, max_t(u32, (u32)budget * 4U, 256U));
	}

	spin_lock_irqsave(&w->rx_slab_lock, flags);
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (bc->attached && bc->started && bc->rx_seeded) {
			zte_rx_sync_hw_consumed_locked(bc, false);
			work += zte_rx_forward_didx_locked(bc);
			(void)zte_rx_refill_band_ring_locked(bc);
		}
	}
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);

	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		bool tx_prog = false;

		if (!bc->attached || !bc->started || !bc->tx_ring_ready)
			continue;
		if (!READ_ONCE(bc->tx_timer_need_sync) &&
		    !READ_ONCE(bc->cpu_dmad_backpressure))
			continue;
		if (spin_trylock_irqsave(&bc->tx_lock, flags)) {
			WRITE_ONCE(bc->tx_timer_need_sync, false);
			tx_prog = zte_nnp_woe_sync_tx_done_locked(bc);
			if (tx_prog)
				work++;
			spin_unlock_irqrestore(&bc->tx_lock, flags);
			if (tx_prog)
				zte_nnp_woe_maybe_wake_tx(bc);
		}
	}

	w->rx_napi_polls++;
	work_done = min_t(int, (int)work, budget);
	if (work_done < budget)
		napi_complete_done(napi, work_done);
	return work_done;
}

int zte_nnp_woe_rx_napi_init(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return -EINVAL;
	w->rx_napi_dev = alloc_netdev_dummy(0);
	if (!w->rx_napi_dev)
		return -ENOMEM;
	netif_napi_add_weight(w->rx_napi_dev, &w->rx_napi,
			      zte_nnp_woe_rx_napi_poll, 64);
	WRITE_ONCE(w->rx_napi_enabled, false);
	return 0;
}

void zte_nnp_woe_rx_napi_enable(struct zte_nnp_woe_dev *w)
{
	if (!w || !w->rx_napi_dev)
		return;
	if (!xchg(&w->rx_napi_enabled, true))
		napi_enable(&w->rx_napi);
}

void zte_nnp_woe_rx_napi_disable(struct zte_nnp_woe_dev *w)
{
	if (!w || !w->rx_napi_dev)
		return;
	if (xchg(&w->rx_napi_enabled, false))
		napi_disable(&w->rx_napi);
}

void zte_nnp_woe_rx_napi_exit(struct zte_nnp_woe_dev *w)
{
	if (!w || !w->rx_napi_dev)
		return;
	zte_nnp_woe_rx_napi_disable(w);
	netif_napi_del(&w->rx_napi);
	free_netdev(w->rx_napi_dev);
	w->rx_napi_dev = NULL;
}

void zte_nnp_woe_rx_napi_schedule(struct zte_nnp_woe_dev *w)
{
	if (!w || !READ_ONCE(w->rx_napi_enabled) ||
	    READ_ONCE(w->ser_in_progress))
		return;
	napi_schedule(&w->rx_napi);
}

void zte_nnp_woe_rx_recycle_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_dev *w = container_of(to_delayed_work(work),
						 struct zte_nnp_woe_dev,
						 rx_recycle_work);
	unsigned long flags;
	bool any_active = false;
	unsigned int b;

	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (bc->attached && bc->started && bc->rx_seeded) {
			any_active = true;
			(void)zte_rx_flush_pend_band(w, bc);
			(void)zte_nnp_woe_rx_poll_band(bc, 512U);
		}
	}
	if (any_active && !READ_ONCE(w->ser_in_progress)) {
		spin_lock_irqsave(&w->rx_slab_lock, flags);
		for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (bc->attached && bc->started && bc->rx_seeded) {
				zte_rx_sync_hw_consumed_locked(bc, false);
				(void)zte_rx_forward_didx_locked(bc);
				(void)zte_rx_refill_band_ring_locked(bc);
			}
		}
		spin_unlock_irqrestore(&w->rx_slab_lock, flags);
	}
	if (any_active && (!w->is_zx279132 || w->ext_rx_spa_active) &&
	    !READ_ONCE(w->ser_in_progress))
		schedule_delayed_work(&w->rx_recycle_work, 1);
}

static enum hrtimer_restart zte_nnp_woe_rx_didx_timer_fn(struct hrtimer *t)
{
	struct zte_nnp_woe_dev *w = container_of(t, struct zte_nnp_woe_dev,
						 rx_didx_timer);
	unsigned int b;
	bool any_active = false;
	bool need_napi = false;
	u64 interval_ns;

	if (!READ_ONCE(w->rx_didx_timer_active))
		return HRTIMER_NORESTART;

	if (!READ_ONCE(w->ser_in_progress)) {
		for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (bc->attached && bc->started && bc->rx_seeded) {
				any_active = true;
				if (READ_ONCE(bc->rx_pend_cnt) > 0U)
					need_napi = true;
				if (bc->wfdma_rx_regs &&
				    readl(bc->wfdma_rx_regs +
					  ZTE_WFDMA_RING_DIDX_OFF) !=
				    (u32)READ_ONCE(bc->rx_woe_wr))
					need_napi = true;
			}
			if (bc->attached && bc->started && bc->tx_ring_ready) {
				u16 cur_rd = READ_ONCE(bc->tx_dmad_rd);
				u32 tx_didx = bc->wfdma_tx_regs ?
					      readl(bc->wfdma_tx_regs +
						    ZTE_WFDMA_RING_DIDX_OFF) :
					      (u32)cur_rd;
				bool tx_stalled = (tx_didx != (u32)cur_rd) &&
						  (cur_rd == bc->tx_timer_last_rd);
				bool cpu_pending = w->is_zx279132 &&
					(READ_ONCE(bc->cpu_dmad_prod) !=
					 READ_ONCE(bc->cpu_dmad_rd_acked));

				bc->tx_timer_last_rd = cur_rd;
				any_active = true;
				if (tx_stalled ||
				    READ_ONCE(bc->cpu_dmad_backpressure) ||
				    cpu_pending) {
					WRITE_ONCE(bc->tx_timer_need_sync, true);
					need_napi = true;
				}
			}
		}
	} else {
		any_active = true;
	}

	if (!any_active || !READ_ONCE(w->rx_didx_timer_active))
		return HRTIMER_NORESTART;

	if (need_napi) {
		w->rx_timer_idle_streak = 0U;
		zte_nnp_woe_rx_napi_schedule(w);
		interval_ns = 150000ULL; /* 150 us active poll */
	} else {
		if (w->rx_timer_idle_streak < 200U)
			w->rx_timer_idle_streak++;
		if (READ_ONCE(w->rx_in_ppu_ba) > 0U &&
		    (w->rx_timer_idle_streak & 3U) == 0U)
			zte_nnp_woe_rx_napi_schedule(w);
		if (w->rx_timer_idle_streak < 32U)
			interval_ns = 150000ULL;
		else if (w->rx_timer_idle_streak < 100U)
			interval_ns = 500000ULL;
		else
			interval_ns = 1000000ULL;
	}

	hrtimer_forward_now(t, ns_to_ktime(interval_ns));
	return HRTIMER_RESTART;
}

void zte_nnp_woe_rx_didx_timer_init(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return;
	WRITE_ONCE(w->rx_didx_timer_active, false);
	hrtimer_setup(&w->rx_didx_timer, zte_nnp_woe_rx_didx_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
}

void zte_nnp_woe_rx_didx_timer_start(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return;
	if (!xchg(&w->rx_didx_timer_active, true))
		hrtimer_start(&w->rx_didx_timer, ns_to_ktime(500000ULL),
			      HRTIMER_MODE_REL);
}

void zte_nnp_woe_rx_didx_timer_stop(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return;
	WRITE_ONCE(w->rx_didx_timer_active, false);
	hrtimer_cancel(&w->rx_didx_timer);
}

/*
 * Asynchronous `256 KiB` Quarantine Garbage Collector (`AC-15` / `EQ3`):
 * Polls `IDM FREE_RING2/3/4` across all bands even while rings are quiescent
 * after SER, and enforces bounded `<= 450 ms` completion so `Quarantine_Held`
 * strictly reaches `0` within `500 ms` idle.
 */
void zte_nnp_woe_ser_quar_gc_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_dev *w = container_of(to_delayed_work(work),
						 struct zte_nnp_woe_dev,
						 ser_quar_gc_work);
	unsigned long flags;
	u32 total, b, c;
	bool still_draining = false, expired;

	total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);
	for (b = 0U; b < w->max_bands; ++b)
		(void)zte_nnp_woe_rx_poll_band(&w->bands[b], 512U);

	expired = time_after_eq(jiffies, READ_ONCE(w->ser_quar_deadline));
	spin_lock_irqsave(&w->rx_slab_lock, flags);
	for (c = 0U; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c) {
		if (!w->quar_chunks[c].draining)
			continue;
		if (w->quar_chunks[c].in_flight_slots == 0U || expired)
			zte_rx_release_chunk_locked(w, total, c, expired);
		else
			still_draining = true;
	}
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);

	if (still_draining)
		schedule_delayed_work(&w->ser_quar_gc_work,
				      msecs_to_jiffies(20));
}
