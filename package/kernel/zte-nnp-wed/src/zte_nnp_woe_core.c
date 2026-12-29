// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_woe_core.c — `ZX279133` / `ZX279132` Programmable WOE Core Driver,
 * Multi-Vendor Exclusive Lease Machine (`Track A` MTK vs `Track B` QCA 32B),
 * `32 MiB woe_ddr` Zero-Overlap Static Slicer, and PCIe BAR0 Bus Resolver.
 *
 * Anti-Hallucination & Silicon Laws Enforced:
 *   - `FG-NNP-WED-01`: Zero action on `T0` wired-only boards (`status="disabled"`).
 *   - `HAL-04`: `ZX279132` `woe_ddr` strictly verified `< 0x9ba00000` (`-ERANGE`).
 *   - `HAL-05`: `pcibios_resource_to_bus()` translates CPU host bridge window to
 *     PCI bus BAR0 (`0x40000000 + off` on `ZX279132`), rejecting `0x0` raw leaks.
 *   - `HAL-15 / FG-NNP-WED-04`: 3-band Connac3 token quotas (`1024+1536+1536`)
 *     sum strictly `<= TKPLA_DEPTH (4096)`.
 *   - `HAL-18`: Chip-global `desc_mode` is NEVER locked during `probe()` on
 *     `zte,woe-ext-desc-32b` QCA boards; locked ONLY on active lease.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/iopoll.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/rcupdate.h>
#include <linux/string.h>

#include "zte_nnp_woe_core.h"

/*
 * ZX132 CPU_DMAD TX-done interrupt threshold (`TX_INT_THD 0x034c`). The OEM
 * value 1 fires once per frame (~1.8M IRQ/speedtest). With the batched
 * ready-WR ring the xmit path republishes WR itself and the 500us
 * rx_didx_timer drains tails, so the IRQ only needs to coalesce.
 */
static unsigned int zx132_tx_int_thd = 1U;
module_param(zx132_tx_int_thd, uint, 0444);
MODULE_PARM_DESC(zx132_tx_int_thd,
		 "ZX132 CPU_DMAD TX IRQ coalescing threshold (1..127, default 1)");

/* `ZX279133` OEM `.data`-verified 5-word 16B `NP_SECTION` synthesis template */
static const u32 zx133_np_sec_mtk_template[5] = {
	0x00000000U, 0x80000000U, 0xc0000000U, 0xa6000000U, 0xa4000000U,
};

/* `ZX279132` OEM `.data`-verified 10-word 20B `NP_SECTION` synthesis template */
static const u32 zx132_np_sec_template[10] = {
	0x00000000U, 0x00000000U,
	0x82000000U, 0x80000000U,
	0x86000000U, 0x84000000U,
	0xc0000000U, 0xa0000000U,
	0xa6000000U, 0xa4000000U,
};

/*
 * PPU 59-bit ISA encoders for `zte_npu_ext_hook_register(ZTE_NPU_HOOK_PRE_EGRESS)`.
 * On ZX279132 silicon, WOE TX reads its 20B NP_SECTION from PPU META+48..67
 * (matching OEM d16a_132), not PacketL2. Installing this 24-slot hook from
 * zte-nnp-wed fixes ZX279132 0-CPU WOE TX without touching the NPU FW base.
 */
#define ZFP_MOVI(dst, dbit, w, imm, clr) \
	((0x0100ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)((dbit) & 0x1fU) << 41) | ((u64)((imm) & 0xffffU) << 25) | \
	 ((u64)((clr) ? 1U : 0U) << 15) | (0x29ULL << 5) | \
	 ((u64)(((w) - 1U) & 0x1fU)))

#define ZFP_COPY(dst, dbit, src, sbit, w, clr) \
	((0x0500ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)((dbit) & 0x1fU) << 41) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((sbit) & 0x1fU) << 30) | ((u64)((clr) ? 1U : 0U) << 15) | \
	 (0x29ULL << 5) | ((u64)(((w) - 1U) & 0x1fU)))

#define ZFP_ALU6_ADD32(dst, sa, sb) \
	((0x0600ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)((sa) & 0x3fU) << 35) | ((u64)((sb) & 0x3fU) << 24) | 0x03ffULL)

#define ZFP_LD_META4(dst, boff) \
	((0x0700ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)(0x1800U | (((boff) << 1) & 0x7feU)) << 16) | 0x0523ULL)

#define ZFP_ST_META2_LO(src, boff) \
	((0x0400ULL << 48) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((boff) & 0x3ffU) << 5) | 0x19ULL)

#define ZFP_ST_META2_HI(src, boff) \
	((0x0400ULL << 48) | ((u64)((src) & 0x3fU) << 35) | (1ULL << 34) | \
	 ((u64)((boff) & 0x3ffU) << 5) | 0x19ULL)

#define ZFP_ST_META4(src, boff) \
	((0x0400ULL << 48) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((boff) & 0x3ffU) << 5) | 0x1bULL)

#define ZFP_ST_META8(odd_src, boff) \
	((0x0400ULL << 48) | ((u64)((odd_src) & 0x3fU) << 35) | \
	 ((u64)((boff) & 0x3ffU) << 5) | 0x1fULL)

#define ZFP_CBR13(rel, src, lsb, w, imm, op) \
	((((op) >= 2U ? 0x0298ULL : 0x0290ULL) << 48) | \
	 ((u64)(((rel) >> 6) & 0x7fU) << 41) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((lsb) & 0x1fU) << 30) | ((u64)(((imm) >> 5) & 0x7ffU) << 19) | \
	 ((u64)((rel) & 0x3fU) << 13) | ((u64)((op) & 7U) << 10) | \
	 ((u64)((imm) & 0x1fU) << 5) | ((u64)(((w) - 1U) & 0x1fU)))

static const u64 zx132_woe_tx_pre_egress_hook[24] = {
	/*  0 */ ZFP_CBR13(23, 28, 18, 2, 0U, 1),       /* action != FwdPort(0) -> exit */
	/*  1 */ ZFP_CBR13(3,  28, 6, 6, 49U, 0),       /* dst_port6 == 49 -> woe */
	/*  2 */ ZFP_CBR13(23, 28, 6, 6, 50U, 1),       /* dst_port6 != 50 -> exit */
	/*  3 */ ZFP_COPY(17, 0, 24, 0, 14, true),      /* r17 = pkt_len (14b) */
	/*  4 */ ZFP_MOVI(19, 16, 16, 0x8000U, true),   /* r19 = 0x80000000 (hw4..hw5) */
	/*  5 */ ZFP_CBR13(7,  17, 0, 16, 60U, 5),      /* r17 >= 60 -> skip pad clamp */
	/*  6 */ ZFP_MOVI(17, 0, 16, 60U, true),        /* r17 = 60 (matches s5_pad_done) */
	/*  7 */ ZFP_MOVI(22, 0, 16, 32U, true),        /* r22 = 32 (MT_TXD_SIZE) */
	/*  8 */ ZFP_COPY(16, 0, 17, 0, 16, true),      /* r16 = eff_len */
	/*  9 */ ZFP_MOVI(21, 24, 8, 0x01U, true),      /* r21 = nbuf=1 in [31:24] */
	/* 10 */ ZFP_CBR13(12, 16, 0, 16, 72U, 5),      /* r16 >= 0x48 (72) -> skip clamp */
	/* 11 */ ZFP_MOVI(16, 0, 16, 72U, true),        /* r16 = 0x48 (matches OEM d16a_132) */
	/* 12 */ ZFP_ALU6_ADD32(18, 17, 22),            /* r18 = eff_len + 32 (hw2..hw3) */
	/* 13 */ ZFP_COPY(20, 16, 17, 0, 16, true),     /* r20 = eff_len << 16 (hw6..hw7) */
	/* 14 */ ZFP_COPY(21, 8, 25, 0, 12, false),     /* r21[19:8] = wcid12 (r25[11:0]) */
	/* 15 */ ZFP_MOVI(29, 12, 9, 0x0191U, false),   /* V2_CTX1 qid9 = 0x191 (WOE0) */
	/* 16 */ ZFP_COPY(21, 0, 25, 12, 4, false),     /* r21[3:0] = bss4 (r25[15:12]) */
	/* 17 */ ZFP_MOVI(8, 5, 2, 0U, false),          /* clear r8[6:5]: skip s5_woe_tx_check_cold */
	/* 18 */ ZFP_CBR13(20, 28, 6, 6, 50U, 1),       /* dst_port6 != 50 -> keep 0x191 */
	/* 19 */ ZFP_MOVI(29, 12, 9, 0x0192U, false),   /* V2_CTX1 qid9 = 0x192 (WOE1) */
	/* 20 */ ZFP_ST_META4(16, 48U),                 /* META+48 (4B) = max(eff_len, 0x48) */
	/* 21 */ ZFP_ST_META8(19, 52U),                 /* META+52 (8B) = {r18, r19} */
	/* 22 */ ZFP_ST_META8(21, 60U),                 /* META+60 (8B) = {r20, r21} */
	/* 23 */ 0ULL,                                  /* EXIT NOP -> hook_ret_pc */
};
static_assert(ARRAY_SIZE(zx132_woe_tx_pre_egress_hook) >= ZTE_NPU_EXT_MIN_SLOTS &&
	      ARRAY_SIZE(zx132_woe_tx_pre_egress_hook) <= ZTE_NPU_EXT_MAX_SLOTS,
	      "zx132_woe_tx_pre_egress_hook slot count out of range");

/*
 * ZX279133 Track-A (MTK) 0-CPU WOE TX PRE_EGRESS hook for v2-xlate-mc nnp.bin.
 * Matches silicon-verified OEM/Slot-A d16a_133 + zx133_np_sec_mtk_template:
 *   - Triggers strictly for FwdPort(0) to WOE dst_port6 in {49, 50, 51}.
 *   - Writes 10B NP_SECTION into META+48..57 (`eff_len` matching OEM d16a_133
 *     without 72B clamp so TM RED sees exact pkt_len, `eff_len+32`, `eff_len`,
 *     `{0x01, wcid12, bss4}` from xlate_fuser V2_EGRESS_AUX r25[11:0] &
 *     r25[15:12]) and sets META+0[10:0] = 0x700.
 *   - Clears r8[6] so Stage 5 skips any PacketL2 prepend.
 *   - Remaps V2_CTX1 qid9 to ZX279133 WOE TM queues 0x1b1/0x1b3/0x1b5.
 *   - Leaves h1 and pkt_len intact so s5_pad_done zero-pads <60B frames.
 */
