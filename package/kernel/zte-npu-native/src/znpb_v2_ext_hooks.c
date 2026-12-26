// SPDX-License-Identifier: GPL-2.0-only
/*
 * znpb_v2_ext_hooks.c — Controlled V2-SlotA PPU Dynamic Extension Hook Manager
 *
 * Manages the 3 manifest-declared hook anchors (`HOOK_INGRESS_RAW`,
 * `HOOK_POST_L3`, `HOOK_PRE_EGRESS`) and the `PC [4096..8176)` 4-slot aligned
 * dynamic extension pool (`1,020` blocks, up to 32 concurrent chained modules).
 *
 * Safety invariants:
 *   1. Strict slot count `[5, 50]`, `alloc_slots = ALIGN(slot_count + 1, 4)`,
 *      4-slot alignment inside `[4096, 8176)`.
 *   2. Per-word 59-bit audit: forbids nested `CALL` (`0x0110`), `0x533`,
 *      `bank2` SE window (`SPR[48..51]`), `TRAP` (`0x0080..0x0087`), `RET`,
 *      `LOOP`, `IDLE`/`COMMIT_EOP`, forbidden `LD`/`ST` spaces, out-of-range
 *      branches, and `0-NOP` RAW hazards.
 *   3. High-address verified write BEFORE `-ESTALE` atomic anchor patching.
 *   4. Chain-safe unload (head / middle / tail): predecessor restored & verified
 *      first -> `ZNPB_PPU_ME_NOT_IDLE` micro-engine drain -> `IDLE` scrub ->
 *      100% 4-slot `BIT(12)` readback verification -> bitmap release.
 */
#include <linux/align.h>
#include <linux/bitmap.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/io.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "znpb_v2_kmod.h"
#include "zte_npu_ext_api.h"
#include "zte_npu_v2_uapi.h"
#include "znpb_v2_ext_internal.h"

#define ZV2_EXT_MAX_MODULES		32U
#define ZV2_EXT_MAX_SPA_PROGS		4U
#define ZV2_EXT_MAX_BLOCKS		((ZTE_NPU_EXT_POOL_END - ZTE_NPU_EXT_POOL_START) / 4U)
#define ZV2_EXT_MAX_ALLOC_SLOTS		260U /* ALIGN(256 + 1, 4) */
#define ZV2_EXT_ME_DRAIN_POLLS		200U

struct zv2_ext_mod {
	bool active;
	bool hw_attached;
	u8 hook_id;
	u16 alloc_pc;
	u16 alloc_slots;
	u16 slot_count;
	u16 tail_pc;
	u16 next_pc;
	u32 handle;
	u64 *saved_words;
	char name[ZTE_NPU_V2_EXT_HOOK_NAME_LEN];
	struct list_head link;
};

struct zv2_ext_spa_prog {
	bool active;
	bool hw_attached;
	u16 alloc_pc;
	u16 alloc_slots;
	u16 slot_count;
	u16 pass2_entry_pc;
	u32 handle;
	u64 pass1_ports_mask;
	u64 pass2_ports_mask;
	u32 orig_spa[64];
	u64 *saved_words;
	char name[ZTE_NPU_V2_EXT_HOOK_NAME_LEN];
};

struct zv2_ext_mgr {
	struct znpb_v2_kmod_priv *vpriv;
	bool hooks_ready;
	u16 hook_pc[ZTE_NPU_HOOK_MAX];
	u16 hook_ret_pc[ZTE_NPU_HOOK_MAX];
	u16 pool_start_pc;
	u16 pool_end_pc;
	u16 pool_total_blocks;
	u16 pool_used_blocks;
	u32 next_handle;
	u16 active_count;
	u16 spa_prog_active_count;
	DECLARE_BITMAP(block_bitmap, ZV2_EXT_MAX_BLOCKS);
	struct list_head chains[ZTE_NPU_HOOK_MAX];
	struct zv2_ext_mod mods[ZV2_EXT_MAX_MODULES];
	struct zv2_ext_spa_prog spa_progs[ZV2_EXT_MAX_SPA_PROGS];
	/* Heap-resident staging buffer to keep AArch64 stack frames < 512B */
	u64 stage_words[ZV2_EXT_MAX_ALLOC_SLOTS];
};

static DEFINE_MUTEX(g_zv2_ext_lock);
static struct zv2_ext_mgr *g_zv2_ext_mgr;

static const char *zv2_ext_hook_name(u32 hook_id)
{
	switch (hook_id) {
	case ZTE_NPU_HOOK_INGRESS_RAW:
		return "ingress_raw";
	case ZTE_NPU_HOOK_POST_L3:
		return "post_l3";
	case ZTE_NPU_HOOK_PRE_EGRESS:
		return "pre_egress";
	default:
		return "unknown";
	}
}

static bool zv2_ext_is_bank2_spr(u8 reg)
{
	return reg >= 48U && reg <= 51U;
}

static void zv2_ext_drain_mes(struct znpb_priv *priv)
{
	unsigned int i;

	if (priv->pps_base) {
		for (i = 0; i < ZV2_EXT_ME_DRAIN_POLLS; ++i) {
			if ((readl(priv->pps_base + ZNPB_PPU_ME_NOT_IDLE) & 0xffU) == 0U)
				break;
			udelay(5);
		}
	}
	usleep_range(100, 200);
	mb();
}

