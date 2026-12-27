// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_woe_tx.c — `M3/M7` Zero-CPU Hardware TX Datapath, Dual-Chip Endian-Strict
 * Ring Engine (`ZX279133` BE32/BE16 + LE `TKPLA` vs `ZX279132` LE32/LE16 + Lockstep
 * `CPU_DMAD`), `O(1)` Out-of-Order `TXFREE` Reconciler, SER Token Quarantine, and
 * `EQ2` Token Conservation (`tok_free + tok_inflight + tok_quarantined == nb_token`).
 *
 * Silicon Laws & Anti-Hallucination Invariants:
 *   - `HAL-02`: `ZX279133` IDM `TX_BUF_RING` = `__be32`, WOE `TX_TOK_RING` = `__be16`,
 *     `TKPLA` = `8B __le16/__le32`; `ZX279132` `TX_BUF_RING` = `__le32`,
 *     `TX_TOK_RING` = `__le16` (1:1 slot pairing `slot = tok - token_start`).
 *   - `HAL-03`: `ZX279132` `CPU_DMAD` strictly enforces Lockstep `WR == RD`.
 *   - `CP-M7-05`: Hardware `TOK_RING_DEPTH` and software `tok_prod` uniformly wrap
 *     at `ZTE_NNP_WOE_RING_DEPTH_MAX (2048)` across both 2-band (`2048`) and 3-band
 *     (`1024/1536/1536`) profiles so `TOK_RING_RD` and `tok_prod` never desynchronize.
 *   - `FG-NNP-WED-09` & `EQ2`: 4-state per-token ledger (`FREE`, `INFLIGHT_WFDMA`,
 *     `DEFERRED_TXFREE`, `QUARANTINED`) handles 40%+ out-of-order `TXFREE` arriving
 *     ahead of `TKPLA` DMA writes in `O(1)` with zero double-free or token leak.
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/types.h>
#include <asm/byteorder.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "zte_nnp_woe_core.h"

#define ZTE_TOK_RING_MASK	(ZTE_NNP_WOE_RING_DEPTH_MAX - 1U)

static inline void zte_woe_write_be32(void __iomem *base, u32 idx, u32 cpu_val)
{
	__be32 __iomem *ring = (__be32 __iomem *)base;

	__raw_writel((__force u32)cpu_to_be32(cpu_val), &ring[idx]);
}

static inline void zte_woe_write_be16(void __iomem *base, u32 idx, u16 cpu_val)
{
	__be16 __iomem *ring = (__be16 __iomem *)base;

	__raw_writew((__force u16)cpu_to_be16(cpu_val), &ring[idx]);
}

static inline void zte_woe_write_le32(void __iomem *base, u32 idx, u32 cpu_val)
{
	__le32 __iomem *ring = (__le32 __iomem *)base;

	__raw_writel((__force u32)cpu_to_le32(cpu_val), &ring[idx]);
}

static inline void zte_woe_write_le16(void __iomem *base, u32 idx, u16 cpu_val)
{
	__le16 __iomem *ring = (__le16 __iomem *)base;

	__raw_writew((__force u16)cpu_to_le16(cpu_val), &ring[idx]);
}

void zte_nnp_woe_tx_clear_token_map(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return;
	memset(w->token_to_band, ZTE_NNP_WOE_UNMAPPED_BAND,
	       sizeof(w->token_to_band));
}

