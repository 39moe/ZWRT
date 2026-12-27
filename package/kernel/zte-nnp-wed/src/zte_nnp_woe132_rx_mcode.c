// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_woe132_rx_mcode.c — ZX279132 Modular 0-CPU WOE RX Pass 1 Microcode
 *
 * Registered dynamically into NNP `PC [4096..8176)` via
 * `zte_npu_ext_spa_prog_register()` (`SPA[49..50] -> alloc_pc`,
 * `SPA[16..17] -> orig_spa[49] (ad80[68])`), keeping `npu-sdk/ppu` and
 * `zx279132/nnp.bin` 100% untouched.
 *
 * Architecture & Safety Net Invariants:
 *   - Mandatory ZX279132 `15x clr.hi (r3..r31)` preamble.
 *   - Silicon-verified `MT_RXD` (`RX_SWAP=3`, `0x1900..0x1962`) sanity &
 *     `hdr_off`/`pkt_len` calculation (`HDR_TRANS==1`, `FCS/ERR==0`, `FRAG==0`).
 *   - V2 ERAM `SDT 17` (`valid & auth & !bridge_punt_cpu & vport6 in 16..47`)
 *     and `SDT 18` (`8x16b` TID BA map `valid[15] | baid6[5:0]`) using strictly
 *     `key_load_540 + se_lookup_002` -> `r32..r35` (0 `0x0533`, 0 `bank2`).
 *   - Fastpath submits 32B `META+0x80..0x9f` to NPPT HW BA Reorder (`p15/q0x1ab`)
 *     which re-injects pure 802.3 frames onto Pass 2 `SPA[16..17] -> ad80[68]`.
 *   - Every non-fastpath frame (mgmt/ctrl/EAPOL/`HDR_TRANS==0`/FCS/FRAG/!auth/
 *     !BA/Flag-9 SW-BA downgrade/diagnostic `woe132_rx_force_punt=1`) punts
 *     cleanly via `0x62` IDM Q11 (Path A) with `RX_DMAD` copied into `meta+0x80`.
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/moduleparam.h>
#include <linux/string.h>

#include "zte_nnp_woe_core.h"

static bool woe132_rx_offload = true;
module_param(woe132_rx_offload, bool, 0444);
MODULE_PARM_DESC(woe132_rx_offload,
		 "Enable ZX279132 modular 0-CPU WOE RX Pass 1 microcode (default true)");

static bool woe132_rx_force_punt;
module_param(woe132_rx_force_punt, bool, 0444);
MODULE_PARM_DESC(woe132_rx_force_punt,
		 "Diagnostic M1 mode: force 100% ZX279132 Pass 1 frames to Q11 0x62 punt");

#define W132_MOVI(dst, dbit, w, imm, clr) \
	((0x0100ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)((dbit) & 0x1fU) << 41) | ((u64)((imm) & 0xffffU) << 25) | \
	 ((u64)((clr) ? 1U : 0U) << 15) | (0x29ULL << 5) | \
	 ((u64)(((w) - 1U) & 0x1fU)))

#define W132_COPY(dst, dbit, src, sbit, w, clr) \
	((0x0500ULL << 48) | ((u64)((dst) & 0x1fU) << 46) | \
	 ((u64)((dbit) & 0x1fU) << 41) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((sbit) & 0x1fU) << 30) | ((u64)((clr) ? 1U : 0U) << 15) | \
	 (0x29ULL << 5) | ((u64)(((w) - 1U) & 0x1fU)))

#define W132_CBR13_REL(rel, src, lsb, w, imm, op) \
	((((op) >= 2U ? 0x0298ULL : 0x0290ULL) << 48) | \
	 ((u64)(((rel) >> 6) & 0x7fU) << 41) | ((u64)((src) & 0x3fU) << 35) | \
	 ((u64)((lsb) & 0x1fU) << 30) | ((u64)(((imm) >> 5) & 0x7ffU) << 19) | \
	 ((u64)((rel) & 0x3fU) << 13) | ((u64)((op) & 7U) << 10) | \
	 ((u64)((imm) & 0x1fU) << 5) | ((u64)(((w) - 1U) & 0x1fU)))