static int zv2_ext_read_block4_locked(struct znpb_priv *priv, u32 pc,
				      u64 out_inst[4])
{
	int ret;

	mutex_lock(&priv->np_ind_lock);
	ret = znpb_ppu_read_block4(priv, pc, out_inst);
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

static int zv2_ext_write_block4_locked(struct znpb_priv *priv, u32 pc,
				       const u64 inst[4])
{
	int ret;

	mutex_lock(&priv->np_ind_lock);
	ret = znpb_ppu_write_block4_verified(priv, pc, inst);
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

static int zv2_ext_scrub_and_verify_idle(struct znpb_priv *priv, u16 start_pc,
					 u16 count)
{
	u64 verify4[4];
	u16 off;
	unsigned int i;
	int ret;

	if ((start_pc & 3U) != 0U || (count & 3U) != 0U)
		return -EINVAL;

	mutex_lock(&priv->np_ind_lock);
	ret = znpb_ppu_scrub_idle_range(priv, start_pc, count);
	if (!ret) {
		for (off = 0U; off < count; off += 4U) {
			ret = znpb_ppu_read_block4(priv, start_pc + off, verify4);
			if (ret)
				break;
			for (i = 0U; i < 4U; ++i) {
				if ((verify4[i] & ZNPB_PPU_VALID_59BIT_MASK) !=
				    ZNPB_PPU_INST_IDLE) {
					dev_err(priv->dev,
						"ext-hook: IDLE scrub verify failed at PC %u: %#018llx\n",
						start_pc + off + i, verify4[i]);
					ret = -EIO;
					break;
				}
			}
			if (ret)
				break;
		}
	}
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

static int zv2_ext_patch_jmp_slot(struct znpb_priv *priv, u16 slot_pc,
				  u16 expected_target_pc, u16 new_target_pc)
{
	u64 cluster[4];
	u16 base_pc = slot_pc & ~3U;
	u8 lane = slot_pc & 3U;
	u64 expected_word = ZV2_PPU_ENC_JMP(expected_target_pc);
	u64 new_word = ZV2_PPU_ENC_JMP(new_target_pc);
	int ret;

	mutex_lock(&priv->np_ind_lock);
	ret = znpb_ppu_read_block4(priv, base_pc, cluster);
	if (ret)
		goto out_unlock;

	if ((cluster[lane] & ZNPB_PPU_VALID_59BIT_MASK) != expected_word) {
		dev_warn(priv->dev,
			 "ext-hook: stale anchor/tail at PC %u (got %#018llx expected %#018llx)\n",
			 slot_pc, cluster[lane], expected_word);
		ret = -ESTALE;
		goto out_unlock;
	}

	cluster[lane] = new_word;
	ret = znpb_ppu_write_block4_verified(priv, base_pc, cluster);
out_unlock:
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

/*
 * Strict static instruction audit & local-branch relocation into `out_stage`.
 * Rejects: >59-bit words, nested CALL (0x0110), 0x533, bank2 SE window/SPR
 * [48..51], TRAP/RET/LOOP/IDLE/COMMIT_EOP, forbidden LD/ST windows, backward
 * or out-of-range branches, and 0-NOP RAW register hazards.
 */
static int zv2_ext_validate_and_stage(const u64 *words, u16 slot_count,
				      u16 alloc_pc, u16 alloc_slots,
				      u16 next_pc, bool spa_prog_mode,
				      u64 *out_stage)
{
	int prev_dst = -1;
	u16 max_slots = spa_prog_mode ? ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS :
					ZTE_NPU_EXT_MAX_SLOTS;
	u16 min_alloc = spa_prog_mode ? slot_count : (u16)(slot_count + 1U);
	bool saw_commit_eop = false;
	u16 i;

	if (!words || !out_stage)
		return -EINVAL;
	if (slot_count < ZTE_NPU_EXT_MIN_SLOTS || slot_count > max_slots)
		return -EINVAL;
	if ((alloc_pc & 3U) != 0U || (alloc_slots & 3U) != 0U ||
	    alloc_slots < min_alloc || alloc_slots > ZV2_EXT_MAX_ALLOC_SLOTS)
		return -EINVAL;
	if (alloc_pc < ZTE_NPU_EXT_POOL_START ||
	    (u32)alloc_pc + (u32)alloc_slots > ZTE_NPU_EXT_POOL_END)
		return -ERANGE;

	for (i = 0U; i < slot_count; ++i) {
		u64 w = words[i];
		u16 op16;

		if ((w & ~ZNPB_PPU_VALID_59BIT_MASK) != 0ULL)
			return -EINVAL;

		/* Pure NOP */
		if (w == 0ULL) {
			out_stage[i] = 0ULL;
			prev_dst = -1;
			continue;
		}

		op16 = (u16)((w >> 48) & 0xffffU);

		/* Forbid nested CALL (0x0110) and RET/CALL control family */
		if (op16 == 0x0110U || (op16 >= 0x0110U && op16 <= 0x011fU))
			return -EPERM;

		/* Forbid TRAP (0x0080..0x0087) and LOOP (0x02c0..0x02ff) */
		if ((op16 & 0xfff8U) == 0x0080U ||
		    (op16 >= 0x02c0U && op16 <= 0x02ffU))
			return -EPERM;

		/* SPA-prog-only: CLR / clr.hi (`0x0010..0x0017`, mandatory 132 preamble) */
		if (spa_prog_mode && op16 >= 0x0010U && op16 <= 0x0017U) {
			u64 low41 = w & 0x000001ffffffffffULL;

			if (low41 != 0x000000000001001fULL &&
			    low41 != 0x000000000000001fULL &&
			    low41 != 0x000000000000000fULL)
				return -EPERM;
			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* 0x0018 SE/Special family: forbid 0x533, IDLE, bank2 SE; EOP only in spa_prog_mode */
		if (op16 == 0x0018U) {
			u16 low12 = (u16)(w & 0x0fffU);
			u8 b25, off, rb, span;

			if (spa_prog_mode && w == 0x0018000000000000ULL) {
				out_stage[i] = w;
				saw_commit_eop = true;
				prev_dst = -1;
				continue;
			}
			if (low12 == 0x0533U)
				return -EPERM;
			if (low12 != 0x0002U && low12 != 0x0004U)
				return -EPERM;

			b25 = (u8)((w >> 25) & 1U);
			off = (u8)((w >> 22) & 7U);
			rb = (u8)(32U + 16U * b25 + 2U * off);
			span = (low12 == 0x0004U) ? 8U : 4U;
			if (rb <= 51U && (u16)(rb + span) > 48U)
				return -EOPNOTSUPP;

			out_stage[i] = w;
			prev_dst = -1;
			continue;
		}

		/* MOVI (0x0100..0x0107) */
		if (op16 >= 0x0100U && op16 <= 0x0107U) {
			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* Local 16-bit BR / CondBr0108 (0x0108) */
		if (op16 == 0x0108U) {
			u16 yes_rel = (u16)((w >> 15) & 0xffffU);
			u64 patched = w;

			if (yes_rel <= i || yes_rel >= slot_count)
				return -EINVAL;
			patched = (patched & ~(0xffffULL << 15)) |
				  ((u64)(alloc_pc + yes_rel) << 15);

			if ((w & 0x7fffULL) != 0x0520ULL) {
				u16 no_rel = (u16)((w >> 31) & 0xffffU);

				if (no_rel <= i || no_rel >= slot_count)
					return -EINVAL;
				patched = (patched & ~(0xffffULL << 31)) |
					  ((u64)(alloc_pc + no_rel) << 31);
			} else {
				patched = (patched & ~(0xffffULL << 31)) |
					  ((u64)(alloc_pc + yes_rel) << 31);
			}
			out_stage[i] = patched;
			prev_dst = -1;
			continue;
		}

		/*
		 * SPA-prog-only: ALU reg-imm bitfield ops (`0x0288..0x028f`,
		 * e.g. OEM `d16b_low_132[50]` `0x028c5c1e800c8005ULL`, NOT CBR13).
		 */
		if (spa_prog_mode && op16 >= 0x0288U && op16 <= 0x028fU) {
			u8 src = (u8)((w >> 35) & 0x3fU);

			if (zv2_ext_is_bank2_spr(src))
				return -EOPNOTSUPP;
			if (prev_dst >= 0 && src == (u8)prev_dst)
				return -EINVAL;
			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* Local compact CBR13 (0x0280..0x02bf, 0x0680..0x06bf) */
		if ((op16 >= 0x0280U && op16 <= 0x02bfU) ||
		    (op16 >= 0x0680U && op16 <= 0x06bfU)) {
			u8 src = (u8)((w >> 35) & 0x3fU);
			u16 tgt_rel = (u16)((((w >> 41) & 0x7fU) << 6) |
					    ((w >> 13) & 0x3fU));
			u16 abs_tgt;
			u64 t_hi, t_lo, clr_mask;

			if (zv2_ext_is_bank2_spr(src))
				return -EOPNOTSUPP;
			if (prev_dst >= 0 && src == (u8)prev_dst)
				return -EINVAL;
			if (tgt_rel <= i || tgt_rel >= slot_count)
				return -EINVAL;
			abs_tgt = alloc_pc + tgt_rel;
			if (abs_tgt >= 8192U)
				return -ERANGE;

			t_hi = (u64)((abs_tgt >> 6) & 0x7fU);
			t_lo = (u64)(abs_tgt & 0x3fU);
			clr_mask = ~((0x7fULL << 41) | (0x3fULL << 13));
			out_stage[i] = (w & clr_mask) | (t_hi << 41) | (t_lo << 13);
			prev_dst = -1;
			continue;
		}

		/* ST meta / packet (0x0400) */
		if (op16 == 0x0400U) {
			u16 mid16 = (u16)((w >> 16) & 0xffffU);
			u16 boff = (u16)((w >> 5) & 0x3ffU);
			u8 low5 = (u8)(w & 0x1fU);
			u8 src = (u8)((w >> 35) & 0x3fU);

			if ((low5 & 0x10U) != 0U) {
				u16 wbytes = (low5 == 0x1fU) ? 8U :
					     (u16)((low5 & 3U) + 1U);
				if (mid16 != 0U ||
				    (boff < 16U && (boff + wbytes) > 12U))
					return -EPERM;
			} else if (mid16 >= 2U) {
				return -EPERM;
			}
			if (zv2_ext_is_bank2_spr(src))
				return -EOPNOTSUPP;
			if ((w & 7ULL) == 7ULL &&
			    (zv2_ext_is_bank2_spr(src & ~1U) ||
			     zv2_ext_is_bank2_spr(src | 1U)))
				return -EOPNOTSUPP;
			if (prev_dst >= 0) {
				if (src == (u8)prev_dst)
					return -EINVAL;
				if ((w & 7ULL) == 7ULL &&
				    ((src & ~1U) == (u8)prev_dst ||
				     (src | 1U) == (u8)prev_dst))
					return -EINVAL;
			}

			out_stage[i] = w;
			prev_dst = -1;
			continue;
		}

		/* SPA-prog-only: MEMMOVE `0x0408` strictly from thread-buf 0x1900..0x197f -> meta+0x80..0xbf */
		if (spa_prog_mode && op16 == 0x0408U) {
			u16 src_addr = (u16)((w >> 16) & 0xffffU);
			u16 dst_off = (u16)((w >> 5) & 0x3ffU);

			if (src_addr < 0x1900U || src_addr > 0x197fU ||
			    dst_off < 0x80U || dst_off > 0xbfU)
				return -EPERM;
			out_stage[i] = w;
			prev_dst = -1;
			continue;
		}

		/* SPA-prog-only: ALUI (0x0200..0x027f) */
		if (spa_prog_mode && op16 >= 0x0200U && op16 <= 0x027fU) {
			u8 sa = (u8)((w >> 35) & 0x3fU);

			if (zv2_ext_is_bank2_spr(sa))
				return -EOPNOTSUPP;
			if (prev_dst >= 0 && sa == (u8)prev_dst)
				return -EINVAL;
			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* COPY (0x0500..0x0507; SPA-prog also permits bit-extract 0x0520..0x0527) */
		if ((op16 >= 0x0500U && op16 <= 0x0507U) ||
		    (spa_prog_mode && op16 >= 0x0520U && op16 <= 0x0527U)) {
			u8 src = (u8)((w >> 35) & 0x3fU);

			if (zv2_ext_is_bank2_spr(src))
				return -EOPNOTSUPP;
			if (prev_dst >= 0 && src == (u8)prev_dst)
				return -EINVAL;

			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* ALU / shift / bitop (0x0540..0x057f, 0x0600..0x067f) */
		if ((op16 >= 0x0540U && op16 <= 0x057fU) ||
		    (op16 >= 0x0600U && op16 <= 0x067fU)) {
			u8 sa = (u8)((w >> 35) & 0x3fU);

			if (zv2_ext_is_bank2_spr(sa))
				return -EOPNOTSUPP;
			if (op16 >= 0x0540U && op16 <= 0x057fU &&
			    (w & 0x1fULL) == 7ULL &&
			    (zv2_ext_is_bank2_spr(sa & ~1U) ||
			     zv2_ext_is_bank2_spr(sa | 1U)))
				return -EOPNOTSUPP;
			if (prev_dst >= 0 && sa == (u8)prev_dst)
				return -EINVAL;

			if (op16 >= 0x0600U && op16 <= 0x067fU) {
				u8 sb = (u8)((w >> 24) & 0x3fU);

				if (zv2_ext_is_bank2_spr(sb))
					return -EOPNOTSUPP;
				if (prev_dst >= 0 && sb == (u8)prev_dst)
					return -EINVAL;
			}

			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* LD meta / ERAM / packet (0x0700..0x07ff) */
		if ((op16 & 0xff00U) == 0x0700U) {
			u16 addr16 = (u16)((w >> 16) & 0xffffU);
			u16 space = addr16 & 0xf800U;

			if (space == 0x2000U || space == 0x3800U ||
			    (addr16 & 1U) != 0U ||
			    (space == 0x3000U && (addr16 & 0x07feU) != 0U))
				return -EPERM;

			out_stage[i] = w;
			prev_dst = (int)((w >> 46) & 0x1fU);
			continue;
		}

		/* Any unknown / unapproved control-flow or special opcode */
		return -EPERM;
	}

	if (spa_prog_mode) {
		if (!saw_commit_eop)
			return -EINVAL;
		for (i = slot_count; i < alloc_slots; ++i)
			out_stage[i] = ZNPB_PPU_INST_IDLE;
	} else {
		/* Append mandatory chained tail JMP(next_pc) and IDLE alignment padding */
		out_stage[slot_count] = ZV2_PPU_ENC_JMP(next_pc);
		for (i = slot_count + 1U; i < alloc_slots; ++i)
			out_stage[i] = ZNPB_PPU_INST_IDLE;
	}

	return 0;
}

static struct zv2_ext_mod *zv2_ext_alloc_mod_slot_locked(struct zv2_ext_mgr *mgr)
{
	unsigned int i;

	for (i = 0U; i < ZV2_EXT_MAX_MODULES; ++i) {
		if (!mgr->mods[i].active)
			return &mgr->mods[i];
	}
	return NULL;
}

static struct zv2_ext_mod *zv2_ext_find_mod_locked(struct zv2_ext_mgr *mgr,
						   u32 handle)
{
	unsigned int i;

	if (!handle)
		return NULL;
	for (i = 0U; i < ZV2_EXT_MAX_MODULES; ++i) {
		if (mgr->mods[i].active && mgr->mods[i].handle == handle)
			return &mgr->mods[i];
	}
	return NULL;
}

static int zv2_ext_hw_install_mod_locked(struct zv2_ext_mgr *mgr,
					 struct zv2_ext_mod *mod)
{
	struct znpb_priv *priv = &mgr->vpriv->base;
	struct zv2_ext_mod *old_head = NULL;
	unsigned long start_blk;
	u16 alloc_slots, num_blks, alloc_pc, anchor_pc, next_pc, off;
	u64 cluster[4];
	int ret;

	if (!mgr->hooks_ready || !priv->pps_base || !mod->saved_words)
		return -ENODEV;

	alloc_slots = ALIGN(mod->slot_count + 1U, 4U);
	num_blks = alloc_slots / 4U;

	start_blk = bitmap_find_next_zero_area(mgr->block_bitmap,
					       mgr->pool_total_blocks,
					       0U, num_blks, 0U);
	if (start_blk >= mgr->pool_total_blocks)
		return -ENOSPC;

	alloc_pc = mgr->pool_start_pc + (u16)(start_blk * 4U);
	if ((alloc_pc & 3U) != 0U || alloc_pc < ZTE_NPU_EXT_POOL_START ||
	    (u32)alloc_pc + (u32)alloc_slots > mgr->pool_end_pc ||
	    (u32)alloc_pc + (u32)alloc_slots > ZTE_NPU_EXT_POOL_END)
		return -ERANGE;

	anchor_pc = mgr->hook_pc[mod->hook_id];
	if (!list_empty(&mgr->chains[mod->hook_id]))
		old_head = list_first_entry(&mgr->chains[mod->hook_id],
					    struct zv2_ext_mod, link);
	next_pc = old_head ? old_head->alloc_pc : mgr->hook_ret_pc[mod->hook_id];

	ret = zv2_ext_validate_and_stage(mod->saved_words, mod->slot_count,
					 alloc_pc, alloc_slots, next_pc, false,
					 mgr->stage_words);
	if (ret)
		return ret;

	/* Pre-check anchor before touching high IRAM so stale anchor aborts early */
	ret = zv2_ext_read_block4_locked(priv, anchor_pc & ~3U, cluster);
	if (ret)
		return ret;
	if ((cluster[anchor_pc & 3U] & ZNPB_PPU_VALID_59BIT_MASK) !=
	    ZV2_PPU_ENC_JMP(next_pc))
		return -ESTALE;

	/* Step 1: Write high-address extension code & verify every 4-slot block */
	for (off = 0U; off < alloc_slots; off += 4U) {
		ret = zv2_ext_write_block4_locked(priv, alloc_pc + off,
						  &mgr->stage_words[off]);
		if (ret) {
			(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc,
							    alloc_slots);
			return ret;
		}
	}

	/* Step 2: Atomically re-verify anchor (-ESTALE guard) and hook JMP */
	ret = zv2_ext_patch_jmp_slot(priv, anchor_pc, next_pc, alloc_pc);
	if (ret) {
		(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc, alloc_slots);
		return ret;
	}

	bitmap_set(mgr->block_bitmap, start_blk, num_blks);
	mgr->pool_used_blocks += num_blks;

	mod->alloc_pc = alloc_pc;
	mod->alloc_slots = alloc_slots;
	mod->tail_pc = alloc_pc + mod->slot_count;
	mod->next_pc = next_pc;
	mod->hw_attached = true;
	list_add(&mod->link, &mgr->chains[mod->hook_id]);
	mgr->active_count++;
	return 0;
}

static int zv2_ext_register_locked(struct zv2_ext_mgr *mgr,
				   enum zte_npu_ext_hook_id hook_id,
				   const char *name, const u64 *words,
				   u16 slot_count, u32 *out_handle,
				   u16 *out_alloc_pc, u16 *out_alloc_slots)
{
	struct znpb_priv *priv = &mgr->vpriv->base;
	struct zv2_ext_mod *mod;
	u64 *copy;
	u32 handle;
	int ret;

	if ((u32)hook_id >= ZTE_NPU_HOOK_MAX || !words || !out_handle)
		return -EINVAL;
	if (!mgr->hooks_ready || !priv->pps_base || !mgr->vpriv->v2_drv ||
	    !mgr->vpriv->v2_drv->fw_loaded)
		return -ENODEV;
	if (slot_count < ZTE_NPU_EXT_MIN_SLOTS ||
	    slot_count > ZTE_NPU_EXT_MAX_SLOTS)
		return -EINVAL;

	mod = zv2_ext_alloc_mod_slot_locked(mgr);
	if (!mod)
		return -ENOSPC;

	copy = kmemdup(words, (size_t)slot_count * sizeof(u64), GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	handle = ++mgr->next_handle;
	if (!handle)
		handle = ++mgr->next_handle;

	memset(mod, 0, sizeof(*mod));
	INIT_LIST_HEAD(&mod->link);
	mod->active = true;
	mod->hook_id = (u8)hook_id;
	mod->slot_count = slot_count;
	mod->handle = handle;
	mod->saved_words = copy;
	strscpy(mod->name, (name && name[0]) ? name : "unnamed",
		sizeof(mod->name));

	ret = zv2_ext_hw_install_mod_locked(mgr, mod);
	if (ret) {
		kfree(mod->saved_words);
		memset(mod, 0, sizeof(*mod));
		return ret;
	}

	*out_handle = handle;
	if (out_alloc_pc)
		*out_alloc_pc = mod->alloc_pc;
	if (out_alloc_slots)
		*out_alloc_slots = mod->alloc_slots;
	return 0;
}

static int zv2_ext_unregister_locked(struct zv2_ext_mgr *mgr, u32 handle)
{
	struct znpb_priv *priv = &mgr->vpriv->base;
	struct zv2_ext_mod *mod;
	struct zv2_ext_mod *prev_mod = NULL;
	u16 pred_pc, start_blk, num_blks;
	int ret = 0;

	mod = zv2_ext_find_mod_locked(mgr, handle);
	if (!mod)
		return -ENOENT;

	if (mod->hw_attached) {
		/* Step 1: Restore predecessor (anchor if head, else prev module tail JMP) */
		if (mod->link.prev == &mgr->chains[mod->hook_id]) {
			pred_pc = mgr->hook_pc[mod->hook_id];
		} else {
			prev_mod = list_prev_entry(mod, link);
			pred_pc = prev_mod->tail_pc;
		}

		ret = zv2_ext_patch_jmp_slot(priv, pred_pc, mod->alloc_pc, mod->next_pc);
		if (ret)
			return ret;

		if (prev_mod)
			prev_mod->next_pc = mod->next_pc;

		/* Step 2: Drain all micro-engines before scrubbing freed IRAM slots */
		zv2_ext_drain_mes(priv);

		/* Step 3: Scrub freed range to IDLE and verify 100% readback == IDLE */
		ret = zv2_ext_scrub_and_verify_idle(priv, mod->alloc_pc, mod->alloc_slots);
		if (ret)
			return ret;

		/* Step 4: Release bitmap and module slot */
		start_blk = (mod->alloc_pc - mgr->pool_start_pc) / 4U;
		num_blks = mod->alloc_slots / 4U;
		bitmap_clear(mgr->block_bitmap, start_blk, num_blks);
		if (mgr->pool_used_blocks >= num_blks)
			mgr->pool_used_blocks -= num_blks;
		else
			mgr->pool_used_blocks = 0U;

		list_del_init(&mod->link);
		mod->hw_attached = false;
		if (mgr->active_count > 0U)
			mgr->active_count--;
	}

	kfree(mod->saved_words);
	mod->saved_words = NULL;
	mod->active = false;
	return ret;
}

static int zv2_ext_run_selftest_locked(struct zv2_ext_mgr *mgr,
				       struct zte_npu_v2_ext_hook_req *req)
{
	static const u64 nop5[5] = { 0ULL, 0ULL, 0ULL, 0ULL, 0ULL };
	static const u64 bad_call[5] = {
		(0x0110ULL << 48), 0ULL, 0ULL, 0ULL, 0ULL
	};
	static const u64 bad_533[5] = {
		(0x0018ULL << 48) | 0x0533ULL, 0ULL, 0ULL, 0ULL, 0ULL
	};
	static const u64 bad_59bit[5] = {
		(1ULL << 60), 0ULL, 0ULL, 0ULL, 0ULL
	};
	static const u64 good_spa5[5] = {
		0x0010c0000001001fULL, 0ULL, 0ULL, 0ULL, 0x0018000000000000ULL
	};
	u32 hook_id = (req->hook_id < ZTE_NPU_HOOK_MAX) ?
		      req->hook_id : ZTE_NPU_HOOK_INGRESS_RAW;
	u32 handle = 0U;
	u16 alloc_pc = 0U, alloc_slots = 0U;
	int ret;

	/* Negative audit self-checks (must all fail before touching hardware) */
	if (zv2_ext_validate_and_stage(bad_call, 5U, ZTE_NPU_EXT_POOL_START, 8U,
				       mgr->hook_ret_pc[hook_id], false,
				       mgr->stage_words) == 0)
		return -EFAULT;
	if (zv2_ext_validate_and_stage(bad_533, 5U, ZTE_NPU_EXT_POOL_START, 8U,
				       mgr->hook_ret_pc[hook_id], false,
				       mgr->stage_words) == 0)
		return -EFAULT;
	if (zv2_ext_validate_and_stage(bad_533, 5U, ZTE_NPU_EXT_POOL_START, 8U,
				       0U, true, mgr->stage_words) == 0)
		return -EFAULT;
	if (zv2_ext_validate_and_stage(bad_59bit, 5U, ZTE_NPU_EXT_POOL_START, 8U,
				       mgr->hook_ret_pc[hook_id], false,
				       mgr->stage_words) == 0)
		return -EFAULT;
	if (zv2_ext_validate_and_stage(nop5, 4U, ZTE_NPU_EXT_POOL_START, 8U,
				       mgr->hook_ret_pc[hook_id], false,
				       mgr->stage_words) == 0)
		return -EFAULT;
	if (zv2_ext_validate_and_stage(good_spa5, 5U, ZTE_NPU_EXT_POOL_START, 8U,
				       0U, true, mgr->stage_words) != 0)
		return -EFAULT;

	/* Live round-trip: register 5-NOP mini-hook -> verify -> unregister -> IDLE */
	ret = zv2_ext_register_locked(mgr, hook_id, "selftest_nop5", nop5, 5U,
				      &handle, &alloc_pc, &alloc_slots);
	if (ret)
		return ret;

	ret = zv2_ext_unregister_locked(mgr, handle);
	if (ret)
		return ret;

	req->hook_id = hook_id;
	req->handle = handle;
	req->slot_count = 5U;
	req->alloc_pc = alloc_pc;
	req->alloc_slots = alloc_slots;
	req->active_count = mgr->active_count;
	req->free_slots = (mgr->pool_total_blocks - mgr->pool_used_blocks) * 4U;
	return 0;
}

static int zv2_ext_hw_install_spa_prog_locked(struct zv2_ext_mgr *mgr,
					      struct zv2_ext_spa_prog *sp);
static int zv2_ext_spa_prog_unregister_locked(struct zv2_ext_mgr *mgr, u32 handle);

static void zv2_ext_reset_hw_state_locked(struct zv2_ext_mgr *mgr)
{
	unsigned int i;

	mgr->hooks_ready = false;
	mgr->pool_start_pc = ZTE_NPU_EXT_POOL_START;
	mgr->pool_end_pc = ZTE_NPU_EXT_POOL_END;
	mgr->pool_total_blocks = ZV2_EXT_MAX_BLOCKS;
	mgr->pool_used_blocks = 0U;
	mgr->active_count = 0U;
	mgr->spa_prog_active_count = 0U;
	bitmap_zero(mgr->block_bitmap, ZV2_EXT_MAX_BLOCKS);
	for (i = 0U; i < ZTE_NPU_HOOK_MAX; ++i) {
		mgr->hook_pc[i] = 0U;
		mgr->hook_ret_pc[i] = 0U;
		INIT_LIST_HEAD(&mgr->chains[i]);
	}
	for (i = 0U; i < ZV2_EXT_MAX_MODULES; ++i) {
		mgr->mods[i].hw_attached = false;
		INIT_LIST_HEAD(&mgr->mods[i].link);
	}
	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i)
		mgr->spa_progs[i].hw_attached = false;
	if (mgr->vpriv)
		zv2_wifi_set_132_rx_pass2_active(mgr->vpriv, false);
}

int zv2_ext_hooks_init(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_ext_mgr *mgr;

	if (!vpriv)
		return -EINVAL;

	mgr = kzalloc(sizeof(*mgr), GFP_KERNEL);
	if (!mgr)
		return -ENOMEM;

	mutex_lock(&g_zv2_ext_lock);
	mgr->vpriv = vpriv;
	zv2_ext_reset_hw_state_locked(mgr);
	g_zv2_ext_mgr = mgr;
	mutex_unlock(&g_zv2_ext_lock);

	(void)zv2_ext_hooks_sync_manifest(vpriv);
	return 0;
}

void zv2_ext_hooks_exit(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_ext_mgr *mgr;
	unsigned int i;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr || (vpriv && mgr->vpriv != vpriv)) {
		mutex_unlock(&g_zv2_ext_lock);
		return;
	}

	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i) {
		if (!mgr->spa_progs[i].active)
			continue;
		if (mgr->hooks_ready && mgr->spa_progs[i].hw_attached &&
		    mgr->vpriv && mgr->vpriv->base.pps_base) {
			(void)zv2_ext_spa_prog_unregister_locked(
				mgr, mgr->spa_progs[i].handle);
		} else {
			kfree(mgr->spa_progs[i].saved_words);
			memset(&mgr->spa_progs[i], 0, sizeof(mgr->spa_progs[i]));
		}
	}
	for (i = 0U; i < ZV2_EXT_MAX_MODULES; ++i) {
		if (!mgr->mods[i].active)
			continue;
		if (mgr->hooks_ready && mgr->mods[i].hw_attached &&
		    mgr->vpriv && mgr->vpriv->base.pps_base) {
			if (zv2_ext_unregister_locked(mgr, mgr->mods[i].handle) != 0) {
				list_del_init(&mgr->mods[i].link);
				kfree(mgr->mods[i].saved_words);
				mgr->mods[i].saved_words = NULL;
				mgr->mods[i].hw_attached = false;
				mgr->mods[i].active = false;
			}
		} else {
			kfree(mgr->mods[i].saved_words);
			mgr->mods[i].saved_words = NULL;
			mgr->mods[i].hw_attached = false;
			mgr->mods[i].active = false;
		}
	}

	g_zv2_ext_mgr = NULL;
	mutex_unlock(&g_zv2_ext_lock);
	kfree(mgr);
}

int zv2_ext_hooks_sync_manifest(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_ext_mgr *mgr;
	const struct nnp_v2_ext_hooks_info *eh;
	u16 start_pc, end_pc;
	u32 min_h, prev_h = 0U;
	unsigned int i, replayed_mods = 0U, replayed_spa = 0U;

	if (!vpriv)
		return -EINVAL;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr || mgr->vpriv != vpriv) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}

	zv2_ext_reset_hw_state_locked(mgr);

	/*
	 * Keep active consumers (e.g., `zte-nnp-wed` `woe132_tx_meta` & `woe132_rx_ingress`)
	 * retained in memory while probe firmware or non-ext_hooks firmware is active, so
	 * switching back to any production `ext_hooks`-capable profile re-attaches cleanly.
	 */
	if (!vpriv->v2_drv || !vpriv->v2_drv->fw_loaded ||
	    vpriv->v2_drv->is_probe_mode ||
	    !vpriv->v2_drv->manifest.ext_hooks.present) {
		mutex_unlock(&g_zv2_ext_lock);
		return 0;
	}

	eh = &vpriv->v2_drv->manifest.ext_hooks;
	start_pc = max_t(u16, eh->ext_pool_start_pc, ZTE_NPU_EXT_POOL_START);
	end_pc = min_t(u16, eh->ext_pool_end_pc, ZTE_NPU_EXT_POOL_END);
	if ((start_pc & 3U) != 0U || (end_pc & 3U) != 0U || start_pc >= end_pc) {
		mutex_unlock(&g_zv2_ext_lock);
		return -EINVAL;
	}

	for (i = 0U; i < ZTE_NPU_HOOK_MAX; ++i) {
		mgr->hook_pc[i] = eh->hook_pc[i];
		mgr->hook_ret_pc[i] = eh->hook_ret_pc[i];
	}
	mgr->pool_start_pc = start_pc;
	mgr->pool_end_pc = end_pc;
	mgr->pool_total_blocks = (end_pc - start_pc) / 4U;
	mgr->hooks_ready = true;

	/* Replay retained hook modules in original registration order (ascending handle) */
	for (;;) {
		struct zv2_ext_mod *best = NULL;

		min_h = U32_MAX;
		for (i = 0U; i < ZV2_EXT_MAX_MODULES; ++i) {
			struct zv2_ext_mod *m = &mgr->mods[i];

			if (m->active && !m->hw_attached && m->saved_words &&
			    m->handle > prev_h && m->handle <= min_h) {
				min_h = m->handle;
				best = m;
			}
		}
		if (!best)
			break;
		prev_h = best->handle;
		if (zv2_ext_hw_install_mod_locked(mgr, best) == 0)
			replayed_mods++;
		else
			dev_warn(vpriv->base.dev,
				 "ext-hook: replay failed for mod handle=%u (%s)\n",
				 best->handle, best->name);
	}

	/* Replay retained SPA ingress programs (e.g., `woe132_rx_ingress`) */
	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i) {
		struct zv2_ext_spa_prog *sp = &mgr->spa_progs[i];

		if (!sp->active || sp->hw_attached || !sp->saved_words)
			continue;
		if (zv2_ext_hw_install_spa_prog_locked(mgr, sp) == 0)
			replayed_spa++;
		else
			dev_warn(vpriv->base.dev,
				 "ext-hook: replay failed for spa_prog handle=%u (%s)\n",
				 sp->handle, sp->name);
	}

	if (replayed_mods || replayed_spa)
		dev_info(vpriv->base.dev,
			 "ext-hook: auto-replayed %u hook mod(s) + %u spa_prog(s) onto new firmware\n",
			 replayed_mods, replayed_spa);

	mutex_unlock(&g_zv2_ext_lock);
	return 0;
}

int zv2_ext_hooks_ioctl(struct znpb_v2_kmod_priv *vpriv,
			struct zte_npu_v2_ext_hook_req *req)
{
	struct zv2_ext_mgr *mgr;
	int ret = 0;

	if (!vpriv || !req)
		return -EINVAL;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr || mgr->vpriv != vpriv) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}

	req->version = ZTE_NPU_V2_UAPI_VERSION;

	switch (req->op) {
	case ZTE_NPU_V2_EXT_HOOK_OP_REGISTER: {
		u32 handle = 0U;
		u16 alloc_pc = 0U, alloc_slots = 0U;

		req->name[ZTE_NPU_V2_EXT_HOOK_NAME_LEN - 1U] = '\0';
		ret = zv2_ext_register_locked(mgr, req->hook_id, req->name,
					      req->words, req->slot_count,
					      &handle, &alloc_pc, &alloc_slots);
		if (!ret) {
			req->handle = handle;
			req->alloc_pc = alloc_pc;
			req->alloc_slots = alloc_slots;
		}
		req->active_count = mgr->active_count;
		req->free_slots = (mgr->pool_total_blocks -
				   mgr->pool_used_blocks) * 4U;
		break;
	}
	case ZTE_NPU_V2_EXT_HOOK_OP_UNREGISTER:
		ret = zv2_ext_unregister_locked(mgr, req->handle);
		req->active_count = mgr->active_count;
		req->free_slots = (mgr->pool_total_blocks -
				   mgr->pool_used_blocks) * 4U;
		break;
	case ZTE_NPU_V2_EXT_HOOK_OP_STATUS: {
		struct zv2_ext_mod *mod = zv2_ext_find_mod_locked(mgr, req->handle);

		if (req->handle && !mod) {
			ret = -ENOENT;
			break;
		}
		if (mod) {
			req->hook_id = mod->hook_id;
			req->slot_count = mod->slot_count;
			req->alloc_pc = mod->alloc_pc;
			req->alloc_slots = mod->alloc_slots;
			strscpy(req->name, mod->name, sizeof(req->name));
		} else {
			req->alloc_pc = mgr->pool_start_pc;
			req->alloc_slots = mgr->pool_total_blocks * 4U;
		}
		req->active_count = mgr->active_count;
		req->free_slots = (mgr->pool_total_blocks -
				   mgr->pool_used_blocks) * 4U;
		break;
	}
	case ZTE_NPU_V2_EXT_HOOK_OP_SELFTEST:
		ret = zv2_ext_run_selftest_locked(mgr, req);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	mutex_unlock(&g_zv2_ext_lock);
	return ret;
}

void zv2_ext_hooks_get_summary(struct znpb_v2_kmod_priv *vpriv,
			       u16 hook_pc[3], u16 hook_ret_pc[3],
			       u16 *pool_start, u16 *pool_end,
			       u16 *free_slots)
{
	struct zv2_ext_mgr *mgr;
	unsigned int i;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr || (vpriv && mgr->vpriv != vpriv)) {
		for (i = 0U; i < ZTE_NPU_HOOK_MAX; ++i) {
			if (hook_pc)
				hook_pc[i] = 0U;
			if (hook_ret_pc)
				hook_ret_pc[i] = 0U;
		}
		if (pool_start)
			*pool_start = ZTE_NPU_EXT_POOL_START;
		if (pool_end)
			*pool_end = ZTE_NPU_EXT_POOL_END;
		if (free_slots)
			*free_slots = 0U;
		mutex_unlock(&g_zv2_ext_lock);
		return;
	}

	for (i = 0U; i < ZTE_NPU_HOOK_MAX; ++i) {
		if (hook_pc)
			hook_pc[i] = mgr->hook_pc[i];
		if (hook_ret_pc)
			hook_ret_pc[i] = mgr->hook_ret_pc[i];
	}
	if (pool_start)
		*pool_start = mgr->pool_start_pc;
	if (pool_end)
		*pool_end = mgr->pool_end_pc;
	if (free_slots)
		*free_slots = (mgr->pool_total_blocks -
			       mgr->pool_used_blocks) * 4U;
	mutex_unlock(&g_zv2_ext_lock);
}

int zv2_ext_hooks_debugfs_show(struct seq_file *m, void *v)
{
	struct zv2_ext_mgr *mgr;
	unsigned int h;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr) {
		seq_puts(m, "ext_hooks: uninitialized\n");
		mutex_unlock(&g_zv2_ext_lock);
		return 0;
	}

	seq_printf(m, "ready=%u pool=[%u..%u) total_slots=%u free_slots=%u active=%u/%u\n",
		   mgr->hooks_ready ? 1U : 0U,
		   mgr->pool_start_pc, mgr->pool_end_pc,
		   mgr->pool_total_blocks * 4U,
		   (mgr->pool_total_blocks - mgr->pool_used_blocks) * 4U,
		   mgr->active_count, ZV2_EXT_MAX_MODULES);

	for (h = 0U; h < ZTE_NPU_HOOK_MAX; ++h) {
		struct zv2_ext_mod *mod;

		seq_printf(m, "hook[%u] (%s): anchor_pc=%u ret_pc=%u\n",
			   h, zv2_ext_hook_name(h),
			   mgr->hook_pc[h], mgr->hook_ret_pc[h]);
		list_for_each_entry(mod, &mgr->chains[h], link) {
			seq_printf(m, "  handle=%u name=%s pc=[%u..%u) payload=%u tail_pc=%u -> next_pc=%u\n",
				   mod->handle, mod->name,
				   mod->alloc_pc, mod->alloc_pc + mod->alloc_slots,
				   mod->slot_count, mod->tail_pc, mod->next_pc);
		}
	}
	for (h = 0U; h < ZV2_EXT_MAX_SPA_PROGS; ++h) {
		const struct zv2_ext_spa_prog *sp = &mgr->spa_progs[h];

		if (!sp->active)
			continue;
		seq_printf(m, "spa_prog[%u]: handle=%u name=%s attached=%u pc=[%u..%u) payload=%u p1_mask=0x%llx p2_mask=0x%llx p2_pc=%u\n",
			   h, sp->handle, sp->name, sp->hw_attached ? 1U : 0U,
			   sp->alloc_pc, sp->alloc_pc + sp->alloc_slots,
			   sp->slot_count,
			   (unsigned long long)sp->pass1_ports_mask,
			   (unsigned long long)sp->pass2_ports_mask,
			   sp->pass2_entry_pc);
	}

	mutex_unlock(&g_zv2_ext_lock);
	return 0;
}

static int zv2_ext_hw_install_spa_prog_locked(struct zv2_ext_mgr *mgr,
					      struct zv2_ext_spa_prog *sp)
{
	struct znpb_priv *priv = &mgr->vpriv->base;
	unsigned long start_blk;
	u64 all_ports = sp->pass1_ports_mask | sp->pass2_ports_mask;
	u32 attr22, spa49_val = 0U;
	u16 alloc_slots, num_blks, alloc_pc, pass2_pc, off;
	unsigned int p;
	int ret;

	if (!mgr->hooks_ready || !priv->pps_base || !mgr->vpriv->v2_drv ||
	    !mgr->vpriv->v2_drv->fw_loaded || !sp->saved_words)
		return -ENODEV;

	alloc_slots = ALIGN(sp->slot_count, 4U);
	num_blks = alloc_slots / 4U;
	start_blk = bitmap_find_next_zero_area(mgr->block_bitmap,
					       mgr->pool_total_blocks,
					       0U, num_blks, 0U);
	if (start_blk >= mgr->pool_total_blocks)
		return -ENOSPC;

	alloc_pc = mgr->pool_start_pc + (u16)(start_blk * 4U);
	if ((alloc_pc & 3U) != 0U || alloc_pc < ZTE_NPU_EXT_POOL_START ||
	    (u32)alloc_pc + (u32)alloc_slots > mgr->pool_end_pc ||
	    (u32)alloc_pc + (u32)alloc_slots > ZTE_NPU_EXT_POOL_END)
		return -ERANGE;

	ret = zv2_ext_validate_and_stage(sp->saved_words, sp->slot_count,
					 alloc_pc, alloc_slots, 0U, true,
					 mgr->stage_words);
	if (ret)
		return ret;

	/* Step 1: Write & readback-verify high-address IRAM BEFORE touching SPA */
	for (off = 0U; off < alloc_slots; off += 4U) {
		ret = zv2_ext_write_block4_locked(priv, alloc_pc + off,
						  &mgr->stage_words[off]);
		if (ret) {
			(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc,
							    alloc_slots);
			return ret;
		}
	}

	memset(sp->orig_spa, 0, sizeof(sp->orig_spa));
	attr22 = priv->is_zx279132 ? 0U : 0x00c00000U;

	/* Step 2: Save original SPA entries & self-discover Pass 2 entry PC from SPA[49] */
	mutex_lock(&priv->np_ind_lock);
	ret = znpb_spa_indirect_read(priv, 49U, 0U, &spa49_val);
	if (ret) {
		mutex_unlock(&priv->np_ind_lock);
		(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc, alloc_slots);
		return ret;
	}
	if (spa49_val & BIT(0))
		pass2_pc = (u16)((spa49_val >> 1) & 0x3fffU);
	else
		pass2_pc = (u16)(mgr->vpriv->v2_drv->manifest.hdr.adapter_start_pc + 68U);
	if (!pass2_pc || pass2_pc >= 16384U) {
		mutex_unlock(&priv->np_ind_lock);
		(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc, alloc_slots);
		return -EINVAL;
	}

	for (p = 0U; p < 64U; ++p) {
		if (!(all_ports & BIT_ULL(p)))
			continue;
		ret = znpb_spa_indirect_read(priv, p, 0U, &sp->orig_spa[p]);
		if (ret) {
			mutex_unlock(&priv->np_ind_lock);
			(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc,
							    alloc_slots);
			return ret;
		}
	}

	/* Step 3: Bind Pass 2 SPA[16..47] FIRST so NPPT Reorder outputs never drop */
	for (p = 16U; p <= 47U; ++p) {
		u32 cur;

		if (!(sp->pass2_ports_mask & BIT_ULL(p)))
			continue;
		cur = (sp->orig_spa[p] & ~0x00ffffffU) | attr22 |
		      (((u32)pass2_pc & 0x3fffU) << 1) | BIT(0);
		ret = znpb_spa_indirect_write(priv, p, 0U, cur);
		if (ret)
			goto err_restore_spa;
	}

	/* Step 4: Atomically bind Pass 1 SPA[49..54] to alloc_pc */
	for (p = 49U; p <= 54U; ++p) {
		u32 cur;

		if (!(sp->pass1_ports_mask & BIT_ULL(p)))
			continue;
		cur = (sp->orig_spa[p] & ~0x00ffffffU) | attr22 |
		      (((u32)alloc_pc & 0x3fffU) << 1) | BIT(0);
		ret = znpb_spa_indirect_write(priv, p, 0U, cur);
		if (ret)
			goto err_restore_spa;
	}
	mutex_unlock(&priv->np_ind_lock);

	bitmap_set(mgr->block_bitmap, start_blk, num_blks);
	mgr->pool_used_blocks += num_blks;

	sp->alloc_pc = alloc_pc;
	sp->alloc_slots = alloc_slots;
	sp->pass2_entry_pc = pass2_pc;
	sp->hw_attached = true;
	mgr->spa_prog_active_count++;
	if (sp->pass2_ports_mask != 0ULL)
		zv2_wifi_set_132_rx_pass2_active(mgr->vpriv, true);
	return 0;

err_restore_spa:
	for (p = 0U; p < 64U; ++p) {
		if (all_ports & BIT_ULL(p))
			(void)znpb_spa_indirect_write(priv, p, 0U, sp->orig_spa[p]);
	}
	mutex_unlock(&priv->np_ind_lock);
	zv2_ext_drain_mes(priv);
	(void)zv2_ext_scrub_and_verify_idle(priv, alloc_pc, alloc_slots);
	return ret;
}

static int zv2_ext_spa_prog_register_locked(
	struct zv2_ext_mgr *mgr, const struct zte_npu_ext_spa_prog_desc *desc,
	u32 *out_handle)
{
	const u64 p1_allowed = GENMASK_ULL(54, 49);
	const u64 p2_allowed = GENMASK_ULL(47, 16);
	struct znpb_priv *priv = &mgr->vpriv->base;
	struct zv2_ext_spa_prog *sp = NULL;
	u64 all_ports;
	u64 *copy;
	u32 handle;
	unsigned int i;
	int ret;

	if (!desc || !desc->words || !out_handle)
		return -EINVAL;
	if (!mgr->hooks_ready || !priv->pps_base || !mgr->vpriv->v2_drv ||
	    !mgr->vpriv->v2_drv->fw_loaded)
		return -ENODEV;
	if (desc->slot_count < ZTE_NPU_EXT_MIN_SLOTS ||
	    desc->slot_count > ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS)
		return -EINVAL;
	if (desc->pass1_ports_mask == 0ULL ||
	    (desc->pass1_ports_mask & ~p1_allowed) != 0ULL ||
	    (desc->pass2_ports_mask & ~p2_allowed) != 0ULL)
		return -EINVAL;

	all_ports = desc->pass1_ports_mask | desc->pass2_ports_mask;
	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i) {
		if (mgr->spa_progs[i].active) {
			if ((mgr->spa_progs[i].pass1_ports_mask |
			     mgr->spa_progs[i].pass2_ports_mask) & all_ports)
				return -EBUSY;
		} else if (!sp) {
			sp = &mgr->spa_progs[i];
		}
	}
	if (!sp)
		return -ENOSPC;

	copy = kmemdup(desc->words, (size_t)desc->slot_count * sizeof(u64),
		       GFP_KERNEL);
	if (!copy)
		return -ENOMEM;

	handle = ++mgr->next_handle;
	if (!handle)
		handle = ++mgr->next_handle;

	memset(sp, 0, sizeof(*sp));
	sp->active = true;
	sp->slot_count = desc->slot_count;
	sp->handle = handle;
	sp->pass1_ports_mask = desc->pass1_ports_mask;
	sp->pass2_ports_mask = desc->pass2_ports_mask;
	sp->saved_words = copy;
	strscpy(sp->name, (desc->name && desc->name[0]) ? desc->name : "spa_prog",
		sizeof(sp->name));

	ret = zv2_ext_hw_install_spa_prog_locked(mgr, sp);
	if (ret) {
		kfree(sp->saved_words);
		memset(sp, 0, sizeof(*sp));
		return ret;
	}

	*out_handle = handle;
	if (desc->out_alloc_pc)
		*desc->out_alloc_pc = sp->alloc_pc;
	if (desc->out_pass2_entry_pc)
		*desc->out_pass2_entry_pc = sp->pass2_entry_pc;
	return 0;
}

static int zv2_ext_spa_prog_unregister_locked(struct zv2_ext_mgr *mgr,
					      u32 handle)
{
	struct znpb_priv *priv = &mgr->vpriv->base;
	struct zv2_ext_spa_prog *sp = NULL;
	u16 start_blk, num_blks;
	bool any_p2 = false;
	unsigned int i, p;
	int ret = 0;

	if (!handle)
		return -EINVAL;
	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i) {
		if (mgr->spa_progs[i].active &&
		    mgr->spa_progs[i].handle == handle) {
			sp = &mgr->spa_progs[i];
			break;
		}
	}
	if (!sp)
		return -ENOENT;

	if (sp->hw_attached) {
		/* Step 1: Restore Pass 1 SPA FIRST to stop new entries into alloc_pc */
		mutex_lock(&priv->np_ind_lock);
		for (p = 49U; p <= 54U; ++p) {
			if (sp->pass1_ports_mask & BIT_ULL(p))
				(void)znpb_spa_indirect_write(priv, p, 0U, sp->orig_spa[p]);
		}
		mutex_unlock(&priv->np_ind_lock);

		/* Step 2: Drain all micro-engines before restoring Pass 2 SPA */
		zv2_ext_drain_mes(priv);

		mutex_lock(&priv->np_ind_lock);
		for (p = 16U; p <= 47U; ++p) {
			if (sp->pass2_ports_mask & BIT_ULL(p))
				(void)znpb_spa_indirect_write(priv, p, 0U, sp->orig_spa[p]);
		}
		mutex_unlock(&priv->np_ind_lock);

		zv2_ext_drain_mes(priv);

		/* Step 3: 100% IDLE scrub + readback verify freed IRAM */
		ret = zv2_ext_scrub_and_verify_idle(priv, sp->alloc_pc, sp->alloc_slots);

		start_blk = (sp->alloc_pc - mgr->pool_start_pc) / 4U;
		num_blks = sp->alloc_slots / 4U;
		bitmap_clear(mgr->block_bitmap, start_blk, num_blks);
		if (mgr->pool_used_blocks >= num_blks)
			mgr->pool_used_blocks -= num_blks;
		if (mgr->spa_prog_active_count > 0U)
			mgr->spa_prog_active_count--;
	}

	kfree(sp->saved_words);
	memset(sp, 0, sizeof(*sp));

	for (i = 0U; i < ZV2_EXT_MAX_SPA_PROGS; ++i) {
		if (mgr->spa_progs[i].active && mgr->spa_progs[i].hw_attached &&
		    mgr->spa_progs[i].pass2_ports_mask != 0ULL) {
			any_p2 = true;
			break;
		}
	}
	zv2_wifi_set_132_rx_pass2_active(mgr->vpriv, any_p2);
	return ret;
}