static const u64 zx133_woe_tx_pre_egress_hook[28] = {
	/*  0 */ ZFP_CBR13(27, 28, 18, 2, 0U, 1),        /* action != FwdPort(0) -> exit */
	/*  1 */ ZFP_CBR13(27, 8, 7, 1, 1U, 0),          /* r8[7]==1 (QCA Track B) -> exit to s5_woe_tx_cold */
	/*  2 */ ZFP_CBR13(5,  28, 6, 6, 49U, 0),        /* dst_port6 == 49 -> woe */
	/*  3 */ ZFP_CBR13(5,  28, 6, 6, 50U, 0),        /* dst_port6 == 50 -> woe */
	/*  4 */ ZFP_CBR13(27, 28, 6, 6, 51U, 1),        /* dst_port6 != 51 -> exit */
	/*  5 */ ZFP_COPY(17, 0, 24, 0, 14, true),       /* r17 = pkt_len (14b) */
	/*  6 */ ZFP_MOVI(22, 0, 16, 32U, true),         /* r22 = 32 (MT_TXD_SIZE) */
	/*  7 */ ZFP_CBR13(9,  17, 0, 16, 60U, 5),       /* r17 >= 60 -> skip pad clamp */
	/*  8 */ ZFP_MOVI(17, 0, 16, 60U, true),         /* r17 = 60 (matches s5_pad_done) */
	/*  9 */ ZFP_LD_META4(19, 0U),                   /* r19 = META+0 (0x1800) */
	/* 10 */ ZFP_COPY(18, 16, 17, 0, 16, true),      /* r18[31:16] = eff_len */
	/* 11 */ ZFP_ALU6_ADD32(16, 17, 22),             /* r16[15:0]  = eff_len + 32 */
	/* 12 */ ZFP_MOVI(21, 24, 8, 0x01U, true),       /* r21[31:24] = nbuf=1 */
	/* 13 */ ZFP_MOVI(29, 12, 9, 0x01b1U, false),    /* qid9 = 0x1b1 (Band 0 / Q391) */
	/* 14 */ ZFP_COPY(21, 8, 25, 0, 12, false),      /* r21[19:8] = wcid12 (r25[11:0]) */
	/* 15 */ ZFP_CBR13(17, 28, 6, 6, 50U, 1),        /* dst_port6 != 50 -> check 51 */
	/* 16 */ ZFP_MOVI(29, 12, 9, 0x01b3U, false),    /* qid9 = 0x1b3 (Band 1 / Q393) */
	/* 17 */ ZFP_COPY(21, 0, 25, 12, 4, false),      /* r21[3:0] = bss4 (r25[15:12]) */
	/* 18 */ ZFP_CBR13(20, 28, 6, 6, 51U, 1),        /* dst_port6 != 51 -> finalize */
	/* 19 */ ZFP_MOVI(29, 12, 9, 0x01b5U, false),    /* qid9 = 0x1b5 (Band 2 / Q395) */
	/* 20 */ ZFP_MOVI(8, 5, 2, 0U, false),           /* clear r8[6:5]: skip s5_woe_tx_check_cold */
	/* 21 */ ZFP_MOVI(19, 0, 11, 0x0700U, false),    /* r19[10:0] = 0x700 (WOE TX en) */
	/* 22 */ ZFP_ST_META2_HI(18, 48U),               /* META+48 (2B) = eff_len (OEM d16a_133) */
	/* 23 */ ZFP_ST_META2_LO(16, 50U),               /* META+50 (2B) = eff_len + 32 */
	/* 24 */ ZFP_ST_META2_HI(18, 52U),               /* META+52 (2B) = eff_len */
	/* 25 */ ZFP_ST_META4(21, 54U),                  /* META+54 (4B) = {0x01, wcid12, bss4} */
	/* 26 */ ZFP_ST_META4(19, 0U),                   /* META+0  (4B) = r19 */
	/* 27 */ 0ULL,                                   /* EXIT NOP -> hook_ret_pc */
};
static_assert(ARRAY_SIZE(zx133_woe_tx_pre_egress_hook) >= ZTE_NPU_EXT_MIN_SLOTS &&
	      ARRAY_SIZE(zx133_woe_tx_pre_egress_hook) <= ZTE_NPU_EXT_MAX_SLOTS,
	      "zx133_woe_tx_pre_egress_hook slot count out of range");

static void zte_nnp_woe_132_hook_unregister_locked(struct zte_nnp_woe_dev *w)
{
	if (!w)
		return;
	zte_nnp_woe132_rx_mcode_unregister(w);
	if (w->ext_pre_egress_handle) {
		(void)zte_npu_ext_hook_unregister(w->ext_pre_egress_handle);
		w->ext_pre_egress_handle = 0U;
	}
}

static DEFINE_MUTEX(g_woe_singleton_lock);
static struct zte_nnp_woe_dev *g_woe_dev;

struct zte_nnp_woe_dev *zte_nnp_woe_get_singleton(void)
{
	return READ_ONCE(g_woe_dev);
}

int zte_nnp_woe_slice_ddr_ledger(phys_addr_t ddr_phys, size_t ddr_size,
				 void __iomem *ddr_va, bool is_zx279132,
				 struct zte_nnp_woe_ddr_ledger *out)
{
	u32 base32, b, max_bands;

	if (!out || ddr_phys == 0 || upper_32_bits(ddr_phys + ddr_size - 1U))
		return -ERANGE;
	if (!IS_ALIGNED(ddr_phys, SZ_64K))
		return -EINVAL;

	if (is_zx279132) {
		/* HAL-04: ZX279132 WOE DMA physical ceiling `< 0x9ba00000` */
		if (ddr_size < ZTE_NNP_WOE_132_MIN_DDR_BYTES ||
		    (ddr_phys + ddr_size) > ZTE_NNP_WOE_132_DMA_CEILING_PA)
			return -ERANGE;
		max_bands = 2U;
	} else {
		if (ddr_size < ZTE_NNP_WOE_DDR_TOTAL_BYTES)
			return -ENOSPC;
		max_bands = 3U;
	}

	memset(out, 0, sizeof(*out));
	base32 = lower_32_bits(ddr_phys);
	out->base_pa = base32;
	out->total_bytes = (u32)min_t(size_t, ddr_size,
				      ZTE_NNP_WOE_DDR_TOTAL_BYTES);

	if (!is_zx279132) {
		for (b = 0U; b < max_bands; ++b) {
			struct zte_nnp_woe_band_rings *br = &out->bands[b];
			u32 pool_off = ZTE_NNP_WOE_TX_POOL_OFF +
				       b * ZTE_NNP_WOE_TX_BAND_POOL_BYTES;
			u32 ring_off = ZTE_NNP_WOE_RINGS_OFF +
				       b * ZTE_NNP_WOE_BAND_RING_STRIDE;
			u32 txwi_off = ZTE_NNP_WOE_133_TXWI_BOUNCE_OFF +
				       b * ZTE_NNP_WOE_BAND_TXWI_BYTES;
			u32 buf_off  = ZTE_NNP_WOE_133_BUF_RING_OFF +
				       b * ZTE_NNP_WOE_133_BUF_RING_BYTES;
			u32 dmad_off = ZTE_NNP_WOE_133_WFDMA_TX_DMAD_OFF +
				       b * ZTE_NNP_WOE_133_WFDMA_TX_DMAD_BYTES;

			br->tx_pool_pa       = base32 + pool_off;
			br->tx_pool_bytes    = ZTE_NNP_WOE_TX_BAND_POOL_BYTES;
			br->buf_ring_pa      = base32 + buf_off;
			br->tok_ring_pa      = base32 + ring_off + ZTE_NNP_WOE_BAND_TOK_RING_OFF;
			br->cpu_dmad_pa      = base32 + ring_off + ZTE_NNP_WOE_BAND_CPU_DMAD_OFF;
			br->ext_dmad_pa      = base32 + ring_off + ZTE_NNP_WOE_BAND_EXT_DMAD_OFF;
			br->txd_ring_pa      = base32 + ring_off + ZTE_NNP_WOE_BAND_TXD_RING_OFF;
			br->txwi_bounce_pa   = base32 + txwi_off;
			br->wfdma_tx_dmad_pa = base32 + dmad_off;
			if (ddr_va) {
				br->tx_pool_va       = ddr_va + pool_off;
				br->buf_ring_va      = ddr_va + buf_off;
				br->tok_ring_va      = ddr_va + ring_off + ZTE_NNP_WOE_BAND_TOK_RING_OFF;
				br->cpu_dmad_va      = ddr_va + ring_off + ZTE_NNP_WOE_BAND_CPU_DMAD_OFF;
				br->ext_dmad_va      = ddr_va + ring_off + ZTE_NNP_WOE_BAND_EXT_DMAD_OFF;
				br->txd_ring_va      = ddr_va + ring_off + ZTE_NNP_WOE_BAND_TXD_RING_OFF;
				br->txwi_bounce_va   = ddr_va + txwi_off;
				br->wfdma_tx_dmad_va = ddr_va + dmad_off;
			}
		}
		out->tkpla_pa       = base32 + ZTE_NNP_WOE_TKPLA_OFF;
		out->tkpla_bytes    = ZTE_NNP_WOE_TKPLA_RING_BYTES;
		out->tkpla_va       = ddr_va ? (ddr_va + ZTE_NNP_WOE_TKPLA_OFF) : NULL;
		out->reorder_pa     = base32 + ZTE_NNP_WOE_REORDER_OFF;
		out->reorder_stride = ZTE_NNP_WOE_REORDER_STRIDE_133;
		out->reorder_bytes  = ZTE_NNP_WOE_REORDER_TOTAL_133;
		out->rx_slab_pa     = base32 + ZTE_NNP_WOE_RX_SLAB_OFF;
		out->rx_slab_bytes  = ZTE_NNP_WOE_RX_SLAB_TOTAL_BYTES;
		out->rx_slab_slots  = ZTE_NNP_WOE_RX_SLAB_SLOTS;
		out->rx_slab_va     = ddr_va ? (ddr_va + ZTE_NNP_WOE_RX_SLAB_OFF) : NULL;
	} else {
		/* ZX279132 16..32 MiB layout: 2x4 MiB TX + 512 KiB rings + 4 MiB BA + RX_SLAB */
		for (b = 0U; b < 2U; ++b) {
			struct zte_nnp_woe_band_rings *br = &out->bands[b];
			u32 pool_off = b * ZTE_NNP_WOE_TX_BAND_POOL_BYTES;
			u32 ring_off = 0x00800000U + b * ZTE_NNP_WOE_BAND_RING_STRIDE;
			u32 txwi_off = ZTE_NNP_WOE_132_TXWI_BOUNCE_OFF +
				       b * ZTE_NNP_WOE_BAND_TXWI_BYTES;

			br->tx_pool_pa     = base32 + pool_off;
			br->tx_pool_bytes  = ZTE_NNP_WOE_TX_BAND_POOL_BYTES;
			br->buf_ring_pa    = base32 + ring_off + ZTE_NNP_WOE_BAND_BUF_RING_OFF;
			br->tok_ring_pa    = base32 + ring_off + ZTE_NNP_WOE_BAND_TOK_RING_OFF;
			br->cpu_dmad_pa    = base32 + ring_off + ZTE_NNP_WOE_BAND_CPU_DMAD_OFF;
			br->ext_dmad_pa    = base32 + ring_off + ZTE_NNP_WOE_BAND_EXT_DMAD_OFF;
			br->txd_ring_pa    = base32 + ring_off + ZTE_NNP_WOE_BAND_TXD_RING_OFF;
			br->txwi_bounce_pa = base32 + txwi_off;
			if (ddr_size >= 0x01ff0000U) {
				/*
				 * 32 MiB ZX279132 woe_ddr (nomap WC non-cacheable):
				 * Carve 2 x 96 KiB at [+0x1fc0000..+0x1ff0000) for
				 * full 2048-entry WFDMA TX_DMAD, EXT_DMAD, RX_DESC_Q
				 * so non-coherent WOE and dma-coherent PCIe0 share
				 * zero-alias uncached DDR rings (< 0x9ba00000).
				 */
				u32 dma_off = 0x01fc0000U + b * 0x00018000U;

				br->wfdma_tx_dmad_pa = base32 + dma_off;
				br->ext_dmad_pa      = base32 + dma_off + 0x00008000U;
				br->wfdma_rx_desc_pa = base32 + dma_off + 0x00010000U;
			}
			if (ddr_va) {
				br->tx_pool_va     = ddr_va + pool_off;
				br->buf_ring_va    = ddr_va + ring_off + ZTE_NNP_WOE_BAND_BUF_RING_OFF;
				br->tok_ring_va    = ddr_va + ring_off + ZTE_NNP_WOE_BAND_TOK_RING_OFF;
				br->cpu_dmad_va    = ddr_va + ring_off + ZTE_NNP_WOE_BAND_CPU_DMAD_OFF;
				br->ext_dmad_va    = ddr_va + (br->ext_dmad_pa - base32);
				br->txd_ring_va    = ddr_va + ring_off + ZTE_NNP_WOE_BAND_TXD_RING_OFF;
				br->txwi_bounce_va = ddr_va + txwi_off;
				if (br->wfdma_tx_dmad_pa) {
					br->wfdma_tx_dmad_va =
						ddr_va + (br->wfdma_tx_dmad_pa - base32);
					br->wfdma_rx_desc_va =
						ddr_va + (br->wfdma_rx_desc_pa - base32);
				}
			}
		}
		out->reorder_pa     = base32 + 0x00880000U;
		out->reorder_va     = ddr_va ? (ddr_va + 0x00880000U) : NULL;
		out->reorder_stride = ZTE_NNP_WOE_REORDER_STRIDE_132;
		if (ddr_size >= 0x01f00000U) {
			/*
			 * 32 MiB ZX279132 woe_ddr:
			 *   [+0x0880000 .. +0x13d0000): 32 x 362 KiB (0x5a800) BA Reorder
			 *   [+0x1400000 .. +0x1be0000): 4032 x 2 KiB RX_SLAB (256 KiB aligned)
			 *   [+0x1fc0000 .. +0x1ff0000): 2 x 96 KiB WFDMA uncached rings
			 */
			out->reorder_bytes = ZTE_NNP_WOE_REORDER_TOTAL_132;
			out->rx_slab_pa    = base32 + ZTE_NNP_WOE_132_RX_SLAB_32M_OFF;
			out->rx_slab_bytes = ZTE_NNP_WOE_RX_SLAB_TOTAL_BYTES;
			out->rx_slab_va    = ddr_va ?
					     (ddr_va + ZTE_NNP_WOE_132_RX_SLAB_32M_OFF) :
					     NULL;
		} else {
			/* 16 MiB fallback: 11 x 0x5a800 (0x3e3800 <= 4 MiB) before +0xc80000 */
			u32 max_16m_baids = 0x00400000U / ZTE_NNP_WOE_REORDER_STRIDE_132;

			out->reorder_bytes = max_16m_baids * ZTE_NNP_WOE_REORDER_STRIDE_132;
			out->rx_slab_pa    = base32 + 0x00c80000U;
			out->rx_slab_bytes = (u32)min_t(size_t, ddr_size - 0x00c80000U,
							ZTE_NNP_WOE_RX_SLAB_TOTAL_BYTES);
			out->rx_slab_va    = ddr_va ? (ddr_va + 0x00c80000U) : NULL;
		}
		out->rx_slab_slots  = out->rx_slab_bytes / ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;
	}
	return 0;
}