void zte_nnp_woe_tx_rebuild_token_map(struct zte_nnp_woe_dev *w, u8 num_bands)
{
	unsigned int b, t;

	if (!w)
		return;
	zte_nnp_woe_tx_clear_token_map(w);
	for (b = 0U; b < num_bands && b < w->max_bands; ++b) {
		const struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		u32 start = bc->token_start;
		u32 end = start + bc->token_count;

		if (bc->token_count == 0U || end > ZTE_NNP_MAX_TOKEN_SPACE)
			continue;
		for (t = start; t < end; ++t)
			w->token_to_band[t] = (u8)b;
	}
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_133_stage_one_tok_locked(struct zte_nnp_woe_band_ctx *bc,
					     u16 token_id, bool *tok_dirty)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	const struct zte_nnp_woe_band_rings *br = &w->ledger.bands[bc->band_idx];
	u16 tok_idx = bc->tok_prod & ZTE_TOK_RING_MASK;

	zte_woe_write_be16(br->tok_ring_va, tok_idx, token_id);
	bc->tok_prod = (u16)((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK);
	*tok_dirty = true;
}

/*
 * Stage one recycled `(token_id, slot_pa)` pair in RAM without touching MMIO
 * doorbells. Call `zte_woe_133_commit_pairs_locked()` once at the end of the
 * batch to match Slot A (`zx279133-woe.c:zte_woe_tx_free_batch`).
 * Caller holds `bc->tx_lock`.
 */
static void zte_woe_133_stage_pair_locked(struct zte_nnp_woe_band_ctx *bc,
					  u16 token_id, u32 slot_pa,
					  u16 *hw_rd_io, bool *bp_dirty,
					  bool *tok_dirty)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	const struct zte_nnp_woe_band_rings *br = &w->ledger.bands[bc->band_idx];
	u16 bwr = (u16)((bc->buf_prod + 1U) &
			(ZTE_NNP_WOE_133_BUF_RING_DEPTH - 1U));
	u16 hw_rd = *hw_rd_io;

	zte_woe_write_be32(br->buf_ring_va, bwr, slot_pa);
	bc->buf_prod = bwr;
	*bp_dirty = true;

	/* Re-sample hardware RD only if the cached snapshot appears full. */
	if (((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) == hw_rd) {
		hw_rd = (u16)(readl(w->regs +
				    ZX133_WOE_TX_TOK_RING_RD(bc->band_idx)) &
			      ZTE_TOK_RING_MASK);
		*hw_rd_io = hw_rd;
	}

	/* Flush 2048th reserve token first if hardware RD has advanced */
	if (bc->has_rsv_pair &&
	    ((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) != hw_rd) {
		u16 rtok = bc->rsv_tok;

		bc->has_rsv_pair = false;
		bc->rsv_tok = 0U;
		zte_woe_133_stage_one_tok_locked(bc, rtok, tok_dirty);
		if (((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) == hw_rd) {
			hw_rd = (u16)(readl(w->regs +
					    ZX133_WOE_TX_TOK_RING_RD(bc->band_idx)) &
				      ZTE_TOK_RING_MASK);
			*hw_rd_io = hw_rd;
		}
	}

	if (((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) != hw_rd) {
		zte_woe_133_stage_one_tok_locked(bc, token_id, tok_dirty);
	} else {
		bc->has_rsv_pair = true;
		bc->rsv_tok = token_id;
	}
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_133_commit_pairs_locked(struct zte_nnp_woe_band_ctx *bc,
					    bool bp_dirty, bool tok_dirty)
{
	struct zte_nnp_woe_dev *w = bc->parent;

	if (!bp_dirty && !tok_dirty)
		return;
	dma_wmb();
	if (bp_dirty)
		(void)nnp_wifi_hw_bp_push_doorbell(bc->band_idx,
						   (u32)bc->buf_prod);
	if (tok_dirty) {
		(void)readl(w->regs + ZX133_WOE_TOK_SYNC_BARRIER);
		writel((u32)bc->tok_prod,
		       w->regs + ZX133_WOE_TX_TOK_RING_WR(bc->band_idx));
	}
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_133_recycle_pair_locked(struct zte_nnp_woe_band_ctx *bc,
					    u16 token_id, u32 slot_pa)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	u16 hw_rd = (u16)(readl(w->regs +
				ZX133_WOE_TX_TOK_RING_RD(bc->band_idx)) &
			  ZTE_TOK_RING_MASK);
	bool bp_dirty = false, tok_dirty = false;

	zte_woe_133_stage_pair_locked(bc, token_id, slot_pa, &hw_rd,
				      &bp_dirty, &tok_dirty);
	zte_woe_133_commit_pairs_locked(bc, bp_dirty, tok_dirty);
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_132_sync_dispatched_locked(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;
	u16 hw_rd, cur;

	if (!bc->token_count)
		return;
	hw_rd = (u16)(readl(w->regs + cbase + ZX132_WOE_TX_TOK_RING_RD) &
		      ZTE_TOK_RING_MASK);
	cur = bc->zx132_tok_dispatched;
	while (cur != hw_rd) {
		u16 tok = bc->tok_ring_shadow[cur];

		if (tok >= bc->token_start &&
		    tok < bc->token_start + bc->token_count) {
			u16 local = tok - bc->token_start;

			if (bc->tok_state[local] == ZTE_TOK_FREE) {
				bc->tok_state[local] = ZTE_TOK_INFLIGHT_WFDMA;
				if (bc->tok_free > 0U)
					bc->tok_free--;
				bc->tok_inflight++;
			}
		}
		cur = (u16)((cur + 1U) & ZTE_TOK_RING_MASK);
	}
	bc->zx132_tok_dispatched = hw_rd;
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_132_stage_pair_locked(struct zte_nnp_woe_band_ctx *bc,
					  u16 token_id, u32 slot_pa,
					  u16 hw_rd, u32 *pushed)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	const struct zte_nnp_woe_band_rings *br = &w->ledger.bands[bc->band_idx];

	if (bc->has_rsv_pair &&
	    ((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) != hw_rd) {
		u16 rtok = bc->rsv_tok;
		u32 rpa = bc->rsv_pa;
		u16 slot = bc->tok_prod & ZTE_TOK_RING_MASK;

		bc->has_rsv_pair = false;
		bc->rsv_tok = 0U;
		bc->rsv_pa = 0U;
		zte_woe_write_le32(br->buf_ring_va,
				   bc->buf_prod & ZTE_TOK_RING_MASK, rpa);
		zte_woe_write_le16(br->tok_ring_va, slot, rtok);
		bc->tok_ring_shadow[slot] = rtok;
		bc->buf_prod = (u16)((bc->buf_prod + 1U) & ZTE_TOK_RING_MASK);
		bc->tok_prod = (u16)((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK);
		(*pushed)++;
	}

	if (((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK) != hw_rd) {
		u16 slot = bc->tok_prod & ZTE_TOK_RING_MASK;

		zte_woe_write_le32(br->buf_ring_va,
				   bc->buf_prod & ZTE_TOK_RING_MASK, slot_pa);
		zte_woe_write_le16(br->tok_ring_va, slot, token_id);
		bc->tok_ring_shadow[slot] = token_id;
		bc->buf_prod = (u16)((bc->buf_prod + 1U) & ZTE_TOK_RING_MASK);
		bc->tok_prod = (u16)((bc->tok_prod + 1U) & ZTE_TOK_RING_MASK);
		(*pushed)++;
	} else {
		bc->has_rsv_pair = true;
		bc->rsv_tok = token_id;
		bc->rsv_pa = slot_pa;
	}
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_132_commit_pairs_locked(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

	wmb();
	writel((u32)bc->buf_prod, w->regs + cbase + ZX132_WOE_TX_BUF_RING_WR);
	writel((u32)bc->tok_prod, w->regs + cbase + ZX132_WOE_TX_TOK_RING_WR);
}

/* Caller holds `bc->tx_lock` */
static void zte_woe_132_recycle_pair_locked(struct zte_nnp_woe_band_ctx *bc,
					    u16 token_id, u32 slot_pa)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;
	u16 hw_rd = (u16)(readl(w->regs + cbase + ZX132_WOE_TX_TOK_RING_RD) &
		      ZTE_TOK_RING_MASK);
	u32 pushed = 0U;

	zte_woe_132_stage_pair_locked(bc, token_id, slot_pa, hw_rd, &pushed);
	if (pushed > 0U)
		zte_woe_132_commit_pairs_locked(bc);
}

int zte_nnp_woe_tx_band_seed(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w;
	const struct zte_nnp_woe_band_rings *br;
	unsigned long flags;
	unsigned int i;

	if (!bc || !bc->parent || !bc->parent->regs ||
	    bc->token_count == 0U ||
	    bc->token_count > ZTE_NNP_WOE_TX_BAND_SLOTS)
		return -EINVAL;
	w = bc->parent;
	br = &w->ledger.bands[bc->band_idx];
	if (!br->buf_ring_va || !br->tok_ring_va || !br->cpu_dmad_va)
		return -ENOMEM;

	spin_lock_irqsave(&bc->tx_lock, flags);
	memset(bc->tok_state, ZTE_TOK_FREE, sizeof(bc->tok_state));
	memset(bc->tok_slot_pa, 0, sizeof(bc->tok_slot_pa));
	memset(bc->defer_fifo, 0, sizeof(bc->defer_fifo));
	bc->defer_head = 0U;
	bc->defer_tail = 0U;
	bc->defer_pending = 0U;
	bc->cpu_dmad_prod = 0U;
	bc->cpu_txd_done = 0U;
	bc->cpu_dmad_rd_acked = 0U;
	WRITE_ONCE(bc->cpu_dmad_backpressure, false);
	bc->tx_dmad_rd = 0U;
	bc->woe_txd_rd = 0U;
	bc->zx132_tok_dispatched = 0U;
	bc->has_rsv_pair = false;
	bc->rsv_tok = 0U;
	bc->rsv_pa = 0U;

	memset_io(br->buf_ring_va, 0,
		  w->is_zx279132 ? (ZTE_NNP_WOE_RING_DEPTH_MAX * sizeof(u32)) :
				   ZTE_NNP_WOE_133_BUF_RING_BYTES);
	memset_io(br->tok_ring_va, 0, ZTE_NNP_WOE_RING_DEPTH_MAX * sizeof(u16));
	memset_io(br->cpu_dmad_va, 0,
		  ZTE_NNP_WOE_CPU_DMAD_DEPTH * sizeof(struct zte_nnp_wfdma_desc));
	if (br->txd_ring_va)
		memset_io(br->txd_ring_va, 0,
			  ZTE_NNP_WOE_RING_DEPTH_MAX *
			  (w->is_zx279132 ? 80U : ZTE_NNP_WOE_MTK_TXD_BYTES));

	if (!w->is_zx279132) {
		for (i = 0U; i < ZTE_NNP_WOE_TX_BAND_SLOTS; ++i) {
			u32 pa = br->tx_pool_pa + i * ZTE_NNP_WOE_TX_SLOT_BYTES;

			zte_woe_write_be32(br->buf_ring_va, i, pa);
		}
		writel(ZTE_NNP_WOE_RING_DEPTH_MAX,
		       w->regs + ZX133_WOE_TX_TOK_RING_DEPTH(bc->band_idx));
		if (bc->token_count == ZTE_NNP_WOE_RING_DEPTH_MAX) {
			for (i = 0U; i < bc->token_count - 1U; ++i)
				zte_woe_write_be16(br->tok_ring_va, i,
						   (u16)(bc->token_start + i));
			bc->tok_prod = (u16)(bc->token_count - 1U);
			bc->has_rsv_pair = true;
			bc->rsv_tok = (u16)(bc->token_start + bc->token_count - 1U);
		} else {
			for (i = 0U; i < bc->token_count; ++i)
				zte_woe_write_be16(br->tok_ring_va, i,
						   (u16)(bc->token_start + i));
			bc->tok_prod = bc->token_count;
		}
		bc->buf_prod = (u16)(ZTE_NNP_WOE_TX_BAND_SLOTS - 1U);
		wmb();
		(void)nnp_wifi_hw_bp_reset_band(bc->band_idx, 0U,
						ZTE_NNP_WOE_TX_BAND_SLOTS - 1U);
		writel(0U, w->regs + ZX133_WOE_TX_TOK_RING_RD(bc->band_idx));
		(void)readl(w->regs + ZX133_WOE_TOK_SYNC_BARRIER);
		writel((u32)bc->tok_prod,
		       w->regs + ZX133_WOE_TX_TOK_RING_WR(bc->band_idx));
	} else {
		u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;
		u16 init_wr = (bc->token_count == ZTE_NNP_WOE_RING_DEPTH_MAX) ?
			      (u16)(bc->token_count - 1U) : bc->token_count;

		writel(ZTE_NNP_WOE_RING_DEPTH_MAX,
		       w->regs + cbase + ZX132_WOE_TX_TOK_RING_DEPTH);
		for (i = 0U; i < bc->token_count; ++i)
			bc->tok_slot_pa[i] = br->tx_pool_pa +
					     i * ZTE_NNP_WOE_TX_SLOT_BYTES;
		for (i = 0U; i < init_wr; ++i) {
			u16 tok = (u16)(bc->token_start + i);

			zte_woe_write_le32(br->buf_ring_va, i, bc->tok_slot_pa[i]);
			zte_woe_write_le16(br->tok_ring_va, i, tok);
			bc->tok_ring_shadow[i] = tok;
		}
		if (bc->token_count == ZTE_NNP_WOE_RING_DEPTH_MAX) {
			bc->has_rsv_pair = true;
			bc->rsv_tok = (u16)(bc->token_start + init_wr);
			bc->rsv_pa = bc->tok_slot_pa[init_wr];
		}
		bc->buf_prod = init_wr;
		bc->tok_prod = init_wr;
		wmb();
		writel(0U, w->regs + cbase + ZX132_WOE_TX_BUF_RING_RD);
		writel(0U, w->regs + cbase + ZX132_WOE_TX_TOK_RING_RD);
		writel((u32)bc->buf_prod,
		       w->regs + cbase + ZX132_WOE_TX_BUF_RING_WR);
		writel((u32)bc->tok_prod,
		       w->regs + cbase + ZX132_WOE_TX_TOK_RING_WR);
	}

	bc->tok_free = bc->token_count;
	bc->tok_inflight = 0U;
	bc->tok_quarantined = 0U;
	bc->tx_seeded = true;
	spin_unlock_irqrestore(&bc->tx_lock, flags);
	return 0;
}

/*
 * `M7` SER TX Token Isolation (`CP-M7-03` / `EQ2`):
 * Transition all `INFLIGHT_WFDMA` / `DEFERRED_TXFREE` tokens on this band into
 * `ZTE_TOK_QUARANTINED` while SER resets WFDMA/WOE DMA pointers, strictly
 * preserving `tok_free + tok_inflight + tok_quarantined == token_count`.
 */
void zte_nnp_woe_tx_band_enter_ser(struct zte_nnp_woe_band_ctx *bc)
{
	unsigned long flags;
	unsigned int i;

	if (!bc)
		return;
	spin_lock_irqsave(&bc->tx_lock, flags);
	for (i = 0U; i < bc->token_count && i < ZTE_NNP_WOE_TX_BAND_SLOTS; ++i) {
		if (bc->tok_state[i] == ZTE_TOK_INFLIGHT_WFDMA ||
		    bc->tok_state[i] == ZTE_TOK_DEFERRED_TXFREE) {
			bc->tok_state[i] = ZTE_TOK_QUARANTINED;
			if (bc->tok_inflight > 0U)
				bc->tok_inflight--;
			bc->tok_quarantined++;
		}
	}
	bc->defer_head = 0U;
	bc->defer_tail = 0U;
	bc->defer_pending = 0U;
	WRITE_ONCE(bc->cpu_dmad_backpressure, false);
	bc->tx_seeded = false;
	spin_unlock_irqrestore(&bc->tx_lock, flags);
}

void zte_nnp_woe_tx_band_quiesce(struct zte_nnp_woe_band_ctx *bc)
{
	unsigned long flags;

	if (!bc)
		return;
	spin_lock_irqsave(&bc->tx_lock, flags);
	memset(bc->tok_state, ZTE_TOK_FREE, sizeof(bc->tok_state));
	memset(bc->tok_slot_pa, 0, sizeof(bc->tok_slot_pa));
	bc->defer_head = 0U;
	bc->defer_tail = 0U;
	bc->defer_pending = 0U;
	bc->has_rsv_pair = false;
	bc->rsv_tok = 0U;
	bc->rsv_pa = 0U;
	bc->tok_free = bc->token_count;
	bc->tok_inflight = 0U;
	bc->tok_quarantined = 0U;
	WRITE_ONCE(bc->cpu_dmad_backpressure, false);
	bc->tx_seeded = false;
	spin_unlock_irqrestore(&bc->tx_lock, flags);
}

u32 zte_nnp_woe_tx_poll_tkpla(struct zte_nnp_woe_dev *w, u32 budget)
{
	struct zte_nnp_woe_tkpla_entry __iomem *ring;
	unsigned long tk_flags, b_flags;
	u16 band_hw_rd[ZTE_NNP_WOE_MAX_BANDS] = {};
	bool band_rd_valid[ZTE_NNP_WOE_MAX_BANDS] = {};
	bool band_bp_dirty[ZTE_NNP_WOE_MAX_BANDS] = {};
	bool band_tok_dirty[ZTE_NNP_WOE_MAX_BANDS] = {};
	u32 done = 0U;
	u16 hw_wr, cons;
	u8 b;

	if (!w || w->is_zx279132 || !w->regs || !w->ledger.tkpla_va ||
	    budget == 0U)
		return 0U;

	ring = (struct zte_nnp_woe_tkpla_entry __iomem *)w->ledger.tkpla_va;
	spin_lock_irqsave(&w->tkpla_lock, tk_flags);
	hw_wr = (u16)(readl(w->regs + ZX133_WOE_TKPLA_WRP) &
		      (ZTE_NNP_WOE_TKPLA_DEPTH - 1U));
	cons = w->tkpla_cons;

	while (cons != hw_wr && done < budget) {
		u8  cnt = __raw_readb(&ring[cons].buf_cnt) & 0x1fU;
		u16 tok = le16_to_cpu((__force __le16)__raw_readw(&ring[cons].token_id));
		u32 pa  = le32_to_cpu((__force __le32)__raw_readl(&ring[cons].buf_pa));
		u8 band_idx = (cnt == 1U && pa && tok < ZTE_NNP_MAX_TOKEN_SPACE) ?
			      w->token_to_band[tok] : ZTE_NNP_WOE_UNMAPPED_BAND;

		if (band_idx < w->max_bands) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[band_idx];
			const struct zte_nnp_woe_band_rings *br =
				&w->ledger.bands[band_idx];

			spin_lock_irqsave(&bc->tx_lock, b_flags);
			if (bc->tx_seeded && tok >= bc->token_start &&
			    tok < bc->token_start + bc->token_count &&
			    pa >= br->tx_pool_pa &&
			    pa < br->tx_pool_pa + br->tx_pool_bytes &&
			    IS_ALIGNED(pa, ZTE_NNP_WOE_TX_SLOT_BYTES)) {
				u16 local = tok - bc->token_start;
				u8 st = bc->tok_state[local];

				bc->tx_tkpla_harvested++;
				if (st == ZTE_TOK_FREE) {
					bc->tok_slot_pa[local] = pa;
					bc->tok_state[local] = ZTE_TOK_INFLIGHT_WFDMA;
					if (bc->tok_free > 0U)
						bc->tok_free--;
					bc->tok_inflight++;
				} else if (st == ZTE_TOK_DEFERRED_TXFREE) {
					bc->tok_slot_pa[local] = 0U;
					bc->tok_state[local] = ZTE_TOK_FREE;
					if (bc->tok_inflight > 0U)
						bc->tok_inflight--;
					bc->tok_free++;
					if (bc->defer_pending > 0U) {
						bc->defer_head =
							(u16)((bc->defer_head + 1U) %
							      ZTE_NNP_WOE_TX_BAND_SLOTS);
						bc->defer_pending--;
					}
					bc->tx_early_txfree_resolved++;
					if (!band_rd_valid[band_idx]) {
						band_hw_rd[band_idx] = (u16)(readl(
							w->regs + ZX133_WOE_TX_TOK_RING_RD(band_idx)) &
							ZTE_TOK_RING_MASK);
						band_rd_valid[band_idx] = true;
					}
					zte_woe_133_stage_pair_locked(
						bc, tok, pa,
						&band_hw_rd[band_idx],
						&band_bp_dirty[band_idx],
						&band_tok_dirty[band_idx]);
				}
			} else {
				bc->tx_bad_token_drops++;
			}
			spin_unlock_irqrestore(&bc->tx_lock, b_flags);
		}
		/*
		 * Take each TKPLA slot once: WOE restarts TKPLA_WRP at 0 on
		 * TX ring reset, so clearing buf_cnt prevents double-harvesting
		 * stale slots from a previous lap.
		 */
		__raw_writeb(0U, &ring[cons].buf_cnt);
		cons = (u16)((cons + 1U) & (ZTE_NNP_WOE_TKPLA_DEPTH - 1U));
		done++;
	}

	for (b = 0U; b < w->max_bands && b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
		if (band_bp_dirty[b] || band_tok_dirty[b]) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			spin_lock_irqsave(&bc->tx_lock, b_flags);
			zte_woe_133_commit_pairs_locked(bc, band_bp_dirty[b],
							band_tok_dirty[b]);
			spin_unlock_irqrestore(&bc->tx_lock, b_flags);
		}
	}

	if (done > 0U) {
		w->tkpla_cons = cons;
		writel((u32)cons, w->regs + ZX133_WOE_TKPLA_WRP_UPD);
		writel((u32)cons, w->regs + ZX133_WOE_TKPLA_RDP);
	}
	spin_unlock_irqrestore(&w->tkpla_lock, tk_flags);
	return done;
}

int zte_nnp_woe_txfree_token(struct zte_nnp_woe_dev *w, u16 token_id)
{
	struct zte_nnp_woe_band_ctx *bc;
	unsigned long flags;
	u8 band_idx;
	u16 local;
	int ret = 0;

	if (!w || token_id >= ZTE_NNP_MAX_TOKEN_SPACE)
		return -ERANGE;

	band_idx = READ_ONCE(w->token_to_band[token_id]);
	if (band_idx >= w->max_bands)
		return -ENOENT;

	if (!w->is_zx279132)
		(void)zte_nnp_woe_tx_poll_tkpla(w, ZTE_NNP_WOE_TKPLA_DEPTH);

	bc = &w->bands[band_idx];
	spin_lock_irqsave(&bc->tx_lock, flags);
	if (!bc->tx_seeded || token_id < bc->token_start ||
	    token_id >= bc->token_start + bc->token_count) {
		bc->tx_bad_token_drops++;
		spin_unlock_irqrestore(&bc->tx_lock, flags);
		return -ERANGE;
	}

	local = token_id - bc->token_start;
	if (!w->is_zx279132) {
		u8 st = bc->tok_state[local];

		if (st == ZTE_TOK_INFLIGHT_WFDMA) {
			u32 pa = bc->tok_slot_pa[local];

			bc->tok_slot_pa[local] = 0U;
			bc->tok_state[local] = ZTE_TOK_FREE;
			if (bc->tok_inflight > 0U)
				bc->tok_inflight--;
			bc->tok_free++;
			bc->tx_host_txfree_ok++;
			zte_woe_133_recycle_pair_locked(bc, token_id, pa);
		} else if (st == ZTE_TOK_FREE) {
			bc->tok_state[local] = ZTE_TOK_DEFERRED_TXFREE;
			if (bc->tok_free > 0U)
				bc->tok_free--;
			bc->tok_inflight++;
			if (bc->defer_pending < ZTE_NNP_WOE_TX_BAND_SLOTS) {
				bc->defer_fifo[bc->defer_tail] = token_id;
				bc->defer_tail = (u16)((bc->defer_tail + 1U) %
						       ZTE_NNP_WOE_TX_BAND_SLOTS);
				bc->defer_pending++;
			}
			bc->tx_early_txfree_deferred++;
		} else {
			bc->tx_dup_txfree_drops++;
			ret = -EALREADY;
		}
	} else {
		zte_woe_132_sync_dispatched_locked(bc);
		if (bc->tok_state[local] == ZTE_TOK_INFLIGHT_WFDMA) {
			u32 pa = bc->tok_slot_pa[local];

			bc->tok_state[local] = ZTE_TOK_FREE;
			if (bc->tok_inflight > 0U)
				bc->tok_inflight--;
			bc->tok_free++;
			bc->tx_host_txfree_ok++;
			zte_woe_132_recycle_pair_locked(bc, token_id, pa);
		} else {
			bc->tx_dup_txfree_drops++;
			bc->tx_last_dup_tok = token_id;
			bc->tx_last_dup_state = bc->tok_state[local];
			ret = -EALREADY;
		}
	}
	(void)zte_nnp_woe_sync_tx_done_locked(bc);
	spin_unlock_irqrestore(&bc->tx_lock, flags);
	zte_nnp_woe_maybe_wake_tx(bc);
	return ret;
}

int zte_nnp_woe_txfree_batch(struct zte_nnp_woe_dev *w, const u16 *tokens,
			     u16 count)
{
	u16 idx = 0U;

	if (!w || !tokens || !count)
		return 0;

	if (!w->is_zx279132)
		(void)zte_nnp_woe_tx_poll_tkpla(w, ZTE_NNP_WOE_TKPLA_DEPTH);

	while (idx < count) {
		struct zte_nnp_woe_band_ctx *bc;
		unsigned long flags;
		u16 tok0 = tokens[idx];
		u16 end, k;
		u8 band_idx;

		if (tok0 >= ZTE_NNP_MAX_TOKEN_SPACE) {
			idx++;
			continue;
		}
		band_idx = READ_ONCE(w->token_to_band[tok0]);
		if (band_idx >= w->max_bands) {
			idx++;
			continue;
		}

		end = idx + 1U;
		while (end < count) {
			u16 tk = tokens[end];

			if (tk >= ZTE_NNP_MAX_TOKEN_SPACE ||
			    READ_ONCE(w->token_to_band[tk]) != band_idx)
				break;
			end++;
		}

		bc = &w->bands[band_idx];
		spin_lock_irqsave(&bc->tx_lock, flags);
		if (!bc->tx_seeded) {
			bc->tx_bad_token_drops += (u64)(end - idx);
			spin_unlock_irqrestore(&bc->tx_lock, flags);
			idx = end;
			continue;
		}

		if (w->is_zx279132) {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;
			u32 pushed = 0U;
			u16 hw_rd;

			zte_woe_132_sync_dispatched_locked(bc);
			hw_rd = (u16)(readl(w->regs + cbase +
					    ZX132_WOE_TX_TOK_RING_RD) &
				      ZTE_TOK_RING_MASK);

			for (k = idx; k < end; ++k) {
				u16 tok = tokens[k];
				u16 local;

				if (tok < bc->token_start ||
				    tok >= bc->token_start + bc->token_count) {
					bc->tx_bad_token_drops++;
					continue;
				}
				local = tok - bc->token_start;
				if (bc->tok_state[local] ==
				    ZTE_TOK_INFLIGHT_WFDMA) {
					u32 pa = bc->tok_slot_pa[local];

					bc->tok_state[local] = ZTE_TOK_FREE;
					if (bc->tok_inflight > 0U)
						bc->tok_inflight--;
					bc->tok_free++;
					bc->tx_host_txfree_ok++;
					zte_woe_132_stage_pair_locked(
						bc, tok, pa, hw_rd, &pushed);
				} else {
					bc->tx_dup_txfree_drops++;
					bc->tx_last_dup_tok = tok;
					bc->tx_last_dup_state =
						bc->tok_state[local];
				}
			}

			if (pushed > 0U)
				zte_woe_132_commit_pairs_locked(bc);
			(void)zte_nnp_woe_sync_tx_done_locked(bc);
			bc->tx_batch_calls++;
		} else {
			u16 hw_rd = (u16)(readl(w->regs +
						ZX133_WOE_TX_TOK_RING_RD(bc->band_idx)) &
					  ZTE_TOK_RING_MASK);
			bool bp_dirty = false, tok_dirty = false;

			for (k = idx; k < end; ++k) {
				u16 tok = tokens[k];
				u16 local;
				u8 st;

				if (tok < bc->token_start ||
				    tok >= bc->token_start + bc->token_count) {
					bc->tx_bad_token_drops++;
					continue;
				}
				local = tok - bc->token_start;
				st = bc->tok_state[local];
				if (st == ZTE_TOK_INFLIGHT_WFDMA) {
					u32 pa = bc->tok_slot_pa[local];

					bc->tok_slot_pa[local] = 0U;
					bc->tok_state[local] = ZTE_TOK_FREE;
					if (bc->tok_inflight > 0U)
						bc->tok_inflight--;
					bc->tok_free++;
					bc->tx_host_txfree_ok++;
					zte_woe_133_stage_pair_locked(
						bc, tok, pa, &hw_rd,
						&bp_dirty, &tok_dirty);
				} else if (st == ZTE_TOK_FREE) {
					bc->tok_state[local] =
						ZTE_TOK_DEFERRED_TXFREE;
					if (bc->tok_free > 0U)
						bc->tok_free--;
					bc->tok_inflight++;
					if (bc->defer_pending <
					    ZTE_NNP_WOE_TX_BAND_SLOTS) {
						bc->defer_fifo[bc->defer_tail] =
							tok;
						bc->defer_tail = (u16)(
							(bc->defer_tail + 1U) %
							ZTE_NNP_WOE_TX_BAND_SLOTS);
						bc->defer_pending++;
					}
					bc->tx_early_txfree_deferred++;
				} else {
					bc->tx_dup_txfree_drops++;
					bc->tx_last_dup_tok = tok;
					bc->tx_last_dup_state = st;
				}
			}
			zte_woe_133_commit_pairs_locked(bc, bp_dirty,
							tok_dirty);
			(void)zte_nnp_woe_sync_tx_done_locked(bc);
			bc->tx_batch_calls++;
		}
		spin_unlock_irqrestore(&bc->tx_lock, flags);
		zte_nnp_woe_maybe_wake_tx(bc);

		if (bc->rx_seeded && bc->started &&
		    bc->wfdma_rx_regs && !READ_ONCE(w->ser_in_progress)) {
			u32 rdidx = readl(bc->wfdma_rx_regs + 0x0cU);

			if (rdidx != (u32)READ_ONCE(bc->rx_woe_wr))
				zte_nnp_woe_rx_napi_schedule(w);
		}
		idx = end;
	}
	return 0;
}

/*
 * Both ZX279133 (`TX_MODE=0x0b`) and ZX279132 (`MODE=0`) require the host to
 * mirror MT7916 WFDMA TX ring DIDX into WOE `TX_DMAD_RING_RD` & `TXD_RING_RD`
 * (Slot A `428`: `zte_woe_advance_tx_done_locked`). Without advancing both RD
 * pointers, WOE stalls after `depth - stop_thd` (~1828) combined frames and
 * backpressures both `CPU_DMAD` (`cpu_full`) and NPU QMG (`qmg_enq_drop`).
 */
#define ZTE_WOE_CPU_DMAD_MASK	(ZTE_NNP_WOE_CPU_DMAD_DEPTH - 1U)
/*
 * V1-3: Regular-data watermark leaves the final 16 slots (`111..126`) of the
 * 127-slot CPU DMAD ring reserved for mgmt / EAPOL / VO control frames.
 */
#define ZTE_WOE_CPU_DMAD_RSV_CTRL	16U
#define ZTE_WOE_CPU_DMAD_DATA_WATERMARK	(ZTE_WOE_CPU_DMAD_MASK - ZTE_WOE_CPU_DMAD_RSV_CTRL)
#define ZTE_WOE_132_TX_STORM_LIMIT	512U
#define ZTE_WOE_132_TX_HEAL_MS		50U

static inline u16 zte_woe_cpu_inflight(const struct zte_nnp_woe_band_ctx *bc)
{
	const struct zte_nnp_woe_dev *w = bc->parent;
	u16 dma_in = (u16)((bc->cpu_dmad_prod - bc->cpu_txd_done) &
			   ZTE_WOE_CPU_DMAD_MASK);

	if (w && !w->is_zx279132 && w->regs) {
		u16 hw_rd = (u16)(readl(w->regs +
					ZX133_WOE_TX_CPU_DMAD_RD(bc->band_idx)) &
				  ZTE_WOE_CPU_DMAD_MASK);
		u16 hw_in = (u16)((bc->cpu_dmad_prod - hw_rd) &
				  ZTE_WOE_CPU_DMAD_MASK);

		return max(hw_in, dma_in);
	}
	return dma_in;
}

void zte_nnp_woe_maybe_wake_tx(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w;
	zte_wed_tx_wake_fn_t cb;
	unsigned long flags;
	bool wake = false;

	if (likely(!bc || !READ_ONCE(bc->cpu_dmad_backpressure)))
		return;
	w = bc->parent;
	if (!w || !w->regs || !READ_ONCE(bc->started) ||
	    READ_ONCE(w->ser_in_progress))
		return;

	spin_lock_irqsave(&bc->tx_lock, flags);
	if (READ_ONCE(bc->cpu_dmad_backpressure)) {
		u16 inflight = zte_woe_cpu_inflight(bc);

		if (inflight < ZTE_WOE_CPU_DMAD_DATA_WATERMARK) {
			WRITE_ONCE(bc->cpu_dmad_backpressure, false);
			bc->cpu_dmad_wakeups++;
			wake = true;
		}
	}
	spin_unlock_irqrestore(&bc->tx_lock, flags);

	if (wake && bc->wed) {
		rcu_read_lock();
		cb = READ_ONCE(bc->tx_wake_cb);
		if (cb)
			cb(bc->wed);
		rcu_read_unlock();
	}
}

/*
 * OEM g7615-ct np.ko lockstep contract: CPU_DMAD_WR may only be rewritten
 * while HW RD == WR. Everything SW queued since (`cpu_dmad_prod`, the ready
 * WR) is published as one burst. Also acks CPU_DMAD_RD -> RD_UPD.
 * Caller holds `bc->tx_lock`.
 */
static bool zte_woe_132_cpu_dmad_kick_locked(struct zte_nnp_woe_band_ctx *bc,
					     bool force_ack)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;
	u16 hw_wr, hw_rd;
	bool progressed = false;

	hw_rd = (u16)(readl(w->regs + cbase + ZX132_WOE_CPU_DMAD_RD) &
		      ZTE_WOE_CPU_DMAD_MASK);
	if (force_ack || hw_rd != bc->cpu_dmad_rd_acked) {
		writel((u32)hw_rd, w->regs + cbase + ZX132_WOE_CPU_DMAD_RD_UPD);
		if (hw_rd != bc->cpu_dmad_rd_acked)
			progressed = true;
		bc->cpu_dmad_rd_acked = hw_rd;
	}
	if (hw_rd == bc->cpu_dmad_prod)
		return progressed;
	hw_wr = (u16)(readl(w->regs + cbase + ZX132_WOE_CPU_DMAD_WR) &
		      ZTE_WOE_CPU_DMAD_MASK);
	if (hw_wr == hw_rd && hw_wr != bc->cpu_dmad_prod) {
		wmb();
		writel((u32)bc->cpu_dmad_prod,
		       w->regs + cbase + ZX132_WOE_CPU_DMAD_WR);
		bc->cpu_dmad_kick++;
		progressed = true;
	}
	return progressed;
}

bool zte_nnp_woe_sync_tx_done_locked(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w = bc->parent;
	const struct zte_nnp_woe_band_rings *br;
	u32 depth, didx, rd, cpu_lo, cpu_hi;
	bool progressed = false;

	if (!w || !w->regs || !bc->wfdma_tx_regs || !bc->tx_ring_depth)
		return false;
	depth = bc->tx_ring_depth;
	didx = readl(bc->wfdma_tx_regs + 0x0cU); /* WFDMA ring DIDX */
	if (unlikely(didx >= depth)) {
		bc->tx_bad_didx++;
		return false;
	}
	rd = bc->tx_dmad_rd;
	br = &w->ledger.bands[bc->band_idx];
	if (didx != rd) {
		if (bc->cpu_txd_done == bc->cpu_dmad_prod) {
			/* O(1) fast path: zero CPU TXDs in flight -> all HW WOE TXDs */
			u32 delta = (didx >= rd) ? (didx - rd) :
				    (didx + depth - rd);

			bc->woe_txd_rd = (u16)((bc->woe_txd_rd + delta) % depth);
			bc->woe_txd_hw_frames += delta;
		} else if (br->wfdma_tx_dmad_va) {
			cpu_lo = br->txwi_bounce_pa;
			cpu_hi = cpu_lo + ZTE_NNP_WOE_BAND_TXWI_BYTES;
			dma_rmb();
			while (rd != didx) {
				u32 sdp0 = readl(br->wfdma_tx_dmad_va + rd * 16U);

				if (sdp0 < cpu_lo || sdp0 >= cpu_hi) {
					bc->woe_txd_rd = (u16)((bc->woe_txd_rd + 1U) % depth);
					bc->woe_txd_hw_frames++;
				} else if (bc->cpu_txd_done != bc->cpu_dmad_prod) {
					bc->cpu_txd_done = (u16)((bc->cpu_txd_done + 1U) &
								 ZTE_WOE_CPU_DMAD_MASK);
				}
				rd = (rd + 1U) % depth;
			}
		}
		bc->tx_dmad_rd = (u16)didx;

		if (w->is_zx279132) {
			u32 cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

			writel(bc->woe_txd_rd, w->regs + cbase + ZX132_WOE_TX_TXD_RING_RD);
			writel(bc->tx_dmad_rd, w->regs + cbase + ZX132_WOE_TX_DMAD_RD);
		} else {
			u32 r = bc->hw_ring_idx;

			writel(bc->woe_txd_rd, w->regs + ZX133_WOE_TX_TXD_RING_RD(r));
			writel(bc->tx_dmad_rd, w->regs + ZX133_WOE_TX_DMAD_RING_RD(r));
		}
		progressed = true;
	}

	/*
	 * Self-heal the bounce ledger only when the entire CPU_DMAD -> WOE ->
	 * WFDMA TX pipeline is provably quiescent (`CIDX == DIDX` and no
	 * pending descriptors in WOE `CPU_DMAD` or `TX_DMAD_RING`).
	 */
	if (w->is_zx279132) {
		if (bc->cpu_txd_done != bc->cpu_dmad_prod &&
		    bc->cpu_dmad_rd_acked == bc->cpu_dmad_prod &&
		    readl(bc->wfdma_tx_regs + 0x08U) == didx)
			bc->cpu_txd_done = bc->cpu_dmad_prod;
		if (zte_woe_132_cpu_dmad_kick_locked(bc, false))
			progressed = true;
	} else if (bc->cpu_txd_done != bc->cpu_dmad_prod) {
		u32 r = bc->hw_ring_idx;
		u16 hw_cpu_rd = (u16)(readl(w->regs +
					    ZX133_WOE_TX_CPU_DMAD_RD(bc->band_idx)) &
				      ZTE_WOE_CPU_DMAD_MASK);
		u32 woe_dmad_wr = readl(w->regs + ZX133_WOE_TX_DMAD_RING_WR(r)) &
				  (depth - 1U);

		if (hw_cpu_rd == bc->cpu_dmad_prod &&
		    woe_dmad_wr == didx &&
		    readl(bc->wfdma_tx_regs + 0x08U) == didx) {
			bc->cpu_txd_done = bc->cpu_dmad_prod;
			progressed = true;
		}
	}
	return progressed;
}

bool zte_nnp_woe_direct_tx_has_space(struct zte_nnp_woe_band_ctx *bc)
{
	struct zte_nnp_woe_dev *w;
	unsigned long flags;
	u16 inflight;
	bool ok = false;

	if (!bc || !bc->parent || !bc->parent->regs || !bc->started ||
	    !bc->tx_ring_ready)
		return false;
	w = bc->parent;
	if (READ_ONCE(w->ser_in_progress))
		return false;

	spin_lock_irqsave(&bc->tx_lock, flags);
	inflight = zte_woe_cpu_inflight(bc);
	/*
	 * No busy-wait: regular-data watermark reserves 16 slots (`111/127`)
	 * for mgmt/EAPOL/VO. Refresh WFDMA DIDX once half full to keep xmit light.
	 */
	if (inflight >= ZTE_NNP_WOE_CPU_DMAD_DEPTH / 2U) {
		(void)zte_nnp_woe_sync_tx_done_locked(bc);
		inflight = zte_woe_cpu_inflight(bc);
	}
	ok = inflight < ZTE_WOE_CPU_DMAD_DATA_WATERMARK;
	if (!ok) {
		WRITE_ONCE(bc->cpu_dmad_backpressure, true);
		bc->cpu_dmad_full++;
	} else {
		WRITE_ONCE(bc->cpu_dmad_backpressure, false);
	}
	spin_unlock_irqrestore(&bc->tx_lock, flags);
	return ok;
}

int zte_nnp_woe_direct_tx_enqueue(struct zte_nnp_woe_band_ctx *bc,
				  const void *txwi, u32 txwi_len,
				  dma_addr_t skb_dma, u32 skb_len)
{
	struct zte_nnp_woe_dev *w;
	const struct zte_nnp_woe_band_rings *br;
	struct zte_nnp_wfdma_desc __iomem *ring;
	unsigned long flags;
	u32 txwi_pa, ctrl;
	u16 slot, next;

	if (!bc || !bc->parent || !bc->parent->regs || !bc->started ||
	    !bc->tx_ring_ready || !txwi || txwi_len == 0U ||
	    txwi_len > ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES ||
	    skb_len > 0x3fffU ||
	    (skb_len > 0U && upper_32_bits(skb_dma) != 0U))
		return -EINVAL;

	w = bc->parent;
	if (READ_ONCE(w->ser_in_progress))
		return -EBUSY;

	br = &w->ledger.bands[bc->band_idx];
	if (!br->cpu_dmad_va || !br->txwi_bounce_va)
		return -ENOMEM;
	ring = (struct zte_nnp_wfdma_desc __iomem *)br->cpu_dmad_va;

	spin_lock_irqsave(&bc->tx_lock, flags);
	{
		u16 inflight = zte_woe_cpu_inflight(bc);

		if (inflight >= ZTE_WOE_CPU_DMAD_MASK) {
			(void)zte_nnp_woe_sync_tx_done_locked(bc);
			inflight = zte_woe_cpu_inflight(bc);
		}
		if (inflight >= ZTE_WOE_CPU_DMAD_MASK) {
			bc->cpu_dmad_full++;
			spin_unlock_irqrestore(&bc->tx_lock, flags);
			return -ENOSPC;
		}
		slot = bc->cpu_dmad_prod & ZTE_WOE_CPU_DMAD_MASK;
		next = (u16)((slot + 1U) & ZTE_WOE_CPU_DMAD_MASK);
		if (inflight + 1U > bc->cpu_dmad_inflight_peak)
			bc->cpu_dmad_inflight_peak = (u16)(inflight + 1U);
	}

	{
		u8 tmp_txwi[ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES];
		u8 __iomem *dst = (u8 __iomem *)br->txwi_bounce_va +
				  slot * ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES;

		memset(tmp_txwi, 0, sizeof(tmp_txwi));
		memcpy(tmp_txwi, txwi, txwi_len);
		/* Sanitize Connac2 76B TXD+TXP unused scatter-gather buf/len slots */
		if (txwi_len >= 76U) {
			u8 nbuf = tmp_txwi[39];
			u8 idx;

			if (nbuf > 6U) {
				nbuf = 6U;
				tmp_txwi[39] = 6U;
			}
			for (idx = nbuf; idx < 6U; ++idx) {
				memset(&tmp_txwi[40U + idx * 4U], 0, 4U);
				memset(&tmp_txwi[64U + idx * 2U], 0, 2U);
			}
		}
		txwi_pa = br->txwi_bounce_pa +
			  slot * ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES;
		memcpy_toio(dst, tmp_txwi, sizeof(tmp_txwi));
		wmb();
		(void)__raw_readl((const u8 __iomem *)dst +
				  ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES - 4U);
	}
	ctrl = ((txwi_len & 0x3fffU) << ZTE_WFDMA_CTL_SD_LEN0_SHIFT);
	if (skb_len > 0U)
		ctrl |= (skb_len & ZTE_WFDMA_CTL_SD_LEN1_MASK) |
			ZTE_WFDMA_CTL_LAST_SEC1;
	else
		ctrl |= ZTE_WFDMA_CTL_LAST_SEC0;

	__raw_writel((__force u32)cpu_to_le32(txwi_pa), &ring[slot].buf0);
	__raw_writel((__force u32)cpu_to_le32(skb_len > 0U ?
					      lower_32_bits(skb_dma) : 0U),
		     &ring[slot].buf1);
	__raw_writel(0U, &ring[slot].info);
	wmb();
	__raw_writel((__force u32)cpu_to_le32(ctrl), &ring[slot].ctrl);
	wmb();
	(void)__raw_readl(&ring[slot].ctrl);

	bc->cpu_dmad_prod = next;
	bc->tx_cpu_dmad_pkts++;
	if (!w->is_zx279132) {
		writel((u32)next,
		       w->regs + ZX133_WOE_TX_CPU_DMAD_WR(bc->band_idx));
	} else {
		/* Publish ready WR now if HW idle; else IRQ/timer/next xmit */
		(void)zte_woe_132_cpu_dmad_kick_locked(bc, false);
	}
	spin_unlock_irqrestore(&bc->tx_lock, flags);
	return 0;
}

irqreturn_t zte_nnp_woe_tx_irq_handler(int irq, void *data)
{
	struct zte_nnp_woe_dev *w = data;
	u32 sta;
	unsigned int b;

	(void)irq;
	if (!w || w->is_zx279132 || !w->regs)
		return IRQ_NONE;

	sta = readl(w->regs + ZX133_WOE_TX_INT_STATUS);
	if (!sta)
		return IRQ_NONE;

	if (sta & ZX133_WOE_TX_INT_TKPLA_BIT) {
		u32 drained = zte_nnp_woe_tx_poll_tkpla(w, ZTE_NNP_WOE_TKPLA_DEPTH);

		if (drained == 0U) {
			unsigned long tk_flags;
			u16 hw_wr;

			spin_lock_irqsave(&w->tkpla_lock, tk_flags);
			hw_wr = (u16)(readl(w->regs + ZX133_WOE_TKPLA_WRP) &
				      (ZTE_NNP_WOE_TKPLA_DEPTH - 1U));
			w->tkpla_cons = hw_wr;
			writel((u32)hw_wr, w->regs + ZX133_WOE_TKPLA_WRP_UPD);
			writel((u32)hw_wr, w->regs + ZX133_WOE_TKPLA_RDP);
			spin_unlock_irqrestore(&w->tkpla_lock, tk_flags);
		}
	}
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		unsigned long flags;

		if (sta & BIT(6U + b)) {
			u32 rd = readl(w->regs + ZX133_WOE_TX_CPU_DMAD_RD(b)) &
				 ZTE_WOE_CPU_DMAD_MASK;

			writel(rd, w->regs + ZX133_WOE_TX_CPU_DMAD_RD_UPD(b));
			spin_lock_irqsave(&bc->tx_lock, flags);
			bc->cpu_dmad_rd_acked = (u16)rd;
			bc->tx_irq_cnt++;
			if (bc->attached && bc->started && bc->tx_ring_ready)
				(void)zte_nnp_woe_sync_tx_done_locked(bc);
			spin_unlock_irqrestore(&bc->tx_lock, flags);
		} else if (bc->attached && bc->started && bc->tx_ring_ready) {
			spin_lock_irqsave(&bc->tx_lock, flags);
			(void)zte_nnp_woe_sync_tx_done_locked(bc);
			spin_unlock_irqrestore(&bc->tx_lock, flags);
		}
		zte_nnp_woe_maybe_wake_tx(bc);
	}
	/*
	 * Active-low clear AFTER updating TKPLA_WRP_UPD and CPU_DMAD_RD_UPD so
	 * level-triggered GIC SPI 172 deasserts cleanly; also clear any stray
	 * unhandled bits in sta so no unmasked status bit can storm CPU0.
	 */
	writel(~sta, w->regs + ZX133_WOE_TX_INT_STATUS);
	(void)readl(w->regs + ZX133_WOE_TX_INT_STATUS);
	return IRQ_HANDLED;
}

irqreturn_t zte_nnp_woe_132_tx_irq_handler(int irq, void *data)
{
	struct zte_nnp_woe_band_ctx *bc = data;
	struct zte_nnp_woe_dev *w;
	unsigned long flags;
	u32 cbase, sta, cpu_rd;
	bool progressed = false;

	(void)irq;
	if (!bc || !bc->parent || !bc->parent->regs || !bc->parent->is_zx279132)
		return IRQ_NONE;
	w = bc->parent;
	cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

	spin_lock_irqsave(&bc->tx_lock, flags);
	if (unlikely(bc->tx_irq_throttled || !READ_ONCE(bc->started))) {
		writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_CFG);
		writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
		(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
		spin_unlock_irqrestore(&bc->tx_lock, flags);
		return IRQ_HANDLED;
	}

	bc->tx_irq_cnt++;
	sta = readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
	writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
	(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);

	/* Light hardirq work: DIDX mirror (<= THD entries), RD ack, WR kick */
	if (zte_nnp_woe_sync_tx_done_locked(bc))
		progressed = true;
	if (zte_woe_132_cpu_dmad_kick_locked(bc, !!(sta & BIT(1))))
		progressed = true;
	cpu_rd = bc->cpu_dmad_rd_acked;

	if (progressed) {
		bc->tx_irq_empty_streak = 0U;
	} else if (++bc->tx_irq_empty_streak >= ZTE_WOE_132_TX_STORM_LIMIT) {
		/*
		 * Storm guard (Slot B parity): mask at source + IRQ line, then
		 * re-arm after ZTE_WOE_132_TX_HEAL_MS. The 500us rx_didx_timer
		 * keeps syncing TX done / kicking CPU_DMAD meanwhile.
		 */
		bc->tx_irq_throttled = true;
		bc->tx_irq_heals++;
		writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_CFG);
		writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
		(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
		if (!bc->tx_irq_disabled) {
			disable_irq_nosync((unsigned int)irq);
			bc->tx_irq_disabled = true;
		}
		dev_warn_ratelimited(w->dev,
				     "zx132 band%u tx irq storm guarded (sta=0x%x rd=%u), re-arm in %ums\n",
				     bc->band_idx, sta, cpu_rd,
				     ZTE_WOE_132_TX_HEAL_MS);
		queue_delayed_work(system_percpu_wq, &bc->tx_irq_heal_work,
				   msecs_to_jiffies(ZTE_WOE_132_TX_HEAL_MS));
	}
	spin_unlock_irqrestore(&bc->tx_lock, flags);
	if (progressed)
		zte_nnp_woe_maybe_wake_tx(bc);
	return IRQ_HANDLED;
}

void zte_nnp_woe_132_tx_irq_heal_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_band_ctx *bc =
		container_of(to_delayed_work(work), struct zte_nnp_woe_band_ctx,
			     tx_irq_heal_work);
	struct zte_nnp_woe_dev *w = bc->parent;
	unsigned long flags;
	bool reenable, progressed = false;
	u32 cbase;

	if (!w || !w->regs || !w->is_zx279132)
		return;
	cbase = (u32)bc->band_idx * ZX132_WOE_CORE_STRIDE;

	spin_lock_irqsave(&bc->tx_lock, flags);
	if (READ_ONCE(bc->started))
		progressed = zte_nnp_woe_sync_tx_done_locked(bc);
	bc->tx_irq_empty_streak = 0U;
	bc->tx_irq_throttled = false;
	writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
	if (READ_ONCE(bc->started)) {
		writel(BIT(1), w->regs + cbase + ZX132_WOE_TX_INT_CFG);
		(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_CFG);
	}
	reenable = bc->tx_irq_disabled;
	bc->tx_irq_disabled = false;
	spin_unlock_irqrestore(&bc->tx_lock, flags);

	if (progressed)
		zte_nnp_woe_maybe_wake_tx(bc);
	if (reenable && w->tx_irqs[bc->band_idx] > 0)
		enable_irq((unsigned int)w->tx_irqs[bc->band_idx]);
}