int zte_npu_ext_spa_prog_register(const struct zte_npu_ext_spa_prog_desc *desc,
				  u32 *out_handle)
{
	struct zv2_ext_mgr *mgr;
	int ret;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}
	ret = zv2_ext_spa_prog_register_locked(mgr, desc, out_handle);
	mutex_unlock(&g_zv2_ext_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_ext_spa_prog_register);

int zte_npu_ext_spa_prog_unregister(u32 handle)
{
	struct zv2_ext_mgr *mgr;
	int ret;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}
	ret = zv2_ext_spa_prog_unregister_locked(mgr, handle);
	mutex_unlock(&g_zv2_ext_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_ext_spa_prog_unregister);

int zte_npu_ext_hook_register(enum zte_npu_ext_hook_id hook_id,
			      const char *name, const u64 *words,
			      u16 slot_count, u32 *out_handle)
{
	struct zv2_ext_mgr *mgr;
	int ret;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}
	ret = zv2_ext_register_locked(mgr, hook_id, name, words, slot_count,
				      out_handle, NULL, NULL);
	mutex_unlock(&g_zv2_ext_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_ext_hook_register);

int zte_npu_ext_hook_unregister(u32 handle)
{
	struct zv2_ext_mgr *mgr;
	int ret;

	mutex_lock(&g_zv2_ext_lock);
	mgr = g_zv2_ext_mgr;
	if (!mgr) {
		mutex_unlock(&g_zv2_ext_lock);
		return -ENODEV;
	}
	ret = zv2_ext_unregister_locked(mgr, handle);
	mutex_unlock(&g_zv2_ext_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_ext_hook_unregister);