int zte_nnp_woe_resolve_pcie_bar0_bus(struct pci_dev *pdev, bool is_zx279132,
				      u32 *out_bus_addr)
{
	struct pci_bus_region bus_reg;
	struct resource *res;

	if (!pdev || !out_bus_addr)
		return -EINVAL;
	res = &pdev->resource[0];
	if (!(res->flags & IORESOURCE_MEM) || resource_size(res) == 0)
		return -ENODEV;

	/* HAL-05: Translate CPU host-bridge resource to PCI bus address! */
	pcibios_resource_to_bus(pdev->bus, &bus_reg, res);
	if (bus_reg.start == 0 || upper_32_bits(bus_reg.start) != 0U)
		return -ERANGE;

	if (is_zx279132 &&
	    (bus_reg.start < ZTE_NNP_WOE_132_PCIE_BAR0_MIN ||
	     bus_reg.end > ZTE_NNP_WOE_132_PCIE_BAR0_MAX))
		return -ERANGE;

	*out_bus_addr = lower_32_bits(bus_reg.start);
	return 0;
}

int zte_nnp_woe_alloc_band_tokens(enum zte_nnp_woe_profile prof, u8 band_idx,
				  u16 *out_tok_start, u16 *out_tok_count)
{
	if (!out_tok_start || !out_tok_count)
		return -EINVAL;

	switch (prof) {
	case ZTE_WOE_PROF_MTK_CONNAC2:
		if (band_idx == 0U) {
			*out_tok_start = ZTE_NNP_CONNAC2_B0_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC2_B0_TOK_COUNT;
			return 0;
		}
		if (band_idx == 1U) {
			*out_tok_start = ZTE_NNP_CONNAC2_B1_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC2_B1_TOK_COUNT;
			return 0;
		}
		return -ERANGE;

	case ZTE_WOE_PROF_MTK_CONNAC3_2B:
		if (band_idx == 0U) {
			*out_tok_start = ZTE_NNP_CONNAC3_2B_B0_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC3_2B_B0_TOK_COUNT;
			return 0;
		}
		if (band_idx == 1U) {
			*out_tok_start = ZTE_NNP_CONNAC3_2B_B1_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC3_2B_B1_TOK_COUNT;
			return 0;
		}
		return -ERANGE;

	case ZTE_WOE_PROF_MTK_CONNAC3_3B:
		if (band_idx == 0U) {
			*out_tok_start = ZTE_NNP_CONNAC3_3B_B0_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC3_3B_B0_TOK_COUNT;
			return 0;
		}
		if (band_idx == 1U) {
			*out_tok_start = ZTE_NNP_CONNAC3_3B_B1_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC3_3B_B1_TOK_COUNT;
			return 0;
		}
		if (band_idx == 2U) {
			*out_tok_start = ZTE_NNP_CONNAC3_3B_B2_TOK_START;
			*out_tok_count = ZTE_NNP_CONNAC3_3B_B2_TOK_COUNT;
			return 0;
		}
		return -ERANGE;

	default:
		return -EOPNOTSUPP;
	}
}