#define W132_BR_REL(yes_rel, no_rel, cond15) \
	((0x0108ULL << 48) | (((u64)(no_rel) & 0xffffULL) << 31) | \
	 (((u64)(yes_rel) & 0xffffULL) << 15) | ((u64)(cond15) & 0x7fffULL))

#define W132_JMP_REL(tgt_rel) \
	W132_BR_REL((tgt_rel), (tgt_rel), 0x0520ULL)

enum w132_lbl {
	LBL_SDT18_W2 = 0,
	LBL_SDT18_W3,
	LBL_SDT18_HALF,
	LBL_SDT18_CHK_VLD,
	LBL_PUNT_17,
	LBL_PUNT_14,
	LBL_PUNT_13,
	LBL_PUNT_1A,
	LBL_PUNT_12,
	LBL_PUNT_BODY,
	LBL_MAX,
};

struct w132_fixup {
	u16 pc;
	u8  kind; /* 0=JMP, 1=BR_YES, 2=CBR13 */
	u8  lbl;
};

struct w132_emit {
	u64 words[ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS];
	u16 len;
	u16 lbl_pc[LBL_MAX];
	struct w132_fixup fixups[48];
	u16 nfix;
	bool overflow;
};

static void w132_put(struct w132_emit *e, u64 w)
{
	if (e->len >= ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS) {
		e->overflow = true;
		return;
	}
	e->words[e->len++] = w;
}

static void w132_mark(struct w132_emit *e, enum w132_lbl lbl)
{
	e->lbl_pc[lbl] = e->len;
}

static void w132_emit_jmp(struct w132_emit *e, enum w132_lbl lbl)
{
	if (e->nfix >= ARRAY_SIZE(e->fixups)) {
		e->overflow = true;
		return;
	}
	e->fixups[e->nfix++] = (struct w132_fixup){ e->len, 0U, (u8)lbl };
	w132_put(e, W132_JMP_REL(0U));
}

static void w132_emit_br(struct w132_emit *e, u16 cond15, enum w132_lbl yes_lbl)
{
	if (e->nfix >= ARRAY_SIZE(e->fixups)) {
		e->overflow = true;
		return;
	}
	e->fixups[e->nfix++] = (struct w132_fixup){ e->len, 1U, (u8)yes_lbl };
	w132_put(e, W132_BR_REL(0U, e->len + 1U, cond15));
}

static void w132_emit_cbr(struct w132_emit *e, u8 src, u8 lsb, u8 w,
			  u16 imm, u8 op, enum w132_lbl tgt_lbl)
{
	if (e->nfix >= ARRAY_SIZE(e->fixups)) {
		e->overflow = true;
		return;
	}
	e->fixups[e->nfix++] = (struct w132_fixup){ e->len, 2U, (u8)tgt_lbl };
	w132_put(e, W132_CBR13_REL(0U, src, lsb, w, imm, op));
}