static void zte_nnp_woe_program_133_templates_locked(struct zte_nnp_woe_dev *w,
						     u8 desc_mode)
{
	unsigned int i;
	u32 v;

	writel(0U, w->regs + ZX133_WOE_TX_RD_PTR_EN);
	/* BIT(0)=tx_dmad_en, BIT(1)=tx_token_en, BIT(2)=QCA_EXT, BIT(3)=tkpla_report */
	writel(desc_mode == 0U ? 0x0000000bU : 0x0000000fU,
	       w->regs + ZX133_WOE_TX_MODE_EN);
	writel(desc_mode == 0U ? 0U : BIT(1), w->regs + ZX133_WOE_RING_STEP_CFG);
	writel(0x10U, w->regs + ZX133_WOE_DMAD_LEN);
	writel(1U, w->regs + ZX133_WOE_TX_CPUDMAD_PRI_EN);
	writel(100U, w->regs + ZX133_WOE_TX_STOP_IN_THD_MIN);
	writel(200U, w->regs + ZX133_WOE_TX_AGAIN_IN_THD_MIN);
	writel(0x00000801U, w->regs + ZX133_WOE_SDP0_LOC_DMAD);
	writel(0x00002801U, w->regs + ZX133_WOE_SDP1_LOC_DMAD);
	/* TM external queue mapping: Ring 0->Q391, Ring 2->Q393, Ring 4->Q395 */
	writel(0x06271187U, w->regs + ZX133_WOE_EXT_QUE_MAP0);
	writel(0x0633198aU, w->regs + ZX133_WOE_EXT_QUE_MAP1);
	{
		u32 ext_delta = readl(w->regs + ZX133_WOE_EXT_QUE_THD_CFG) & 0xfU;
		u32 hi_thd = 0x145U - ext_delta;
		u32 lo_thd = 0xe1U - ext_delta;

		for (i = 0U; i < 6U; ++i) {
			writel(hi_thd, w->regs + ZX133_WOE_TX_RING_HIGH_THD(i));
			writel(lo_thd, w->regs + ZX133_WOE_TX_RING_LOW_THD(i));
		}
		for (i = 0U; i < 3U; ++i) {
			writel(lo_thd, w->regs + ZX133_WOE_TX_TOK_DDR_AEPT_GAP(i));
			writel(0xf0U, w->regs + ZX133_WOE_TX_TOK_AEPT_THD(i));
		}
	}
	v = readl(w->regs + ZX133_WOE_TXQM_4A0C) & ~0x1dU;
	writel(v, w->regs + ZX133_WOE_TXQM_4A0C);
	/* CPU_DMAD 0..2 -> Ring 0/2/4 (`(0<<6) | (2<<3) | 4 = 0x0014`) */
	writel(0x00000014U, w->regs + ZX133_WOE_CPU_DMAD_MAP);
	/* Ring 0->Band 0, Ring 2->Band 1, Ring 4->Band 2 (`(2<<8)|(1<<4)|0`) */
	writel(0x00000210U, w->regs + ZX133_WOE_TX_RING_BAND_SEL);
	writel(0x0000003fU, w->regs + ZX133_WOE_TIMEOUT_EN);

	for (i = 0U; i < 19U; ++i)
		writel(0U, w->regs + ZX133_WOE_DEFAULT_TXD(i));
	for (i = 0U; i < 8U; ++i)
		writel(0U, w->regs + ZX133_WOE_DEFAULT_DMAD(i));

	if (desc_mode == 0U) {
		/* Track A: MediaTek Connac2 / Connac3 76B `MT_TXD + fw_txp` */
		writel(16U, w->regs + ZX133_WOE_TX_DESC_LEN);
		writel(ZTE_NNP_WOE_MTK_TXD_BYTES, w->regs + ZX133_WOE_TXD_LEN);
		writel(0x80000000U, w->regs + ZX133_WOE_DEFAULT_TXD(1));
		writel(0x00010080U, w->regs + ZX133_WOE_DEFAULT_TXD(8));
		writel(0x01000001U, w->regs + ZX133_WOE_DEFAULT_TXD(9));
		writel(0x00000001U, w->regs + ZX133_WOE_DEFAULT_TXD(16));
		writel(0x004c4048U, w->regs + ZX133_WOE_DEFAULT_DMAD(1));
		writel(0U, w->regs + ZX133_WOE_QCA_DMAD_EXT_FLAG);
		for (i = 0U; i < ARRAY_SIZE(zx133_np_sec_mtk_template); ++i)
			writel(zx133_np_sec_mtk_template[i],
			       w->regs + ZX133_WOE_NP_SECTION(i));
		writel(0x0000a801U, w->regs + ZX133_WOE_PAYLOAD_ADDR_LOC_TXD);
		writel(0x00004401U, w->regs + ZX133_WOE_TOKEN_LOC_TXD);
		writel(0U, w->regs + ZX133_WOE_TXD_LOC_RSVD0);
		writel(0U, w->regs + ZX133_WOE_TXD_LOC_RSVD1);

		if (w->ledger.tkpla_pa) {
			if (w->ledger.tkpla_va)
				memset_io(w->ledger.tkpla_va, 0,
					  w->ledger.tkpla_bytes);
			w->tkpla_cons = 0U;
			writel(w->ledger.tkpla_pa, w->regs + ZX133_WOE_TKPLA_SADDR);
			writel(0U, w->regs + ZX133_WOE_TKPLA_WRP);
			writel(0U, w->regs + ZX133_WOE_TKPLA_RDP);
			writel(0U, w->regs + ZX133_WOE_TKPLA_WRP_UPD);
			writel(ZTE_NNP_WOE_TKPLA_DEPTH,
			       w->regs + ZX133_WOE_TKPLA_DEPTH_REG);
			writel(256U, w->regs + ZX133_WOE_TKPLA_INT_THD);
			writel(0x00030d40U, w->regs + ZX133_WOE_TKPLA_INT_TO);
			writel(readl(w->regs + ZX133_WOE_TIMEOUT_EN) | BIT(22),
			       w->regs + ZX133_WOE_TIMEOUT_EN);
			writel(0U, w->regs + ZX133_WOE_TX_INT_STATUS);
			(void)readl(w->regs + ZX133_WOE_TX_INT_STATUS);
			writel(ZX133_WOE_TX_INT_TKPLA_BIT |
			       BIT(6) | BIT(7) | BIT(8),
			       w->regs + ZX133_WOE_TX_INT_EN);
		}
	} else {
		/* Track B (`HAL-18`): Qualcomm `QCN9224/6224` 32B TCL3/REO8 */
		writel(32U, w->regs + ZX133_WOE_TX_DESC_LEN);
		writel(ZTE_NNP_WOE_QCA_TXD_BYTES, w->regs + ZX133_WOE_TXD_LEN);
		writel(0x00204020U, w->regs + ZX133_WOE_DEFAULT_DMAD(1));
		writel(1U, w->regs + ZX133_WOE_QCA_DMAD_EXT_FLAG);
		writel(0x00000801U, w->regs + ZX133_WOE_PAYLOAD_ADDR_LOC_TXD);
		writel(0U, w->regs + ZX133_WOE_TOKEN_LOC_TXD);
		writel(0U, w->regs + ZX133_WOE_TX_INT_EN);
	}

	/* RX proxy global baseline (`RX_MODE_CFG=0x40a1`, `RX_BITMAP_EN=0x3`) */
	writel(0x000040a1U, w->regs + ZX133_WOE_RX_MODE_CFG);
	writel(0x00005010U, w->regs + ZX133_WOE_RX_INTERCEPT_CFG);
	writel(0x00000003U, w->regs + ZX133_WOE_RX_BITMAP_EN);
	writel(0U, w->regs + ZX133_WOE_RX_SDP0_OFFSET);
	writel(0U, w->regs + ZX133_WOE_RX_RD_UPD_EN);
	writel(0x80001e01U, w->regs + ZX133_WOE_RX_LS_LOC);
	writel(0x80000000U, w->regs + ZX133_WOE_RX_SDP0_LOC);
	writel(0U, w->regs + ZX133_WOE_RX_THROW_INT_CLR);
}

static void zte_nnp_woe_program_132_templates_locked(struct zte_nnp_woe_dev *w)
{
	unsigned int i, c;

	for (c = 0U; c < 2U; ++c) {
		u32 base = c * ZX132_WOE_CORE_STRIDE;

		writel(0U, w->regs + base + ZX132_WOE_CTRL);
		writel(0U, w->regs + base + ZX132_WOE_TX_INT_CFG);
		writel(0U, w->regs + base + ZX132_WOE_RX_INT_CFG);
		writel(0U, w->regs + base + ZX132_WOE_MODE);
		writel(0x14U, w->regs + base + ZX132_WOE_NP_SECTIONS_LEN);
		writel(ZTE_NNP_WOE_MTK_TXD_BYTES, w->regs + base + ZX132_WOE_TXD_LEN);
		writel(1U, w->regs + base + ZX132_WOE_CPU_DMAD_PRI);
		writel(0x50U, w->regs + base + ZX132_WOE_DMAD_CFG);
		writel(100000U, w->regs + base + ZX132_WOE_EXTDMAD_RD_TIMEOUT);
		for (i = 0U; i < 19U; ++i)
			writel(0U, w->regs + base + ZX132_WOE_DEFAULT_TXD(i));
		writel(0x80000000U, w->regs + base + ZX132_WOE_DEFAULT_TXD(1));
		writel(0x00010000U, w->regs + base + ZX132_WOE_DEFAULT_TXD(8));
		writel(0x01000001U, w->regs + base + ZX132_WOE_DEFAULT_TXD(9));
		writel(0x00000001U, w->regs + base + ZX132_WOE_DEFAULT_TXD(16));

		for (i = 0U; i < 4U; ++i)
			writel(0U, w->regs + base + ZX132_WOE_DEFAULT_DMAD(i));
		writel(0x004c4048U, w->regs + base + ZX132_WOE_DEFAULT_DMAD(1));
		writel(0U, w->regs + base + ZX132_WOE_TX_TXD_SWAP);

		for (i = 0U; i < ARRAY_SIZE(zx132_np_sec_template); ++i)
			writel(zx132_np_sec_template[i],
			       w->regs + base + ZX132_WOE_NP_SECTION(i));

		writel(0x0006ffffU, w->regs + base + ZX132_WOE_PAYLOAD_LEN_LOC);
		writel(0x0000a801U, w->regs + base + ZX132_WOE_PAYLOAD_ADDR_LOC_TXD);
		writel(0x00004401U, w->regs + base + ZX132_WOE_TOKEN_LOC_TXD);
		writel(0x00000801U, w->regs + base + ZX132_WOE_SDP0_LOC_DMAD);
		writel(0x00002801U, w->regs + base + ZX132_WOE_SDP1_LOC_DMAD);
		writel(0x10U, w->regs + base + ZX132_WOE_TX_TRIGGER_THD);
		/*
		 * Match ZX279133 50 us TX batch aggregation timeout (0x32 us vs
		 * old 0x2710 = 10 ms) so sub-16-packet bursts (ICMP, DNS, TCP
		 * ACKs) flush immediately without 10 ms tail latency;
		 * ZX132_WOE_TX_INT_CFG keeps BIT(0) == 0, adding zero extra
		 * CPU interrupts.
		 */
		writel(0x32U, w->regs + base + ZX132_WOE_TIMEOUT);
		writel(ZTE_NNP_WOE_TX_SLOT_BYTES,
		       w->regs + base + ZX132_WOE_TX_PAYLOAD_SIZE);
		writel(0xffffU, w->regs + base + ZX132_WOE_TX_INVALID_SIGN);
		writel(clamp_t(u32, zx132_tx_int_thd, 1U,
			       ZTE_NNP_WOE_CPU_DMAD_DEPTH - 1U),
		       w->regs + base + ZX132_WOE_TX_INT_THD);
		writel(0U, w->regs + base + ZX132_WOE_TX_INT_CFG);
		writel(0U, w->regs + base + ZX132_WOE_TX_INT_STATUS);
		(void)readl(w->regs + base + ZX132_WOE_TX_INT_STATUS);

		/* RX core baseline (`RX_SWAP = 0x3`, `RX_MODE = 0x20a1`) */
		writel(0x00000003U, w->regs + base + ZX132_WOE_RX_SWAP);
		writel(0x80001e01U, w->regs + base + ZX132_WOE_RX_DESC_LS_LOC);
		writel(0x80000000U, w->regs + base + ZX132_WOE_RX_SDP0_LOC);
		writel(0x000020a1U, w->regs + base + ZX132_WOE_RX_MODE);
		writel(0U, w->regs + base + ZX132_WOE_RX_INT_CFG);
		writel(0xfffffffdU, w->regs + base + ZX132_WOE_RX_INT_CLEAR);
		(void)readl(w->regs + base + ZX132_WOE_RX_INT_CLEAR);
	}
}

void zte_nnp_woe_hw_program_desc_mode(struct zte_nnp_woe_dev *w, u8 desc_mode)
{
	unsigned long flags;

	if (!w || !w->regs)
		return;

	spin_lock_irqsave(&w->mmio_lock, flags);
	if (!w->is_zx279132)
		zte_nnp_woe_program_133_templates_locked(w, desc_mode);
	else if (desc_mode == 0U)
		zte_nnp_woe_program_132_templates_locked(w);
	spin_unlock_irqrestore(&w->mmio_lock, flags);
}

void zte_nnp_woe_hw_band_apply_rings(struct zte_nnp_woe_band_ctx *b)
{
	struct zte_nnp_woe_dev *w;
	const struct zte_nnp_woe_band_rings *br;
	unsigned long flags;

	if (!b || !b->parent || !b->parent->regs ||
	    b->band_idx >= ZTE_NNP_WOE_MAX_BANDS)
		return;
	w = b->parent;
	br = &w->ledger.bands[b->band_idx];

	spin_lock_irqsave(&w->mmio_lock, flags);
	if (!w->is_zx279132) {
		u32 r = b->hw_ring_idx;
		u32 bi = b->band_idx;

		if (b->tx_ring_ready) {
			u32 ptr_en = readl(w->regs + ZX133_WOE_PTR_SET_EN);

			writel(b->wfdma_tx_wr_bus,
			       w->regs + ZX133_WOE_TX_WR_REGADDR(r));
			writel(b->wfdma_tx_rd_bus,
			       w->regs + ZX133_WOE_TX_RD_REGADDR(r));
			if (!b->tx_seeded) {
				writel(ptr_en | BIT(6U + r),
				       w->regs + ZX133_WOE_PTR_SET_EN);
				writel(BIT(6U + r) | BIT(12U + bi) |
				       BIT(17U + bi),
				       w->regs + ZX133_WOE_TX_PTR_CLR_RDY);
				udelay(10);
				writel(0U, w->regs + ZX133_WOE_TX_PTR_CLR_RDY);
			}
			writel(br->txd_ring_pa,
			       w->regs + ZX133_WOE_TX_TXD_RING_BASE(r));
			if (!b->tx_seeded) {
				writel(0U, w->regs + ZX133_WOE_TX_TXD_RING_WR(r));
				writel(0U, w->regs + ZX133_WOE_TX_TXD_RING_RD(r));
			}
			writel(b->tx_ring_depth,
			       w->regs + ZX133_WOE_TX_TXD_RING_DEPTH(r));

			writel(br->tok_ring_pa,
			       w->regs + ZX133_WOE_TX_TOK_RING_BASE(bi));
			writel((b->token_count > 0U &&
				b->token_count <= ZTE_NNP_WOE_RING_DEPTH_MAX) ?
			       (u32)b->token_count : ZTE_NNP_WOE_RING_DEPTH_MAX,
			       w->regs + ZX133_WOE_TX_TOK_RING_DEPTH(bi));
			writel(0xf0U, w->regs + ZX133_WOE_TX_TOK_AEPT_THD(bi));
			writel(0xe1U -
			       (readl(w->regs + ZX133_WOE_EXT_QUE_THD_CFG) & 0xfU),
			       w->regs + ZX133_WOE_TX_TOK_DDR_AEPT_GAP(bi));

			/* `CPU_DMAD_BASE` at `0x445c + 0x1c * band_idx` */
			writel(br->cpu_dmad_pa,
			       w->regs + ZX133_WOE_TX_CPU_DMAD_BASE(bi));
			if (!b->tx_seeded) {
				b->cpu_dmad_rd_acked = 0U;
				b->cpu_dmad_prod = 0U;
				b->cpu_txd_done = 0U;
				b->tx_dmad_rd = 0U;
				b->woe_txd_rd = 0U;
				writel(0U, w->regs + ZX133_WOE_TX_CPU_DMAD_WR(bi));
				writel(0U, w->regs + ZX133_WOE_TX_CPU_DMAD_RD_UPD(bi));
			}
			writel(ZTE_NNP_WOE_CPU_DMAD_DEPTH,
			       w->regs + ZX133_WOE_TX_CPU_DMAD_DEPTH(bi));
			writel(1U, w->regs + ZX133_WOE_TX_CPU_DMAD_INT_THD(bi));
			writel(0x00002710U,
			       w->regs + ZX133_WOE_TX_CPU_DMAD_INT_TO(bi));

			writel(b->wfdma_tx_desc_pa,
			       w->regs + ZX133_WOE_TX_DMAD_RING_BASE(r));
			if (!b->tx_seeded) {
				writel(0U, w->regs + ZX133_WOE_TX_DMAD_RING_WR(r));
				writel(0U, w->regs + ZX133_WOE_TX_DMAD_RING_RD(r));
				writel(0U, w->regs + ZX133_WOE_TX_DMAD_RING_CPU_WR(r));
			}
			writel(b->tx_ring_depth,
			       w->regs + ZX133_WOE_TX_DMAD_RING_DEPTH(r));
			if (!b->tx_seeded) {
				u32 wrp;

				writel(readl(w->regs + ZX133_WOE_PTR_SET_EN) &
				       ~BIT(6U + r),
				       w->regs + ZX133_WOE_PTR_SET_EN);
				/* TX_PTR_CLR_RDY resets TKPLA_WRP; resync SW cons/WRP_UPD/RDP */
				wrp = readl(w->regs + ZX133_WOE_TKPLA_WRP) &
				      (ZTE_NNP_WOE_TKPLA_DEPTH - 1U);
				w->tkpla_cons = wrp;
				writel(wrp, w->regs + ZX133_WOE_TKPLA_WRP_UPD);
				writel(wrp, w->regs + ZX133_WOE_TKPLA_RDP);
				writel(~ZX133_WOE_TX_INT_TKPLA_BIT,
				       w->regs + ZX133_WOE_TX_INT_STATUS);
				(void)readl(w->regs + ZX133_WOE_TX_INT_STATUS);
			}

			writel(16U, w->regs + ZX133_WOE_TX_TRIG_THD(r));
			writel(0x32U, w->regs + ZX133_WOE_TX_TRIG_TO(r));
			writel(readl(w->regs + ZX133_WOE_TIMEOUT_EN) |
			       BIT(1U + r) | BIT(7U + bi) | BIT(10U + r),
			       w->regs + ZX133_WOE_TIMEOUT_EN);
		}
		if (b->rx_ring_ready) {
			u32 ptr_en = readl(w->regs + ZX133_WOE_PTR_SET_EN);

			writel(b->wfdma_rx_wr_bus,
			       w->regs + ZX133_WOE_RX_WR_REGADDR(r));
			writel(b->wfdma_rx_rd_bus,
			       w->regs + ZX133_WOE_RX_RD_REGADDR(r));
			if (!b->rx_seeded)
				writel(ptr_en | BIT(r),
				       w->regs + ZX133_WOE_PTR_SET_EN);
			writel(b->wfdma_rx_desc_pa,
			       w->regs + ZX133_WOE_RX_DESC_Q_BASE(r));
			writel(b->rx_ring_depth,
			       w->regs + ZX133_WOE_RX_DESC_Q_DEPTH(r));
			/* `CP-M7-04`: Never overwrite `RX_DESC_Q_WR` once `rx_seeded`! */
			if (!b->rx_seeded) {
				writel(0U, w->regs + ZX133_WOE_RX_CPU_RD_SOFT(r));
				writel(0U, w->regs + ZX133_WOE_RX_RD_UPD_WOE(r));
				writel(0U, w->regs + ZX133_WOE_RX_CUR_PTR(r));
				writel(0U, w->regs + ZX133_WOE_RX_DESC_Q_RD(r));
				writel(0U, w->regs + ZX133_WOE_RX_DESC_Q_WR(r));
				writel(readl(w->regs + ZX133_WOE_PTR_SET_EN) &
				       ~BIT(r),
				       w->regs + ZX133_WOE_PTR_SET_EN);
			}
			writel(bi == 0U ? 0x100U : 128U,
			       w->regs + ZX133_WOE_RX_DESC_Q_THD(r));
			writel(0x00030d40U,
			       w->regs + ZX133_WOE_RX_DESC_Q_TIMER(r));
		}
	} else {
		u32 cbase = (u32)b->band_idx * ZX132_WOE_CORE_STRIDE;

		if (b->tx_ring_ready && !b->tx_seeded) {
			writel(b->wfdma_tx_wr_bus,
			       w->regs + cbase + ZX132_WOE_TX_TRIGGERQ_WR_ADDR);
			writel(b->wfdma_tx_rd_bus,
			       w->regs + cbase + ZX132_WOE_TX_DMAD_RD_PTR_ADDR);

			writel(br->buf_ring_pa,
			       w->regs + cbase + ZX132_WOE_TX_BUF_RING_BASE);
			writel(ZTE_NNP_WOE_RING_DEPTH_MAX,
			       w->regs + cbase + ZX132_WOE_TX_BUF_RING_DEPTH);

			writel(br->tok_ring_pa,
			       w->regs + cbase + ZX132_WOE_TX_TOK_RING_BASE);
			writel(ZTE_NNP_WOE_RING_DEPTH_MAX,
			       w->regs + cbase + ZX132_WOE_TX_TOK_RING_DEPTH);

			writel(br->txd_ring_pa,
			       w->regs + cbase + ZX132_WOE_TX_TXD_RING_BASE);
			writel(0U, w->regs + cbase + ZX132_WOE_TX_TXD_RING_RD);
			writel(b->tx_ring_depth,
			       w->regs + cbase + ZX132_WOE_TX_TXD_RING_DEPTH);

			b->cpu_dmad_rd_acked = 0U;
			b->cpu_dmad_prod = 0U;	/* HW CPU_DMAD WR/RD reset below */
			b->cpu_txd_done = 0U;
			b->tx_dmad_rd = 0U;	/* WFDMA DIDX / TX_DMAD_RD reset */
			b->woe_txd_rd = 0U;
			b->tx_irq_empty_streak = 0U;
			writel(br->cpu_dmad_pa,
			       w->regs + cbase + ZX132_WOE_CPU_DMAD_BASE);
			writel(0U, w->regs + cbase + ZX132_WOE_CPU_DMAD_WR);
			writel(0U, w->regs + cbase + ZX132_WOE_CPU_DMAD_RD_UPD);
			writel(ZTE_NNP_WOE_CPU_DMAD_DEPTH,
			       w->regs + cbase + ZX132_WOE_CPU_DMAD_DEPTH);

			writel(b->wfdma_tx_desc_pa,
			       w->regs + cbase + ZX132_WOE_TX_DMAD_BASE);
			writel(0U, w->regs + cbase + ZX132_WOE_TX_DMAD_RD);
			writel(0U, w->regs + cbase + ZX132_WOE_TX_DMAD_CPU_WR);
			writel(b->tx_ring_depth,
			       w->regs + cbase + ZX132_WOE_TX_DMAD_DEPTH);

			writel(br->ext_dmad_pa,
			       w->regs + cbase + ZX132_WOE_EXT_DMAD_BASE);
			writel(b->tx_ring_depth,
			       w->regs + cbase + ZX132_WOE_EXT_DMAD_DEPTH);

			writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
			(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
		}
		if (b->rx_ring_ready && !b->rx_seeded) {
			writel(b->wfdma_rx_wr_bus,
			       w->regs + cbase + ZX132_WOE_RX_PCIE_WR_ADDR);
			writel(b->wfdma_rx_desc_pa,
			       w->regs + cbase + ZX132_WOE_RX_DESC_Q_BASE);
			writel(0U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_WR);
			writel(0U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_CPU_RD_PTR);
			writel(b->rx_ring_depth,
			       w->regs + cbase + ZX132_WOE_RX_DESC_Q_DEPTH);
			writel(0x00000080U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_THD);
			writel(0x00030d40U, w->regs + cbase + ZX132_WOE_RX_DESC_Q_TIMER);
			writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
			(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		}
	}
	spin_unlock_irqrestore(&w->mmio_lock, flags);
}

void zte_nnp_woe_hw_band_set_enable(struct zte_nnp_woe_band_ctx *b, bool en)
{
	struct zte_nnp_woe_dev *w;
	unsigned long flags;
	u32 tx_mask, rx_mask, ctrl, i;
	bool any_tx = false, any_rx = false;

	if (!b || !b->parent || !b->parent->regs)
		return;
	w = b->parent;

	spin_lock_irqsave(&w->mmio_lock, flags);
	if (!w->is_zx279132) {
		u32 r = b->hw_ring_idx;
		u32 bi = b->band_idx;
		u32 tbit = BIT(r) | BIT(6U + r) | BIT(12U + bi);
		u32 rbit = BIT(r);
		u32 tx_ser_bits = BIT(r) | BIT(6U + bi) | BIT(9U + bi);

		if (en) {
			/*
			 * Release per-band SER gates in OEM woe_rx_ring_ser_part2
			 * order BEFORE enabling TX_RING_EN / RX_RING_EN.
			 */
			writel(readl(w->regs + ZX133_WOE_TX_SER_MODE) &
			       ~tx_ser_bits,
			       w->regs + ZX133_WOE_TX_SER_MODE);
			writel(readl(w->regs + ZX133_WOE_RX_RING_SER_EN) &
			       ~rbit,
			       w->regs + ZX133_WOE_RX_RING_SER_EN);
			writel(readl(w->regs + ZX133_WOE_PTR_SET_EN) &
			       ~rbit,
			       w->regs + ZX133_WOE_PTR_SET_EN);
			writel(readl(w->regs + ZX133_WOE_RX_SER_CTRL) &
			       ~BIT(12U + r),
			       w->regs + ZX133_WOE_RX_SER_CTRL);
			(void)readl(w->regs + ZX133_WOE_RX_SER_CTRL);
		}

		tx_mask = readl(w->regs + ZX133_WOE_TX_RING_EN);
		rx_mask = readl(w->regs + ZX133_WOE_RX_RING_EN);
		if (en && b->tx_ring_ready)
			tx_mask |= tbit;
		else
			tx_mask &= ~tbit;

		if (en && b->rx_ring_ready && b->rx_offload_en)
			rx_mask |= rbit;
		else
			rx_mask &= ~rbit;

		writel(tx_mask, w->regs + ZX133_WOE_TX_RING_EN);
		writel(rx_mask, w->regs + ZX133_WOE_RX_RING_EN);

		for (i = 0U; i < w->max_bands; ++i) {
			u32 ir = w->bands[i].hw_ring_idx;

			if (tx_mask & BIT(ir))
				any_tx = true;
			if (rx_mask & BIT(ir))
				any_rx = true;
		}
		ctrl = (any_tx ? ZX133_WOE_CTRL_TX_EN : 0U) |
		       (any_rx ? ZX133_WOE_CTRL_RX_EN : 0U) |
		       ((any_tx || any_rx) ? ZX133_WOE_CTRL_GLOBAL_EN : 0U);
		writel(ctrl, w->regs + ZX133_WOE_CTRL);
	} else {
		u32 cbase = (u32)b->band_idx * ZX132_WOE_CORE_STRIDE;

		any_tx = en && b->tx_ring_ready;
		any_rx = en && b->rx_ring_ready && b->rx_offload_en;
		if (!en) {
			writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_CFG);
			writel(0U, w->regs + cbase + ZX132_WOE_RX_INT_CFG);
			writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
			writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
		}
		ctrl = readl(w->regs + cbase + ZX132_WOE_CTRL) &
		       ~(ZX133_WOE_CTRL_TX_EN | ZX133_WOE_CTRL_RX_EN |
			 ZX133_WOE_CTRL_GLOBAL_EN);
		ctrl |= (any_tx ? ZX133_WOE_CTRL_TX_EN : 0U) |
			(any_rx ? ZX133_WOE_CTRL_RX_EN : 0U) |
			((any_tx || any_rx) ? ZX133_WOE_CTRL_GLOBAL_EN : 0U);
		writel(ctrl, w->regs + cbase + ZX132_WOE_CTRL);
		if (en) {
			writel(any_tx ? BIT(1) : 0U,
			       w->regs + cbase + ZX132_WOE_TX_INT_CFG);
			writel(any_rx ? BIT(1) : 0U,
			       w->regs + cbase + ZX132_WOE_RX_INT_CFG);
		}
	}
	spin_unlock_irqrestore(&w->mmio_lock, flags);
	if (!w->is_zx279132)
		(void)nnp_wifi_hw_tx_band_drop(b->band_idx, !en);
}

/* =========================================================================
 * Multi-Vendor Exclusive Lease Machine (`Track A` MTK vs `Track B` QCA 32B)
 * ========================================================================= */

int zte_nnp_woe_claim(enum zte_nnp_woe_profile prof, const char *owner_tag,
		      struct zte_nnp_woe_lease_info *out_info)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	struct nnp_wifi_hw_cfg hw_cfg;
	u8 desc_mode, num_bands;
	unsigned int b;
	int ret = 0;

	if (!w)
		return -ENODEV;
	if (prof <= ZTE_WOE_PROF_NONE || prof > ZTE_WOE_PROF_QCA_ATH12K_32B)
		return -EINVAL;
	if (w->is_zx279132 &&
	    (prof == ZTE_WOE_PROF_MTK_CONNAC3_3B ||
	     prof == ZTE_WOE_PROF_QCA_ATH12K_32B))
		return -EOPNOTSUPP;

	desc_mode = (prof == ZTE_WOE_PROF_QCA_ATH12K_32B) ? 1U : 0U;
	if (w->dts_force_32b_ext && desc_mode == 0U)
		return -EBUSY;

	mutex_lock(&w->lease_lock);
	if (w->active_prof != ZTE_WOE_PROF_NONE && w->active_prof != prof) {
		mutex_unlock(&w->lease_lock);
		return -EBUSY;
	}

	if (w->active_prof == ZTE_WOE_PROF_NONE) {
		bool nnp_is_132 = false;

		w->nnp_ops = nnp_wifi_accel_get_ops(&nnp_is_132);
		if (!w->nnp_ops || nnp_is_132 != w->is_zx279132) {
			mutex_unlock(&w->lease_lock);
			return -EPROBE_DEFER;
		}
		zte_nnp_woe_hw_program_desc_mode(w, desc_mode);

		num_bands = (prof == ZTE_WOE_PROF_MTK_CONNAC3_3B) ?
			    3U : min_t(u8, w->max_bands, 2U);

		memset(&hw_cfg, 0, sizeof(hw_cfg));
		hw_cfg.desc_mode = desc_mode;
		hw_cfg.num_bands = num_bands;
		hw_cfg.rx_offload_en = 1U;
		for (b = 0U; b < num_bands; ++b) {
			hw_cfg.band_ring_idx[b] = w->bands[b].hw_ring_idx;
			hw_cfg.tx_buf_ring_phys[b] = w->ledger.bands[b].buf_ring_pa;
			hw_cfg.tx_buf_ring_depth[b] = w->is_zx279132 ?
				ZTE_NNP_WOE_RING_DEPTH_MAX :
				ZTE_NNP_WOE_133_BUF_RING_DEPTH;
		}
		hw_cfg.tx_buf_max_len = ZTE_NNP_WOE_TX_SLOT_BYTES;
		hw_cfg.reorder_ddr_phys = w->ledger.reorder_pa;
		hw_cfg.reorder_ba_stride = w->ledger.reorder_stride;
		hw_cfg.reorder_num_baids = w->ledger.reorder_stride ?
			min_t(u32, w->ledger.reorder_bytes / w->ledger.reorder_stride,
			      ZTE_NNP_WOE_REORDER_BAIDS) : ZTE_NNP_WOE_REORDER_BAIDS;
		hw_cfg.tu_aging_single = 0x400U;
		hw_cfg.tu_aging_mlo = 0x400U;
		hw_cfg.chip_gen =
			(prof == ZTE_WOE_PROF_QCA_ATH12K_32B) ?
				NNP_WOE_CHIP_QCA32B :
			(prof == ZTE_WOE_PROF_MTK_CONNAC2) ?
				NNP_WOE_CHIP_CONNAC2 : NNP_WOE_CHIP_CONNAC3;

		if (w->ledger.reorder_va && w->ledger.reorder_bytes) {
			memset_io(w->ledger.reorder_va, 0,
				  w->ledger.reorder_bytes);
			wmb();
		}

		ret = nnp_wifi_hw_datapath_config(&hw_cfg, true);
		if (ret) {
			mutex_unlock(&w->lease_lock);
			return ret;
		}
		if (w->is_zx279132 && !w->ext_pre_egress_handle) {
			int hret = zte_npu_ext_hook_register(
				ZTE_NPU_HOOK_PRE_EGRESS, "woe132_tx_meta",
				zx132_woe_tx_pre_egress_hook,
				ARRAY_SIZE(zx132_woe_tx_pre_egress_hook),
				&w->ext_pre_egress_handle);

			if (hret)
				dev_err(w->dev,
					"zte-nnp-wed: ZX132 PRE_EGRESS hook register failed: %d\n",
					hret);
			else
				dev_info(w->dev,
					 "zte-nnp-wed: ZX132 PRE_EGRESS WOE TX META hook active (handle=%u, %zu slots)\n",
					 w->ext_pre_egress_handle,
					 ARRAY_SIZE(zx132_woe_tx_pre_egress_hook));
		} else if (!w->is_zx279132 && desc_mode == 0U &&
			   !w->ext_pre_egress_handle) {
			int hret = zte_npu_ext_hook_register(
				ZTE_NPU_HOOK_PRE_EGRESS, "woe133_tx_meta",
				zx133_woe_tx_pre_egress_hook,
				ARRAY_SIZE(zx133_woe_tx_pre_egress_hook),
				&w->ext_pre_egress_handle);

			if (hret)
				dev_err(w->dev,
					"zte-nnp-wed: ZX133 PRE_EGRESS hook register failed: %d\n",
					hret);
			else
				dev_info(w->dev,
					 "zte-nnp-wed: ZX133 PRE_EGRESS WOE TX META hook active (handle=%u, %zu slots)\n",
					 w->ext_pre_egress_handle,
					 ARRAY_SIZE(zx133_woe_tx_pre_egress_hook));
		}
		if (w->is_zx279132 || prof == ZTE_WOE_PROF_MTK_CONNAC2)
			(void)zte_nnp_woe132_rx_mcode_register(w);
		w->active_prof = prof;
		w->active_num_bands = num_bands;
		strscpy(w->lease_owner, owner_tag ? owner_tag : "unknown",
			sizeof(w->lease_owner));
	}

	if (out_info) {
		memset(out_info, 0, sizeof(*out_info));
		out_info->profile = (u32)w->active_prof;
		out_info->is_zx279132 = w->is_zx279132 ? 1U : 0U;
		out_info->desc_mode = desc_mode;
		out_info->max_bands = w->max_bands;
		out_info->active_bands = w->active_num_bands;
		out_info->reg_phys = (u64)w->reg_phys;
		out_info->ddr_phys = (u64)w->ddr_phys;
		out_info->ddr_size = (u64)w->ddr_size;
	}
	mutex_unlock(&w->lease_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_nnp_woe_claim);

void zte_nnp_woe_release(enum zte_nnp_woe_profile prof, const char *owner_tag)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	(void)owner_tag;
	if (!w)
		return;
	mutex_lock(&w->lease_lock);
	if (w->active_prof == prof && w->active_wed_cnt == 0U) {
		WRITE_ONCE(w->ext_rx_spa_active, false);
		cancel_delayed_work_sync(&w->rx_recycle_work);
		cancel_work_sync(&w->ba_downgrade_work);
		(void)nnp_wifi_hw_reorder_flush_all();
		(void)nnp_wifi_hw_datapath_config(NULL, false);
		zte_nnp_woe_132_hook_unregister_locked(w);
		zte_nnp_woe_tx_clear_token_map(w);
		w->active_prof = ZTE_WOE_PROF_NONE;
		w->active_num_bands = 0U;
		w->lease_owner[0] = '\0';
	}
	mutex_unlock(&w->lease_lock);
}
EXPORT_SYMBOL_GPL(zte_nnp_woe_release);