static int w132_build_pass1(struct w132_emit *e, bool is_zx279132,
			    bool force_punt)
{
	unsigned int k;

	memset(e, 0, sizeof(*e));

	/* Block 0 (15 slots, ZX279132 only): Mandatory 15x clr.hi (r3..r31) */
	if (is_zx279132) {
		for (k = 0U; k < 15U; ++k)
			w132_put(e, 0x0010c0000001001fULL + ((u64)k << 47));
	}

	/* Block 1 (1 slot): Diagnostic M1 force-punt gate */
	if (force_punt)
		w132_emit_jmp(e, LBL_PUNT_14);
	else
		w132_put(e, 0ULL);

	/* Block 2: MT_RXD load + sanity + hdr_off/pkt_len + HDR_TRANS==1 gate */
	w132_put(e, 0x0703400019000520ULL); /* LD r13 <- [0x1900] (1B) */
	w132_put(e, 0x0702c00019220527ULL); /* LD r10:r11 <- [0x1922] (8B) */
	w132_emit_br(e, 0x7000U, LBL_PUNT_14); /* r13[0]==1 -> punt */
	w132_put(e, 0x0703400019320527ULL); /* LD r12:r13 <- [0x1932] (8B) */
	w132_emit_cbr(e, 10U, 28U, 2U, 1U, 1U, LBL_PUNT_17); /* PKT_TYPE != NORMAL */
	w132_emit_cbr(e, 11U, 24U, 4U, 0U, 1U, LBL_PUNT_13); /* FCS/ICV/MIC/CLM err */
	w132_emit_cbr(e, 12U, 23U, 3U, 0U, 1U, LBL_PUNT_13); /* FRAG != 0 */
	w132_put(e, 0x0013e0000000000fULL); /* clr r15 */
	w132_put(e, 0x0520c85cc9638520ULL); /* r3 = group len term A (10924) */
	w132_put(e, 0x0521085cd9c38520ULL); /* r4 = group len term B (10925) */
	w132_put(e, 0x0103e000900031efULL); /* r15[16+] = base RXD hdr_off (10926) */
	w132_put(e, 0x0503e26380000521ULL); /* r15[17:18] <- r12[15:14] HDR_OFF */
	w132_put(e, 0x0600c018040001efULL); /* r3 = r3 + r4 (10928) */
	w132_put(e, 0x0203e07c000601efULL); /* r15[16+] += 0x18 (10929) */
	w132_put(e, 0ULL);                  /* >=1-NOP RAW guard (10930) */
	w132_put(e, 0x0603e07c030001efULL); /* r15[16+] += r3 (10931) */
	w132_put(e, 0x0702400019520523ULL); /* LD r9 <- [0x1952] (4B) */
	w132_put(e, 0x0613c0500f8001efULL); /* r15[15:0] = r10[15:0] - r15[23:16] */
	w132_put(e, 0ULL);                  /* >=1-NOP RAW guard (10934) */
	w132_emit_cbr(e, 15U, 0U, 16U, 0U, 0U, LBL_PUNT_1A); /* pkt_len == 0 */
	w132_emit_br(e, 0x0da0U, LBL_PUNT_17); /* r12[13]==0 (HDR_TRANS==0 -> Path A!) */
	w132_emit_br(e, 0x32e0U, LBL_PUNT_13); /* r11[23]==1 (CM err) */
	w132_emit_br(e, 0x35c0U, LBL_PUNT_17); /* r11[14]==0 (group check) */
	w132_emit_br(e, 0x2140U, LBL_PUNT_17); /* r9[10]==1 (non-fastpath flag) */
	w132_emit_br(e, 0x24e0U, LBL_PUNT_17); /* r9[7]==0  (non-fastpath flag) */

	/* Block 3: V2 ERAM SDT 17 lookup (`wcid = r11[9:0]` on 132 / `r11[10:0]` on 133) -> r32..r35 (0 bank2) */
	w132_emit_cbr(e, 12U, 19U, 1U, 0U, 1U, LBL_PUNT_12); /* TID >= 8 -> punt */
	w132_put(e, W132_COPY(19U, 0U, 11U, 0U, is_zx279132 ? 10U : 11U, true));
	w132_put(e, 0ULL);                                   /* >=1-NOP RAW guard */
	w132_emit_cbr(e, 19U, 0U, is_zx279132 ? 10U : 11U, 0U, 0U, LBL_PUNT_12); /* wcid == 0 -> punt */
	w132_put(e, 0x0540009800000523ULL); /* key_load_540(r19) */
	w132_put(e, 0x0018000220000002ULL); /* se_lookup_002(SDT 17 -> r32..r35) */
	w132_emit_cbr(e, 32U, 30U, 2U, 3U, 1U, LBL_PUNT_12); /* !(valid & auth) */
	w132_emit_cbr(e, 32U, 28U, 1U, 1U, 0U, LBL_PUNT_12); /* bridge_punt_cpu */
	w132_emit_cbr(e, 32U, 0U, 6U, 0U, 0U, LBL_PUNT_12);  /* vport6 == 0 */
	w132_put(e, 0x0700c00018580523ULL); /* LD r3 <- [0x1858] (ingress hw_port/band) */
	w132_put(e, W132_COPY(17U, 26U, 32U, 0U, 6U, true)); /* r17[31:26] = vport6 (16..18), clr=1 */
	if (is_zx279132)
		w132_put(e, 0x028c5c1e800c8005ULL); /* OEM d16b_132[50]: r17[19:14] = free_ring band from r3[31:26] */
	else
		w132_put(e, 0x05045a1e00000521ULL); /* OEM d16b_133[50]: copy r17[14:13] <- r3[25:24] (ring2band) */

	/* Block 4: V2 ERAM SDT 18 lookup (`wcid = r19`) -> r32..r35 (8x16b TID BA) */
	w132_put(e, 0x0540009800000523ULL); /* key_load_540(r19) */
	w132_put(e, 0x0018000240000002ULL); /* se_lookup_002(SDT 18 -> r32..r35) */
	w132_put(e, W132_COPY(27U, 0U, 32U, 0U, 32U, true)); /* default tid[2:1]==0 */
	w132_emit_cbr(e, 12U, 17U, 2U, 1U, 1U, LBL_SDT18_W2);
	w132_put(e, W132_COPY(27U, 0U, 33U, 0U, 32U, true));
	w132_mark(e, LBL_SDT18_W2);
	w132_emit_cbr(e, 12U, 17U, 2U, 2U, 1U, LBL_SDT18_W3);
	w132_put(e, W132_COPY(27U, 0U, 34U, 0U, 32U, true));
	w132_mark(e, LBL_SDT18_W3);
	w132_emit_cbr(e, 12U, 17U, 2U, 3U, 1U, LBL_SDT18_HALF);
	w132_put(e, W132_COPY(27U, 0U, 35U, 0U, 32U, true));
	w132_mark(e, LBL_SDT18_HALF);
	w132_emit_cbr(e, 12U, 16U, 1U, 0U, 0U, LBL_SDT18_CHK_VLD);
	w132_put(e, W132_COPY(27U, 0U, 27U, 16U, 16U, true)); /* tid[0]==1 -> hi16 */
	w132_put(e, 0ULL);                                    /* >=1-NOP RAW guard */
	w132_mark(e, LBL_SDT18_CHK_VLD);
	w132_emit_cbr(e, 27U, 15U, 1U, 0U, 0U, LBL_PUNT_12);  /* !BA_valid -> Path A */

	/* Block 5: 32B META+0x80..0x9f NPPT Reorder Header + p15/q0x1ab COMMIT_EOP */
	w132_put(e, 0x0700c00019620523ULL); /* LD r3 <- [0x1962] (SN in r3[15:4]) */
	w132_put(e, W132_COPY(16U, 14U, 27U, 0U, 6U, true));  /* r16[19:14]=baid6, [13:0]=0 (r16[1:0]=0 normal data) */
	w132_put(e, 0x0704800019020523ULL); /* LD r18 <- [0x1902] (RX_DMAD DW0) */
	w132_put(e, W132_COPY(16U, 20U, 3U, 4U, 12U, false)); /* r16[31:20]=SN12 */
	w132_put(e, 0x0701000019420523ULL); /* LD r4 <- [0x1942] */
	w132_put(e, W132_COPY(19U, 24U, 15U, 16U, 8U, true)); /* r19[31:24]=hdr_off */
	w132_put(e, W132_COPY(19U, 10U, 15U, 0U, 14U, false)); /* r19[23:10]=pkt_len */
	w132_put(e, W132_COPY(19U, 8U, 4U, 0U, 2U, false));   /* r19[9:8]=0x1942[1:0] */
	w132_put(e, W132_COPY(20U, 22U, 9U, 8U, 2U, true));   /* r20[23:22]=0x1952[9:8] */
	w132_put(e, W132_COPY(20U, 11U, 12U, 16U, 4U, false)); /* r20[14:11]=tid4 */
	w132_put(e, W132_COPY(20U, 0U, 11U, 0U, 11U, false)); /* OEM d16b_low_132[59]: r20[10:0]=wcid11 */
	w132_put(e, W132_MOVI(21U, 0U, 16U, 0U, true));       /* r21 = 0 (132 no TCF) */
	w132_put(e, W132_MOVI(22U, 0U, 16U, 0U, true));       /* r22 = 0 (ul_plcr=0) */
	w132_put(e, 0x0015c0000001001fULL);                   /* CLR r23 = 0 */
	w132_put(e, 0ULL);                                    /* >=1-NOP before ST_META8 */
	w132_put(e, 0x040000880000101fULL); /* ST_META8 +0x80 <- r16:r17 */
	w132_put(e, 0x040000980000111fULL); /* ST_META8 +0x88 <- r18:r19 */
	w132_put(e, 0x040000a80000121fULL); /* ST_META8 +0x90 <- r20:r21 */
	w132_put(e, 0x040000b80000131fULL); /* ST_META8 +0x98 <- r22:r23 */
	w132_put(e, 0x0700c00018400523ULL); /* LD r3 <- [0x1840] (meta+0x20) */
	w132_put(e, 0ULL);                  /* >=1-NOP */
	w132_put(e, 0x0100e4004000052dULL); /* r3[31:18] = 0x20 (32B reorder hdr) */
	if (!is_zx279132)
		w132_put(e, 0x0500c09a8000052dULL); /* OEM d16b_133[73]: r3[13:0] <- r19[23:10] (pkt_len) */
	w132_put(e, 0ULL);                  /* >=1-NOP */
	w132_put(e, 0x040000180000041bULL); /* ST_META4 +0x20 <- r3 */
	w132_put(e, 0x0701000018100523ULL); /* LD r4 <- [0x1810] (meta+0x08) */
	w132_put(e, 0x0701400018280523ULL); /* LD r5 <- [0x1828] (meta+0x14) */
	if (is_zx279132)
		w132_put(e, 0x0707800018500523ULL); /* LD r30 <- [0x1850] (meta+0x28) */
	w132_put(e, 0x01010e0356000528ULL); /* r4[15:7] = 0x1ab (NPPT Reorder Q) */
	w132_put(e, 0x010144001e000525ULL); /* r5[7:2] = 0xf (p15) */
	if (is_zx279132) {
		w132_put(e, 0x0107b00000000520ULL); /* r30[24] = 0 */
		w132_put(e, 0ULL);                  /* >=1-NOP before ST_META4 r30 */
	} else {
		w132_put(e, 0ULL);                  /* >=1-NOP before ST_META4 */
	}
	w132_put(e, 0x040000200000011bULL); /* ST_META4 +0x08 <- r4 */
	w132_put(e, 0x040000280000029bULL); /* ST_META4 +0x14 <- r5 */
	if (is_zx279132)
		w132_put(e, 0x040000f00000051bULL); /* ST_META4 +0x28 <- r30 */
	w132_put(e, 0x0018000000000000ULL); /* COMMIT_EOP -> NPPT Reorder */

	/* Block 6: Path A 0x62 IDM Q11 Punt Stubs & Body (d16b_ext_132 + d16b_punt_stub) */
	w132_mark(e, LBL_PUNT_17);
	w132_put(e, W132_MOVI(17U, 24U, 7U, 0x17U, true));
	w132_emit_jmp(e, LBL_PUNT_BODY);

	w132_mark(e, LBL_PUNT_14);
	w132_put(e, W132_MOVI(17U, 24U, 7U, 0x14U, true));
	w132_emit_jmp(e, LBL_PUNT_BODY);

	w132_mark(e, LBL_PUNT_13);
	w132_put(e, W132_MOVI(17U, 24U, 7U, 0x13U, true));
	w132_emit_jmp(e, LBL_PUNT_BODY);

	w132_mark(e, LBL_PUNT_1A);
	w132_put(e, W132_MOVI(17U, 24U, 7U, 0x1aU, true));
	w132_emit_jmp(e, LBL_PUNT_BODY);

	w132_mark(e, LBL_PUNT_12);
	w132_put(e, W132_MOVI(17U, 24U, 7U, 0x12U, true));

	w132_mark(e, LBL_PUNT_BODY);
	w132_put(e, 0x040800001902101fULL); /* MEMMOVE meta+0x80 <- [0x1902] (8B) */
	w132_put(e, 0x040800001912111fULL); /* MEMMOVE meta+0x88 <- [0x1912] (8B) */
	w132_put(e, 0x010500004000852dULL); /* r20 = 0x20 (32B punt len, r20[23:16]=0) */
	w132_put(e, 0x0104200016008524ULL); /* r16[20:16] = 0xb (Q11), r16[15:0]=0 */
	w132_put(e, 0ULL);                  /* >=1-NOP */
	w132_put(e, 0x020420840064c1efULL); /* r16[24:16] += IDM CPU Q base (10990) */
	w132_put(e, 0x01046000c4000527ULL); /* r17[23:16] = 0x62 (trap_type), keep reason */
	w132_put(e, 0x0102800000000520ULL); /* 10876: r10[0] = 0 */
	w132_put(e, 0x0701000018380523ULL); /* 10877: LD r4 <- [0x1838] (meta+0x1c) */
	w132_put(e, 0x0701400018280523ULL); /* 10878: LD r5 <- [0x1828] (meta+0x14) */
	w132_put(e, 0x0707800018100523ULL); /* 10879: LD r30 <- [0x1810] (meta+0x08) */
	w132_put(e, 0x0706000018400523ULL); /* 10880: LD r24 <- [0x1840] (meta+0x20) */
	w132_put(e, 0x0501205000000520ULL); /* 10881: r4[16] <- r10[0] */
	w132_put(e, 0x010144001e000525ULL); /* 10882: r5[7:2] = 0xf (CPU) */
	w132_put(e, 0x050150a400000527ULL); /* 10883: r5[15:8] <- r20[23:16] */
	w132_put(e, 0x05078e8400000528ULL); /* 10884: r30[15:7] <- r16[24:16] (Q11) */
	w132_put(e, 0x050624a00000052dULL); /* 10885: r24[31:18] <- r20[13:0] (0x20) */
	w132_put(e, 0x040000200000039bULL); /* 10886: ST_META4 +0x1c <- r4 */
	w132_put(e, 0x040000280000029bULL); /* 10887: ST_META4 +0x14 <- r5 */
	w132_put(e, 0x040000f00000011bULL); /* 10888: ST_META4 +0x08 <- r30 */
	w132_put(e, 0x040000c00000041bULL); /* 10889: ST_META4 +0x20 <- r24 */
	w132_put(e, 0x0400008000000799ULL); /* 10890: ST_META2 +0x3c <- r16[15:0] */
	w132_put(e, 0x0400008c000007d9ULL); /* 10891: ST_META2 +0x3e <- r17[31:16] */
	w132_put(e, 0x0018000000000000ULL); /* 10892: COMMIT_EOP -> CPU Q11 0x62 */

	if (e->overflow || e->len < ZTE_NPU_EXT_MIN_SLOTS ||
	    e->len > ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS)
		return -E2BIG;

	for (k = 0U; k < e->nfix; ++k) {
		u16 pc = e->fixups[k].pc;
		u16 tgt = e->lbl_pc[e->fixups[k].lbl];
		u64 w = e->words[pc];

		if (tgt <= pc || tgt >= e->len)
			return -EINVAL;
		if (e->fixups[k].kind == 0U) {
			e->words[pc] = W132_JMP_REL(tgt);
		} else if (e->fixups[k].kind == 1U) {
			e->words[pc] = (w & ~(0xffffULL << 15)) |
				       ((u64)tgt << 15);
		} else {
			u64 t_hi = (u64)((tgt >> 6) & 0x7fU);
			u64 t_lo = (u64)(tgt & 0x3fU);

			e->words[pc] = (w & ~((0x7fULL << 41) | (0x3fULL << 13))) |
				       (t_hi << 41) | (t_lo << 13);
		}
	}
	return 0;
}

int zte_nnp_woe132_rx_mcode_register(struct zte_nnp_woe_dev *w)
{
	struct w132_emit *emit;
	struct zte_npu_ext_spa_prog_desc desc;
	u16 alloc_pc = 0U, pass2_pc = 0U;
	const char *soc_tag;
	unsigned int b;
	int ret;

	if (!w)
		return 0;
	soc_tag = w->is_zx279132 ? "ZX132" : "ZX133";
	if (!woe132_rx_offload) {
		dev_info(w->dev,
			 "zte-nnp-wed: %s Pass 1 RX microcode disabled by module param\n",
			 soc_tag);
		return 0;
	}
	if (w->ext_rx_spa_handle)
		return 0;

	emit = kzalloc(sizeof(*emit), GFP_KERNEL);
	if (!emit)
		return -ENOMEM;

	ret = w132_build_pass1(emit, w->is_zx279132, woe132_rx_force_punt);
	if (ret) {
		kfree(emit);
		return ret;
	}

	memset(&desc, 0, sizeof(desc));
	desc.name = w->is_zx279132 ?
		    (woe132_rx_force_punt ? "woe132_rx_force_punt" :
					    "woe132_rx_ingress") :
		    (woe132_rx_force_punt ? "woe133_rx_force_punt" :
					    "woe133_rx_ingress");
	desc.words = emit->words;
	desc.slot_count = emit->len;
	if (w->is_zx279132) {
		desc.pass1_ports_mask = BIT_ULL(49) | BIT_ULL(50);
		desc.pass2_ports_mask = BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE) |
					BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE + 1U);
	} else {
		for (b = 0U; b < w->max_bands && b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
			desc.pass1_ports_mask |= BIT_ULL(49U + 2U * b);
			desc.pass2_ports_mask |= BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE + b);
		}
	}
	desc.out_alloc_pc = &alloc_pc;
	desc.out_pass2_entry_pc = &pass2_pc;

	ret = zte_npu_ext_spa_prog_register(&desc, &w->ext_rx_spa_handle);
	if (ret) {
		dev_warn(w->dev,
			 "zte-nnp-wed: %s Pass 1 RX SPA_PROG register failed (%d)\n",
			 soc_tag, ret);
		w->ext_rx_spa_handle = 0U;
		w->ext_rx_spa_active = false;
	} else {
		w->ext_rx_spa_active = true;
		dev_info(w->dev,
			 "zte-nnp-wed: %s Pass 1 RX SPA_PROG active (%s, handle=%u, pc=%u..%u, %u slots, pass2_pc=%u)\n",
			 soc_tag, desc.name, w->ext_rx_spa_handle, alloc_pc,
			 alloc_pc + ALIGN(emit->len, 4U) - 1U, emit->len,
			 pass2_pc);
	}
	kfree(emit);
	return ret;
}

void zte_nnp_woe132_rx_mcode_unregister(struct zte_nnp_woe_dev *w)
{
	if (!w || !w->ext_rx_spa_handle)
		return;
	(void)zte_npu_ext_spa_prog_unregister(w->ext_rx_spa_handle);
	w->ext_rx_spa_handle = 0U;
	w->ext_rx_spa_active = false;
}