enum zte_nnp_woe_profile zte_nnp_woe_active_profile(void)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	return w ? READ_ONCE(w->active_prof) : ZTE_WOE_PROF_NONE;
}
EXPORT_SYMBOL_GPL(zte_nnp_woe_active_profile);

/*
 * Reserved Track-B (`QCN9224/6224` `ath12k` `32B TCL3/REO8`) PCIe Inbound iATU
 * doorbell window resolver (`HAL-18` / `FG-NNP-WED-32` / `CP-M6-05`).
 * Strictly gated behind an active `ZTE_WOE_PROF_QCA_ATH12K_32B` lease on `ZX279133`.
 */
int zte_nnp_pcie_map_inbound_iatu(struct pci_dev *pdev,
				  phys_addr_t target_phys,
				  size_t win_bytes,
				  u32 *out_pci_bus_addr)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	if (!pdev || !out_pci_bus_addr ||
	    target_phys != ZTE_WOE_QCA_IATU_TARGET_PHYS ||
	    win_bytes != ZTE_WOE_QCA_IATU_WINDOW_BYTES)
		return -EINVAL;
	if (!w)
		return -ENODEV;
	if (w->is_zx279132)
		return -EOPNOTSUPP;
	if (READ_ONCE(w->active_prof) != ZTE_WOE_PROF_QCA_ATH12K_32B)
		return -EBUSY;

	*out_pci_bus_addr = lower_32_bits(target_phys);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_nnp_pcie_map_inbound_iatu);

/* =========================================================================
 * Platform Driver (`zte,zx279133-woe` & `zte,zx279132-woe`)
 * ========================================================================= */

static int zte_nnp_woe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *mem_np;
	struct reserved_mem *rmem;
	struct resource *res;
	struct clk *woe1_clk;
	struct zte_nnp_woe_dev *w;
	unsigned int b;
	int ret;

	woe1_clk = devm_clk_get_optional_enabled(dev, "woe1-wclk");
	if (IS_ERR(woe1_clk))
		return PTR_ERR(woe1_clk);

	w = devm_kzalloc(dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;

	w->dev = dev;
	w->is_zx279132 = of_device_is_compatible(dev->of_node,
						 "zte,zx279132-woe");
	w->dts_force_32b_ext = of_property_read_bool(dev->of_node,
						     "zte,woe-ext-desc-32b");
	w->eht_rx_win_clamp_en = true;
	w->max_bands = w->is_zx279132 ? 2U : 3U;
	mutex_init(&w->lease_lock);
	spin_lock_init(&w->mmio_lock);
	spin_lock_init(&w->tkpla_lock);
	spin_lock_init(&w->rx_slab_lock);
	zte_nnp_woe_tx_clear_token_map(w);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || resource_size(res) == 0)
		return -EINVAL;
	w->reg_phys = res->start;
	w->reg_size = resource_size(res);
	/*
	 * CRITICAL: Map `woe@19200000` via `devm_ioremap()` (without
	 * `request_mem_region`) so it NEVER triggers `-EBUSY` against
	 * `nppt@19000000` `<0x19000000 0x300000>`!
	 */
	w->regs = devm_ioremap(dev, w->reg_phys, w->reg_size);
	if (!w->regs)
		return -ENOMEM;

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem_np) {
		dev_err(dev, "missing woe_ddr memory-region phandle\n");
		return -ENODEV;
	}
	rmem = of_reserved_mem_lookup(mem_np);
	of_node_put(mem_np);
	if (!rmem)
		return -ENODEV;

	w->ddr_phys = rmem->base;
	w->ddr_size = rmem->size;
	w->ddr_va = devm_ioremap_wc(dev, w->ddr_phys, w->ddr_size);
	if (!w->ddr_va)
		return -ENOMEM;

	ret = zte_nnp_woe_slice_ddr_ledger(w->ddr_phys, w->ddr_size,
					   w->ddr_va, w->is_zx279132,
					   &w->ledger);
	if (ret) {
		dev_err(dev, "invalid woe_ddr %pa size %#zx for %s: %d\n",
			&w->ddr_phys, w->ddr_size,
			w->is_zx279132 ? "zx279132" : "zx279133", ret);
		return ret;
	}
	if (!w->is_zx279132) {
		/*
		 * ZX279133 PCIe0/PCIe1 are dma-coherent while woe@19200000 is
		 * non-coherent. Allocate strictly non-cacheable WFDMA TX_DMAD
		 * and RX_DESC_Q rings (2048 x 16B = 32 KiB each) on the
		 * non-coherent WOE platform device so WOE and MT7916 WFDMA
		 * never observe CPU-cache aliasing on shared descriptor rings.
		 */
		ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
		if (ret) {
			dev_err(dev, "32-bit DMA mask failed: %d\n", ret);
			return ret;
		}
		for (b = 0U; b < w->max_bands; ++b) {
			const size_t ring_sz = ZTE_NNP_WOE_RING_DEPTH_MAX *
					       sizeof(struct zte_nnp_wfdma_desc);
			struct zte_nnp_woe_band_rings *br = &w->ledger.bands[b];
			dma_addr_t tx_pa = 0, rx_pa = 0;
			void *tx_va, *rx_va;

			tx_va = dmam_alloc_coherent(dev, ring_sz, &tx_pa,
						    GFP_KERNEL);
			rx_va = dmam_alloc_coherent(dev, ring_sz, &rx_pa,
						    GFP_KERNEL);
			if (!tx_va || !rx_va ||
			    upper_32_bits(tx_pa) != 0U ||
			    upper_32_bits(rx_pa) != 0U) {
				dev_err(dev,
					"zx133 uncached WFDMA ring alloc failed (band %u)\n",
					b);
				return -ENOMEM;
			}
			br->wfdma_tx_dmad_pa = lower_32_bits(tx_pa);
			br->wfdma_tx_dmad_va = (void __iomem __force *)tx_va;
			br->wfdma_rx_desc_pa = lower_32_bits(rx_pa);
			br->wfdma_rx_desc_va = (void __iomem __force *)rx_va;
		}
	}
	zte_nnp_woe_rx_slab_init(w);
	ret = zte_nnp_woe_rx_napi_init(w);
	if (ret)
		return ret;
	zte_nnp_woe_rx_didx_timer_init(w);
	INIT_DELAYED_WORK(&w->rx_recycle_work, zte_nnp_woe_rx_recycle_work_fn);
	INIT_DELAYED_WORK(&w->ser_quar_gc_work, zte_nnp_woe_ser_quar_gc_work_fn);

	for (b = 0U; b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		bc->parent = w;
		bc->band_idx = (u8)b;
		bc->hw_ring_idx = w->is_zx279132 ? (u8)b : (u8)(2U * b);
		bc->hw_vport = (u8)(NNP_WIFI_VPORT_BAND0 + b);
		spin_lock_init(&bc->tx_lock);
		spin_lock_init(&bc->rx_irq_lock);
		spin_lock_init(&bc->rx_pend_lock);
		INIT_DELAYED_WORK(&bc->tx_irq_heal_work,
				  zte_nnp_woe_132_tx_irq_heal_work_fn);
		INIT_DELAYED_WORK(&bc->rx_irq_heal_work,
				  zte_nnp_woe_132_rx_irq_heal_work_fn);

		if (w->is_zx279132) {
			w->tx_irqs[b] = platform_get_irq_optional(pdev, (int)(2U * b));
			w->rx_irqs[b] = platform_get_irq_optional(pdev, (int)(2U * b + 1U));
		} else if (b == 0U) {
			w->tx_irqs[0] = platform_get_irq_optional(pdev, 0);
			w->rx_irqs[0] = platform_get_irq_optional(pdev, 1);
		} else {
			w->tx_irqs[b] = w->tx_irqs[0];
			w->rx_irqs[b] = w->rx_irqs[0];
		}
	}

	if (!w->is_zx279132 && w->tx_irqs[0] > 0) {
		ret = devm_request_irq(dev, (unsigned int)w->tx_irqs[0],
				       zte_nnp_woe_tx_irq_handler, 0,
				       "zte-nnp-woe-tkpla", w);
		if (ret == 0)
			w->tx_irq_requested = true;
	} else if (w->is_zx279132) {
		for (b = 0U; b < w->max_bands && b < 2U; ++b) {
			u32 cbase = b * ZX132_WOE_CORE_STRIDE;

			writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_CFG);
			writel(0U, w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
			(void)readl(w->regs + cbase + ZX132_WOE_TX_INT_STATUS);
			writel(0U, w->regs + cbase + ZX132_WOE_RX_INT_CFG);
			writel(0xfffffffdU, w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);
			(void)readl(w->regs + cbase + ZX132_WOE_RX_INT_CLEAR);

			if (w->tx_irqs[b] > 0) {
				ret = devm_request_irq(
					dev, (unsigned int)w->tx_irqs[b],
					zte_nnp_woe_132_tx_irq_handler, 0,
					b ? "zte-nnp-woe1-tx" : "zte-nnp-woe0-tx",
					&w->bands[b]);
				if (ret == 0) {
					w->tx_irq_requested = true;
					if (num_online_cpus() > 1)
						irq_set_affinity_hint(
							(unsigned int)w->tx_irqs[b],
							cpumask_of(1));
				}
			}
			if (w->rx_irqs[b] > 0) {
				ret = devm_request_irq(
					dev, (unsigned int)w->rx_irqs[b],
					zte_nnp_woe_132_rx_irq_handler, 0,
					b ? "zte-nnp-woe1-rx" : "zte-nnp-woe0-rx",
					&w->bands[b]);
				if (ret) {
					dev_warn(dev,
						 "zx132 band%u rx irq %d failed: %d\n",
						 b, w->rx_irqs[b], ret);
				} else if (num_online_cpus() > 1) {
					unsigned int rx_cpu;

					if (num_online_cpus() > 3)
						rx_cpu = b ? 3U : 1U;
					else if (num_online_cpus() > 2)
						rx_cpu = 2U;
					else
						rx_cpu = 1U;

					irq_set_affinity_hint(
						(unsigned int)w->rx_irqs[b],
						cpumask_of(rx_cpu));
				}
			}
		}
	}

	spin_lock_init(&w->ba_downgrade_lock);
	INIT_WORK(&w->ba_downgrade_work, zte_nnp_wed_ba_downgrade_work_fn);
	INIT_WORK(&w->bridge_resync_work, zte_nnp_wed_bridge_resync_work_fn);
	atomic_set(&w->bridge_resync_learn, 0);
	(void)nnp_wifi_register_rx_punt_cb(zte_nnp_wed_rx_punt_dispatch, w);

	mutex_lock(&g_woe_singleton_lock);
	if (g_woe_dev) {
		mutex_unlock(&g_woe_singleton_lock);
		zte_nnp_woe_rx_napi_exit(w);
		return -EBUSY;
	}
	WRITE_ONCE(g_woe_dev, w);
	platform_set_drvdata(pdev, w);
	zte_nnp_wed_debugfs_init(w);
	if (zte_nnp_wed_flow_init(w))
		dev_warn(dev, "zte-nnp-wed: Wi-Fi flow offload companion disabled\n");
	if (!w->dts_force_32b_ext)
		rcu_assign_pointer(mtk_soc_wed_ops, &zte_nnp_mtk_wed_ops);
	mutex_unlock(&g_woe_singleton_lock);

	w->netdev_nb.notifier_call = zte_nnp_wed_netdev_event;
	if (register_netdevice_notifier(&w->netdev_nb) == 0)
		w->netdev_nb_registered = true;
	else
		dev_warn(dev, "zte-nnp-wed: netdev notifier registration failed\n");
	(void)nnp_wifi_register_bridge_event_cb(zte_nnp_wed_nnp_bridge_event_cb);

	dev_info(dev,
		 "zte-nnp-wed: %s WOE ready regs=%pa ddr=%pa(%zu MiB) rx_slab=%u slots 32b_ext=%u\n",
		 w->is_zx279132 ? "zx279132" : "zx279133",
		 &w->reg_phys, &w->ddr_phys, w->ddr_size >> 20,
		 w->ledger.rx_slab_slots, w->dts_force_32b_ext ? 1U : 0U);
	return 0;
}

void zte_nnp_woe_ser_reset_exec(struct zte_nnp_woe_dev *w,
				struct mtk_wed_device *wed, bool is_l05)
{
	unsigned long flags;
	unsigned int b;
	bool reset_all;

	if (!w)
		return;
	reset_all = is_l05 || !wed || !w->hif2_wed;
	WRITE_ONCE(w->ser_in_progress, true);

	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || (!reset_all && bc->wed != wed))
			continue;
		zte_nnp_woe_hw_band_set_enable(bc, false);
		bc->started = false;
	}

	/* Drain remaining TKPLA pairs before pulsing hardware SER registers */
	if (!w->is_zx279132)
		(void)zte_nnp_woe_tx_poll_tkpla(w, ZTE_NNP_WOE_TKPLA_DEPTH);

	spin_lock_irqsave(&w->mmio_lock, flags);
	if (w->regs) {
		if (!w->is_zx279132) {
			u32 tx_ser = readl(w->regs + ZX133_WOE_TX_SER_MODE);
			u32 rx_ctrl = readl(w->regs + ZX133_WOE_RX_SER_CTRL);
			u32 rx_ser = readl(w->regs + ZX133_WOE_RX_RING_SER_EN);

			/*
			 * Hold per-band TX/RX SER gates closed until
			 * zte_nnp_woe_hw_band_set_enable(bc, true) runs after
			 * MT_MCU_CMD_NORMAL_STATE (matches OEM/Slot-A).
			 */
			for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
				struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
				u32 r, bi;

				if (!bc->attached || (!reset_all && bc->wed != wed))
					continue;
				r = bc->hw_ring_idx;
				bi = bc->band_idx;
				tx_ser |= BIT(r) | BIT(6U + bi) | BIT(9U + bi);
				rx_ctrl |= BIT(12U + r);
				rx_ser |= BIT(r);
			}
			writel(tx_ser, w->regs + ZX133_WOE_TX_SER_MODE);
			writel(rx_ctrl, w->regs + ZX133_WOE_RX_SER_CTRL);
			writel(rx_ser, w->regs + ZX133_WOE_RX_RING_SER_EN);
			(void)readl(w->regs + ZX133_WOE_RX_RING_SER_EN);
			if (reset_all) {
				u32 wrp = readl(w->regs + ZX133_WOE_TKPLA_WRP) &
					  (ZTE_NNP_WOE_TKPLA_DEPTH - 1U);

				w->tkpla_cons = wrp;
				writel(wrp, w->regs + ZX133_WOE_TKPLA_WRP_UPD);
				writel(wrp, w->regs + ZX133_WOE_TKPLA_RDP);
				writel(~ZX133_WOE_TX_INT_TKPLA_BIT,
				       w->regs + ZX133_WOE_TX_INT_STATUS);
				(void)readl(w->regs + ZX133_WOE_TX_INT_STATUS);
			}
		} else {
			for (b = 0U; b < w->active_num_bands && b < 2U; ++b) {
				u32 cb = b * ZX132_WOE_CORE_STRIDE;

				if (!w->bands[b].attached ||
				    (!reset_all && w->bands[b].wed != wed))
					continue;
				writel(1U, w->regs + cb + ZX132_WOE_SER_CTRL);
				writel(0xffffU, w->regs + cb + ZX132_WOE_TX_RESET_PTRS);
				udelay(2);
				writel(0U, w->regs + cb + ZX132_WOE_TX_RESET_PTRS);
				writel(0U, w->regs + cb + ZX132_WOE_SER_CTRL);
			}
		}
	}
	spin_unlock_irqrestore(&w->mmio_lock, flags);

	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || (!reset_all && bc->wed != wed))
			continue;
		if (!w->is_zx279132)
			(void)nnp_wifi_hw_tx_band_drop(bc->band_idx, true);
		zte_nnp_woe_tx_band_enter_ser(bc);
		zte_nnp_woe_rx_band_quiesce(bc);
		(void)nnp_wifi_hw_bp_reset_band(bc->band_idx, 0U, 0U);
	}

	/* Flush `NPPT + 0x18000` BA reorder & isolate draining `256 KiB` chunks */
	(void)nnp_wifi_hw_reorder_flush_all();
	zte_nnp_woe_rx_enter_ser_quarantine(w);

	if (is_l05)
		w->ser_l05_resets++;
	else
		w->ser_l1_resets++;

	WRITE_ONCE(w->ser_in_progress, false);
	schedule_delayed_work(&w->ser_quar_gc_work, 1);
}

static void zte_nnp_woe_remove(struct platform_device *pdev)
{
	struct zte_nnp_woe_dev *w = platform_get_drvdata(pdev);
	unsigned int b;

	if (!w)
		return;

	/*
	 * Unregister bridge/netdev notifiers and drain `bridge_resync_work`
	 * BEFORE taking `g_woe_singleton_lock` to avoid lock-order inversion
	 * with `rtnl_lock()`.
	 */
	nnp_wifi_unregister_bridge_event_cb(zte_nnp_wed_nnp_bridge_event_cb);
	if (w->netdev_nb_registered) {
		unregister_netdevice_notifier(&w->netdev_nb);
		w->netdev_nb_registered = false;
	}
	cancel_work_sync(&w->bridge_resync_work);

	mutex_lock(&g_woe_singleton_lock);
	nnp_wifi_unregister_rx_punt_cb(zte_nnp_wed_rx_punt_dispatch);
	zte_nnp_wed_flow_exit(w);
	zte_nnp_wed_debugfs_exit(w);
	if (!w->dts_force_32b_ext &&
	    rcu_access_pointer(mtk_soc_wed_ops) == &zte_nnp_mtk_wed_ops) {
		RCU_INIT_POINTER(mtk_soc_wed_ops, NULL);
		synchronize_rcu();
	}
	zte_nnp_woe_rx_didx_timer_stop(w);
	zte_nnp_woe_rx_napi_disable(w);
	cancel_delayed_work_sync(&w->rx_recycle_work);
	cancel_delayed_work_sync(&w->ser_quar_gc_work);
	cancel_work_sync(&w->ba_downgrade_work);
	for (b = 0U; b < w->max_bands; ++b) {
		if (w->is_zx279132) {
			if (w->tx_irqs[b] > 0)
				irq_set_affinity_hint((unsigned int)w->tx_irqs[b],
						      NULL);
			if (w->rx_irqs[b] > 0)
				irq_set_affinity_hint((unsigned int)w->rx_irqs[b],
						      NULL);
		}
		cancel_delayed_work_sync(&w->bands[b].tx_irq_heal_work);
		cancel_delayed_work_sync(&w->bands[b].rx_irq_heal_work);
		WRITE_ONCE(w->bands[b].started, false);
		zte_nnp_woe_hw_band_set_enable(&w->bands[b], false);
		if (w->is_zx279132) {
			if (w->tx_irqs[b] > 0)
				synchronize_irq((unsigned int)w->tx_irqs[b]);
			if (w->rx_irqs[b] > 0)
				synchronize_irq((unsigned int)w->rx_irqs[b]);
		}
		zte_nnp_woe_tx_band_quiesce(&w->bands[b]);
		zte_nnp_woe_rx_band_quiesce(&w->bands[b]);
	}
	if (!w->is_zx279132 && w->tx_irqs[0] > 0)
		synchronize_irq((unsigned int)w->tx_irqs[0]);
	zte_nnp_woe_rx_napi_exit(w);
	if (w->active_prof != ZTE_WOE_PROF_NONE) {
		WRITE_ONCE(w->ext_rx_spa_active, false);
		(void)nnp_wifi_hw_reorder_flush_all();
		(void)nnp_wifi_hw_datapath_config(NULL, false);
		zte_nnp_woe_132_hook_unregister_locked(w);
		zte_nnp_woe_tx_clear_token_map(w);
		w->active_prof = ZTE_WOE_PROF_NONE;
	}
	if (g_woe_dev == w)
		WRITE_ONCE(g_woe_dev, NULL);
	mutex_unlock(&g_woe_singleton_lock);
}

static const struct of_device_id zte_nnp_woe_of_match[] = {
	{ .compatible = "zte,zx279133-woe" },
	{ .compatible = "zte,zx279132-woe" },
	{ }
};
MODULE_DEVICE_TABLE(of, zte_nnp_woe_of_match);

static struct platform_driver zte_nnp_woe_driver = {
	.probe  = zte_nnp_woe_probe,
	.remove = zte_nnp_woe_remove,
	.driver = {
		.name           = "zte-nnp-wed",
		.of_match_table = zte_nnp_woe_of_match,
	},
};
module_platform_driver(zte_nnp_woe_driver);

MODULE_DESCRIPTION("ZTE ZX279133/132 Standard MediaTek WED & Programmable WOE Wi-Fi 6/7 Offload");
MODULE_LICENSE("GPL");
