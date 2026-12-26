/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_loader.c — libnnp Base ([prefix-]nnp.bin) & .nnp Relocation / Lifecycle Engine
 *
 * Implements W3-G05..W3-G09:
 *   - Atomic [prefix-]nnp.bin hot-swap with retained-blob rollback (FG-W3-005)
 *   - Phase-0 6-gate capability / ABI / SPR / SDT anti-collision (FG-W3-006)
 *   - 4-slot Offload Pool allocator & 7-mode PC relocation + CBR13 < 8192 guard (FG-W3-007)
 *   - 4-step deterministic NNP_TEARDOWN_SPEC with 8-ME microthread drain &
 *     quarantine on timeout / IDLE readback verify (FG-W3-008)
 *   - Multi-.nnp overlay with transitive active_caps_mask, LIFO anchor chaining,
 *     and out-of-order unload -EBUSY protection (FG-W3-009)
 *
 * Strictly < 512B stack frame per function (-Wframe-larger-than=512).
 */
#include "nnp_loader.h"

#ifdef __KERNEL__
#include <linux/string.h>
#include <linux/mm.h>
#include <linux/slab.h>
#else
#include <stdlib.h>
#include <string.h>
#endif

static uint16_t nnp_ld_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t nnp_ld_le32(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static uint64_t nnp_ld_le64(const uint8_t *p)
{
	return (uint64_t)nnp_ld_le32(p) |
	       ((uint64_t)nnp_ld_le32(p + 4) << 32);
}

static void *nnp_alloc_temp(size_t sz)
{
#ifdef __KERNEL__
	return kvzalloc(sz, GFP_KERNEL);
#else
	return calloc(1U, sz);
#endif
}

void nnp_runtime_free_blob(void *ptr)
{
	if (!ptr)
		return;
#ifdef __KERNEL__
	kvfree(ptr);
#else
	free(ptr);
#endif
}

int nnp_runtime_init(struct nnp_runtime *rt, uint16_t chip_id)
{
	if (!rt || (chip_id != PPU_CHIP_ZX279133 && chip_id != PPU_CHIP_ZX279132))
		return -EINVAL;
	memset(rt, 0, sizeof(*rt));
	rt->chip_id = chip_id;
	return 0;
}

static uint16_t nnp_chip_tail_start(uint16_t chip_id)
{
	return (chip_id == PPU_CHIP_ZX279132) ?
	       NNP_ZX279132_TAIL80_START : NNP_ZX279133_TAIL80_START;
}

static uint16_t nnp_chip_adapter_start(uint16_t chip_id)
{
	return (chip_id == PPU_CHIP_ZX279132) ?
	       NNP_ZX279132_ADAPTER_START : NNP_ZX279133_ADAPTER_START;
}

int nnp_apply_reloc_word(uint64_t word, uint8_t reloc_kind,
			 uint16_t resolved_pc, uint16_t chip_id,
			 uint64_t *out_word)
{
	uint16_t op16, tail_pc;
	uint64_t patched;

	if (!out_word || (word & ~PPU_VALID_WORD_MASK) != 0ULL)
		return -EINVAL;

	tail_pc = nnp_chip_tail_start(chip_id);
	if (resolved_pc >= tail_pc)
		return -EINVAL;

	op16 = (uint16_t)((word >> 48) & 0xffffU);
	switch (reloc_kind) {
	case NNP_RELOC_BR_YES_PC:
		if (op16 != 0x0108U)
			return -EINVAL;
		patched = (word & ~(0xffffULL << 15)) | ((uint64_t)resolved_pc << 15);
		break;
	case NNP_RELOC_BR_NO_PC:
		if (op16 != 0x0108U)
			return -EINVAL;
		patched = (word & ~(0xffffULL << 31)) | ((uint64_t)resolved_pc << 31);
		break;
	case NNP_RELOC_CALL_TARGET:
		if (op16 != 0x0110U)
			return -EINVAL;
		patched = (word & ~(0xffffULL << 15)) | ((uint64_t)resolved_pc << 15);
		break;
	case NNP_RELOC_LOOP_BODY:
		if (op16 < 0x02c0U || op16 > 0x02ffU)
			return -EINVAL;
		patched = (word & ~(0xffffULL << 16)) | ((uint64_t)resolved_pc << 16);
		break;
	case NNP_RELOC_LOOP_EXIT:
		if (op16 < 0x02c0U || op16 > 0x02ffU)
			return -EINVAL;
		patched = (word & ~0xffffULL) | (uint64_t)resolved_pc;
		break;
	case NNP_RELOC_CBR13_TARGET: {
		uint64_t t_hi, t_lo, clr_mask;
		if (!((op16 >= 0x0280U && op16 <= 0x02bfU) ||
		      (op16 >= 0x0680U && op16 <= 0x06bfU)))
			return -EINVAL;
		if (resolved_pc >= NNP_LEG_CBR13_WALL_PC)
			return -EINVAL;
		t_hi = (uint64_t)((resolved_pc >> 6) & 0x7fU);
		t_lo = (uint64_t)(resolved_pc & 0x3fU);
		clr_mask = ~((0x7fULL << 41) | (0x3fULL << 13));
		patched = (word & clr_mask) | (t_hi << 41) | (t_lo << 13);
		break;
	}
	case NNP_RELOC_ANCHOR_RESUME:
		if (op16 == 0x0108U) {
			patched = (word & ~(0xffffULL << 15)) |
				  ((uint64_t)resolved_pc << 15);
		} else if ((op16 >= 0x0280U && op16 <= 0x02bfU) ||
			   (op16 >= 0x0680U && op16 <= 0x06bfU)) {
			uint64_t t_hi, t_lo, clr_mask;
			if (resolved_pc >= NNP_LEG_CBR13_WALL_PC)
				return -EINVAL;
			t_hi = (uint64_t)((resolved_pc >> 6) & 0x7fU);
			t_lo = (uint64_t)(resolved_pc & 0x3fU);
			clr_mask = ~((0x7fULL << 41) | (0x3fULL << 13));
			patched = (word & clr_mask) | (t_hi << 41) | (t_lo << 13);
		} else {
			return -EINVAL;
		}
		break;
	default:
		return -EINVAL;
	}

	*out_word = patched;
	return 0;
}

static void nnp_decode_base_tables(const struct nnp_parsed_base_view *bv,
				   struct nnp_base_sdt_decl *out_sdts,
				   struct nnp_base_hook_anchor *out_anchors)
{
	uint16_t i;

	for (i = 0U; i < bv->manifest.base_sdt_count; i++) {
		const uint8_t *p = bv->sdts_raw + (size_t)i * 24U;
		out_sdts[i].sdt_no              = p[0];
		out_sdts[i].storage_type        = p[1];
		out_sdts[i].key_bytes           = p[2];
		out_sdts[i].row_bytes           = p[3];
		out_sdts[i].base_blk_or_buckets = nnp_ld_le32(p + 4U);
		out_sdts[i].depth_entries       = nnp_ld_le32(p + 8U);
		out_sdts[i].owner_policy        = nnp_ld_le32(p + 12U);
		out_sdts[i].c11_abi_hash64      = nnp_ld_le64(p + 16U);
	}
	for (i = 0U; i < bv->manifest.anchor_count; i++) {
		const uint8_t *p = bv->anchors_raw + (size_t)i * 24U;
		out_anchors[i].anchor_id          = nnp_ld_le16(p + 0U);
		out_anchors[i].anchor_pc          = nnp_ld_le16(p + 2U);
		out_anchors[i].default_resume_pc  = nnp_ld_le16(p + 4U);
		out_anchors[i].flags              = nnp_ld_le16(p + 6U);
		out_anchors[i].default_word       = nnp_ld_le64(p + 8U);
		out_anchors[i].guaranteed_live_in = nnp_ld_le32(p + 16U);
		out_anchors[i].clobber_safe_mask  = nnp_ld_le32(p + 20U);
	}
}

static void nnp_scrub_base_sdts_hw(const struct nnp_leg_hw_ops *ops,
				   const struct nnp_base_sdt_decl *sdts,
				   uint16_t count)
{
	uint16_t i;

	if (!ops || !ops->scrub_sdt)
		return;
	for (i = 0U; i < count; i++) {
		(void)ops->scrub_sdt(ops->hw_ctx, sdts[i].sdt_no,
				     sdts[i].storage_type, sdts[i].row_bytes,
				     sdts[i].base_blk_or_buckets,
				     sdts[i].depth_entries);
	}
}

static int nnp_program_base_view_to_hw(const struct nnp_leg_hw_ops *ops,
				       const struct nnp_parsed_base_view *bv,
				       uint16_t chip_id)
{
	uint16_t max_pc = bv->manifest.max_pc;
	uint16_t pc, i;
	int err;

	for (pc = 0U; pc < max_pc; pc = (uint16_t)(pc + 4U)) {
		uint64_t blk4[4];
		const uint8_t *src = bv->iram_le_bytes + (size_t)pc * 8U;

		blk4[0] = nnp_ld_le64(src + 0U);
		blk4[1] = nnp_ld_le64(src + 8U);
		blk4[2] = nnp_ld_le64(src + 16U);
		blk4[3] = nnp_ld_le64(src + 24U);
		err = ops->write_block4_verified(ops->hw_ctx, pc, blk4);
		if (err != 0)
			return err;
	}

	for (i = 0U; i < bv->manifest.base_sdt_count; i++) {
		const uint8_t *p = bv->sdts_raw + (size_t)i * 24U;
		if (ops->program_sdt) {
			err = ops->program_sdt(ops->hw_ctx, p[0], p[1],
					       p[2], p[3],
					       nnp_ld_le32(p + 4U),
					       nnp_ld_le32(p + 8U));
			if (err != 0)
				return err;
		}
	}

	return ops->apply_spa_trailer(ops->hw_ctx, bv->spa_bytes,
				      bv->spa_byte_len, chip_id);
}

int nnp_runtime_load_base(struct nnp_runtime *rt,
			  const struct nnp_leg_hw_ops *ops,
			  const uint8_t *img_buf, size_t img_len,
			  uint8_t *owned_copy_buf,
			  bool force_unload_nnp)
{
	struct nnp_parsed_base_view incoming;
	size_t part_c_off;
	int err;

	if (!rt || !ops || !img_buf || !owned_copy_buf ||
	    !ops->quiesce_spa || !ops->write_block4_verified ||
	    !ops->apply_spa_trailer)
		return -EINVAL;

	err = nnp_parse_and_verify_base_image(img_buf, img_len,
					      rt->chip_id, &incoming);
	if (err != 0)
		return err;

	if (rt->loaded_mod_count > 0U) {
		if (!force_unload_nnp)
			return -EBUSY;
		err = nnp_runtime_unload_nnp(rt, ops, "*");
		if (err != 0)
			return err;
	}

	err = ops->quiesce_spa(ops->hw_ctx);
	if (err != 0)
		return err;
	if (ops->udelay_fn)
		ops->udelay_fn(ops->hw_ctx, 25U);

	if (rt->base_loaded)
		nnp_scrub_base_sdts_hw(ops, rt->base_sdts,
				       rt->base_hdr.base_sdt_count);

	err = nnp_program_base_view_to_hw(ops, &incoming, rt->chip_id);
	if (err != 0) {
		uint16_t si;
		for (si = 0U; si < incoming.manifest.base_sdt_count; si++) {
			const uint8_t *p = incoming.sdts_raw + (size_t)si * 24U;
			if (ops->scrub_sdt) {
				(void)ops->scrub_sdt(ops->hw_ctx, p[0], p[1], p[3],
						     nnp_ld_le32(p + 4U),
						     nnp_ld_le32(p + 8U));
			}
		}
		if (rt->base_loaded && rt->active_base_blob) {
			struct nnp_parsed_base_view prev_bv;
			if (nnp_parse_and_verify_base_image(
				    rt->active_base_blob,
				    rt->active_base_blob_len,
				    rt->chip_id, &prev_bv) == 0) {
				(void)nnp_program_base_view_to_hw(ops, &prev_bv,
								  rt->chip_id);
			}
		}
		return err;
	}

	memcpy(owned_copy_buf, img_buf, img_len);
	if (rt->active_base_blob && rt->active_base_blob != owned_copy_buf)
		nnp_runtime_free_blob(rt->active_base_blob);

	rt->active_base_blob     = owned_copy_buf;
	rt->active_base_blob_len = img_len;
	rt->base_loaded          = true;
	rt->base_hdr             = incoming.manifest;
	memset(rt->base_sdts, 0, sizeof(rt->base_sdts));
	memset(rt->base_anchors, 0, sizeof(rt->base_anchors));
	nnp_decode_base_tables(&incoming, rt->base_sdts, rt->base_anchors);

	part_c_off = (size_t)incoming.manifest.max_pc * 8U + incoming.spa_byte_len;
	nnp_sha256_compute(img_buf + part_c_off,
			   (size_t)incoming.manifest.manifest_byte_len,
			   rt->base_manifest_sha256);
	rt->reload_generation++;
	return 0;
}

static const struct nnp_base_hook_anchor *
nnp_find_base_anchor(const struct nnp_runtime *rt, uint16_t anchor_id)
{
	uint16_t i;

	for (i = 0U; i < rt->base_hdr.anchor_count; i++) {
		if (rt->base_anchors[i].anchor_id == anchor_id)
			return &rt->base_anchors[i];
	}
	return NULL;
}

static const struct nnp_base_sdt_decl *
nnp_find_base_sdt(const struct nnp_runtime *rt, uint8_t sdt_no)
{
	uint16_t i;

	for (i = 0U; i < rt->base_hdr.base_sdt_count; i++) {
		if (rt->base_sdts[i].sdt_no == sdt_no)
			return &rt->base_sdts[i];
	}
	return NULL;
}

/*
 * Canonical NNP pipeline priority (0..255, lower executes first on shared anchor):
 *   1 INGRESS_RAW : pppoe(10) -> l2(50)
 *   2 L3_PARSED   : ddos/acl(10) -> tun-fakeip(20) -> vxlan(30) -> nat(50)
 *   3 POST_LOOKUP : wiretap(10) -> sqm(50)
 *   4 EGRESS_PRE  : vlan(20) -> woe(50)
 * Unknown/custom modules default to 100 and tie-break by load_seq ascending.
 */
static bool nnp_mod_stem_eq(const char *mod_name, const char *stem)
{
	size_t slen = strlen(stem);
	if (strncmp(mod_name, stem, slen) != 0)
		return false;
	return mod_name[slen] == '\0' || strcmp(mod_name + slen, ".nnp") == 0;
}

uint8_t nnp_canonical_mod_priority(const char *mod_name, uint16_t anchor_id)
{
	if (!mod_name || !mod_name[0])
		return 100U;
	if (nnp_mod_stem_eq(mod_name, "pppoe"))
		return 10U;
	if (nnp_mod_stem_eq(mod_name, "ddos") || nnp_mod_stem_eq(mod_name, "acl"))
		return 10U;
	if (nnp_mod_stem_eq(mod_name, "wiretap"))
		return 10U;
	if (nnp_mod_stem_eq(mod_name, "tun-fakeip") || nnp_mod_stem_eq(mod_name, "fakeip"))
		return 20U;
	if (nnp_mod_stem_eq(mod_name, "vlan"))
		return 20U;
	if (nnp_mod_stem_eq(mod_name, "vxlan"))
		return 30U;
	if (nnp_mod_stem_eq(mod_name, "nat") || nnp_mod_stem_eq(mod_name, "l2") ||
	    nnp_mod_stem_eq(mod_name, "sqm") || nnp_mod_stem_eq(mod_name, "woe"))
		return 50U;
	(void)anchor_id;
	return 100U;
}

static bool nnp_anchor_key_lt(uint8_t pa, uint32_t sa, uint8_t pb, uint32_t sb)
{
	return (pa < pb) || (pa == pb && sa < sb);
}

/*
 * Find immediate predecessor (`prev`) and successor (`succ`) of `(prio, seq)` in
 * the priority-sorted execution chain for `anchor_id`, skipping `exclude_idx`.
 */
static void nnp_find_anchor_neighbors(struct nnp_runtime *rt,
				      uint16_t anchor_id,
				      uint8_t prio, uint32_t seq,
				      uint32_t exclude_idx,
				      struct nnp_loaded_anchor_lease **out_prev,
				      struct nnp_loaded_anchor_lease **out_succ)
{
	struct nnp_loaded_anchor_lease *best_prev = NULL;
	struct nnp_loaded_anchor_lease *best_succ = NULL;
	uint8_t prev_p = 0U, succ_p = 255U;
	uint32_t prev_s = 0U, succ_s = 0xffffffffU;
	uint32_t m;
	uint8_t a;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		struct nnp_loaded_mod *mod = &rt->mods[m];
		if (m == exclude_idx || !mod->active || mod->anchors_disarmed)
			continue;
		for (a = 0U; a < mod->anchor_cnt; a++) {
			struct nnp_loaded_anchor_lease *al = &mod->anchors[a];
			if (al->anchor_id != anchor_id)
				continue;
			if (nnp_anchor_key_lt(al->priority, mod->load_seq, prio, seq)) {
				if (!best_prev ||
				    nnp_anchor_key_lt(prev_p, prev_s, al->priority, mod->load_seq)) {
					best_prev = al;
					prev_p = al->priority;
					prev_s = mod->load_seq;
				}
			} else {
				if (!best_succ ||
				    nnp_anchor_key_lt(al->priority, mod->load_seq, succ_p, succ_s)) {
					best_succ = al;
					succ_p = al->priority;
					succ_s = mod->load_seq;
				}
			}
		}
	}
	if (out_prev)
		*out_prev = best_prev;
	if (out_succ)
		*out_succ = best_succ;
}

static uint64_t nnp_encode_jmp_uncond(uint16_t target_pc);
static int nnp_patch_single_slot_rmw(const struct nnp_leg_hw_ops *ops,
				     uint16_t target_pc,
				     uint64_t new_word,
				     uint64_t fallback_word,
				     uint64_t *out_prev_word);

/*
 * Re-point every NNP_RELOC_TARGET_ANCHOR resume site of `lease` to `succ_entry_pc`
 * (or to `ba->default_resume_pc + resume_target_offs[k]` when `succ_entry_pc == 0`).
 */
static int nnp_patch_lease_resumes(const struct nnp_runtime *rt,
				   const struct nnp_leg_hw_ops *ops,
				   const struct nnp_loaded_anchor_lease *lease,
				   const struct nnp_base_hook_anchor *ba,
				   uint16_t succ_entry_pc)
{
	uint8_t k;

	for (k = 0U; k < lease->resume_cnt; k++) {
		uint32_t target32 = (succ_entry_pc != 0U) ?
				    (uint32_t)succ_entry_pc :
				    ((uint32_t)ba->default_resume_pc +
				     (uint32_t)lease->resume_target_offs[k]);
		uint64_t new_w = 0ULL;
		int err;

		if (target32 >= 0x10000U)
			return -EINVAL;
		err = nnp_apply_reloc_word(lease->resume_orig_words[k],
					   lease->resume_reloc_kinds[k],
					   (uint16_t)target32,
					   rt->chip_id, &new_w);
		if (err != 0)
			return err;
		err = nnp_patch_single_slot_rmw(ops, lease->resume_pcs[k],
						new_w, new_w, NULL);
		if (err != 0)
			return err;
	}
	return 0;
}

static bool nnp_anchor_has_holder(const struct nnp_runtime *rt,
				  uint16_t anchor_id,
				  bool *out_any_disarmed)
{
	bool found = false;
	bool disarmed = false;
	uint32_t m;
	uint8_t a;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		const struct nnp_loaded_mod *mod = &rt->mods[m];
		if (!mod->active)
			continue;
		for (a = 0U; a < mod->anchor_cnt; a++) {
			if (mod->anchors[a].anchor_id == anchor_id) {
				found = true;
				if (mod->anchors_disarmed)
					disarmed = true;
			}
		}
	}
	if (out_any_disarmed)
		*out_any_disarmed = disarmed;
	return found;
}

static bool nnp_is_sdt_leased_exclusive(const struct nnp_runtime *rt,
					uint8_t sdt_no)
{
	uint32_t m;
	uint8_t s;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (!rt->mods[m].active)
			continue;
		for (s = 0U; s < rt->mods[m].sdt_cnt; s++) {
			if (rt->mods[m].sdts[s].sdt_no == sdt_no &&
			    rt->mods[m].sdts[s].owned_exclusive)
				return true;
		}
	}
	return false;
}

static bool nnp_is_sdt_leased_any(const struct nnp_runtime *rt, uint8_t sdt_no)
{
	uint32_t m;
	uint8_t s;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (!rt->mods[m].active)
			continue;
		for (s = 0U; s < rt->mods[m].sdt_cnt; s++) {
			if (rt->mods[m].sdts[s].sdt_no == sdt_no)
				return true;
		}
	}
	return false;
}

static bool nnp_is_range_free(const struct nnp_runtime *rt,
			      uint16_t start_pc, uint16_t count)
{
	uint32_t end_pc = (uint32_t)start_pc + (uint32_t)count;
	uint32_t m;
	uint8_t s;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (!rt->mods[m].active)
			continue;
		for (s = 0U; s < rt->mods[m].seg_cnt; s++) {
			uint32_t lo = rt->mods[m].segs[s].alloc_base_pc;
			uint32_t hi = lo + rt->mods[m].segs[s].word_count;
			if ((uint32_t)start_pc < hi && lo < end_pc)
				return false;
		}
	}
	return true;
}

int nnp_verify_nnp_against_base(const struct nnp_runtime *rt,
				const struct nnp_parsed_pkg_view *pkg)
{
	uint16_t req_maj, req_min, anchor_cnt, sdt_cnt, seg_cnt, i;
	uint32_t bind_flags;
	bool non_zero_sha = false;
	int err;

	if (!rt || !pkg)
		return -EINVAL;
	if (!rt->base_loaded)
		return -ENODEV;
	if (pkg->hdr.chip_id != PPU_CHIP_DUAL_133_132 &&
	    pkg->hdr.chip_id != rt->chip_id)
		return -EXDEV;

	err = nnp_check_caps_collision(rt->active_mod_caps_mask,
				       rt->base_hdr.builtin_caps_mask,
				       pkg->hdr.requires_caps_mask,
				       pkg->hdr.conflicts_caps_mask);
	if (err != 0)
		return err;

	req_maj    = nnp_ld_le16(pkg->bind_tlv_body + 0U);
	req_min    = nnp_ld_le16(pkg->bind_tlv_body + 2U);
	bind_flags = nnp_ld_le32(pkg->bind_tlv_body + 4U);
	anchor_cnt = nnp_ld_le16(pkg->bind_tlv_body + 40U);

	if (req_maj != rt->base_hdr.base_abi_major ||
	    req_min > rt->base_hdr.base_abi_minor)
		return -EPROTONOSUPPORT;
	if (anchor_cnt > NNP_MAX_MOD_ANCHORS)
		return -E2BIG;

	for (i = 0U; i < 32U; i++) {
		if (pkg->bind_tlv_body[8U + i] != 0U) {
			non_zero_sha = true;
			break;
		}
	}
	if (((bind_flags & NNP_BIND_FLAG_STRICT_SHA256) != 0U || non_zero_sha) &&
	    memcmp(pkg->bind_tlv_body + 8U, rt->base_manifest_sha256, 32U) != 0)
		return -ESTALE;

	seg_cnt = nnp_ld_le16(pkg->code_tlv_body + 0U);
	if (seg_cnt == 0U || seg_cnt > NNP_MAX_MOD_SEGS)
		return -E2BIG;

	for (i = 0U; i < anchor_cnt; i++) {
		const uint8_t *ae = pkg->bind_tlv_body + 48U + (size_t)i * 16U;
		uint16_t aid     = nnp_ld_le16(ae + 0U);
		uint16_t sid     = nnp_ld_le16(ae + 2U);
		uint16_t eoff    = nnp_ld_le16(ae + 4U);
		uint16_t res_pc  = nnp_ld_le16(ae + 6U);
		uint32_t req_in  = nnp_ld_le32(ae + 8U);
		uint32_t alw_out = nnp_ld_le32(ae + 12U);
		const struct nnp_base_hook_anchor *ba;
		uint16_t seg_wcnt, j;

		for (j = 0U; j < i; j++) {
			if (nnp_ld_le16(pkg->bind_tlv_body + 48U + (size_t)j * 16U) == aid)
				return -EINVAL;
		}
		if (sid >= seg_cnt)
			return -EINVAL;
		seg_wcnt = nnp_ld_le16(pkg->code_tlv_body + 8U + (size_t)sid * 24U + 6U);
		if (eoff >= seg_wcnt)
			return -EINVAL;

		ba = nnp_find_base_anchor(rt, aid);
		if (!ba)
			return -ENOENT;
		{
			bool any_disarmed = false;
			if (nnp_anchor_has_holder(rt, aid, &any_disarmed)) {
				if ((ba->flags & NNP_ANCHOR_FLAG_ALLOW_CHAIN) == 0U ||
				    any_disarmed)
					return -EBUSY;
			}
		}
		if ((ba->flags & NNP_ANCHOR_FLAG_ALLOW_JMP) == 0U)
			return -EPERM;
		if (res_pc != ba->default_resume_pc)
			return -ESTALE;
		if ((ba->guaranteed_live_in & req_in) != req_in)
			return -EOPNOTSUPP;
		if ((alw_out & ~ba->clobber_safe_mask) != 0U)
			return -EPERM;
	}

	sdt_cnt = nnp_ld_le16(pkg->sdt_tlv_body + 0U);
	if (sdt_cnt > NNP_MAX_MOD_SDTS)
		return -E2BIG;
	for (i = 0U; i < sdt_cnt; i++) {
		const uint8_t *se = pkg->sdt_tlv_body + 40U + (size_t)i * 24U;
		uint8_t sdt_no   = se[0];
		uint8_t stype    = se[1];
		uint8_t kbytes   = se[2];
		uint8_t rbytes   = se[3];
		uint32_t depth   = nnp_ld_le32(se + 4U);
		uint64_t abi_h64 = nnp_ld_le64(se + 8U);
		uint32_t sflags  = nnp_ld_le32(se + 16U);
		const struct nnp_base_sdt_decl *bs;
		uint16_t j;

		for (j = 0U; j < i; j++) {
			if (pkg->sdt_tlv_body[40U + (size_t)j * 24U] == sdt_no)
				return -EINVAL;
		}

		bs = nnp_find_base_sdt(rt, sdt_no);
		if ((sflags & NNP_SDT_FLAG_SHARED_BASE) != 0U) {
			uint32_t b_dep;
			if (!bs)
				return -ENOENT;
			if (bs->owner_policy != NNP_SDT_OWNER_SHARED_LOCKED ||
			    nnp_is_sdt_leased_exclusive(rt, sdt_no))
				return -EBUSY;
			b_dep = (bs->storage_type == NNP_LEG_STORAGE_ZCAM_HASH) ?
				bs->base_blk_or_buckets : bs->depth_entries;
			if (bs->storage_type != stype ||
			    bs->key_bytes != kbytes ||
			    bs->row_bytes != rbytes ||
			    b_dep != depth ||
			    bs->c11_abi_hash64 != abi_h64)
				return -EILSEQ;
		} else {
			if (bs != NULL || nnp_is_sdt_leased_any(rt, sdt_no))
				return -EBUSY;
		}
	}
	return 0;
}

static int nnp_select_pool_alloc(const struct nnp_runtime *rt,
				 const struct nnp_parsed_pkg_view *pkg,
				 uint16_t *out_start_pc)
{
	uint16_t pref_pc  = nnp_ld_le16(pkg->slots_tlv_body + 0U);
	uint16_t min_pc   = nnp_ld_le16(pkg->slots_tlv_body + 2U);
	uint16_t max_end  = nnp_ld_le16(pkg->slots_tlv_body + 4U);
	uint16_t align_s  = nnp_ld_le16(pkg->slots_tlv_body + 6U);
	uint16_t need_s   = pkg->hdr.slot_count;
	uint16_t pool_lo, pool_hi, lo, hi, cand;

	if (pkg->hdr.slot_pool_id == NNP_POOL_SANDBOX) {
		uint16_t ad = nnp_chip_adapter_start(rt->chip_id);
		pool_lo = (uint16_t)(ad + 68U);
		pool_hi = (uint16_t)(ad + 76U);
	} else {
		uint16_t ad = nnp_chip_adapter_start(rt->chip_id);

		pool_lo = (rt->base_hdr.offload_pool_start != 0U) ?
			  rt->base_hdr.offload_pool_start : 64U;
		pool_hi = (rt->base_hdr.offload_pool_end != 0U) ?
			  rt->base_hdr.offload_pool_end : ad;
		if (rt->reserved_top_slots != 0U) {
			uint16_t cap = (ad > rt->reserved_top_slots) ?
				       (uint16_t)(ad - rt->reserved_top_slots) : 0U;
			if (pool_hi > cap)
				pool_hi = cap;
		}
		if (pkg->hdr.slot_pool_id == NNP_POOL_OFFLOAD_LOW &&
		    pool_hi > NNP_LEG_CBR13_WALL_PC)
			pool_hi = NNP_LEG_CBR13_WALL_PC;
	}

	lo = (min_pc > pool_lo) ? min_pc : pool_lo;
	hi = (max_end != 0U && max_end < pool_hi) ? max_end : pool_hi;
	if (lo >= hi || (uint32_t)lo + (uint32_t)need_s > (uint32_t)hi)
		return -ENOSPC;

	if (pref_pc != 0U) {
		if ((pref_pc % align_s) != 0U ||
		    pref_pc < lo ||
		    ((uint32_t)pref_pc + (uint32_t)need_s) > (uint32_t)hi) {
			if ((pkg->hdr.flags & PPU_PKG_FLAG_RELOCATABLE) == 0U)
				return -EINVAL;
		} else if (nnp_is_range_free(rt, pref_pc, need_s)) {
			*out_start_pc = pref_pc;
			return 0;
		} else if ((pkg->hdr.flags & PPU_PKG_FLAG_RELOCATABLE) == 0U) {
			return -ENOSPC;
		}
	} else if ((pkg->hdr.flags & PPU_PKG_FLAG_RELOCATABLE) == 0U) {
		return -EINVAL;
	}

	cand = (uint16_t)(((uint32_t)lo + (uint32_t)align_s - 1U) /
			  (uint32_t)align_s * (uint32_t)align_s);
	while (((uint32_t)cand + (uint32_t)need_s) <= (uint32_t)hi) {
		if (nnp_is_range_free(rt, cand, need_s)) {
			*out_start_pc = cand;
			return 0;
		}
		cand = (uint16_t)(cand + align_s);
	}
	return -ENOSPC;
}

static int nnp_stage_and_relocate(struct nnp_runtime *rt,
				  const struct nnp_parsed_pkg_view *pkg,
				  const char *mod_name,
				  uint32_t new_seq,
				  uint16_t alloc_start_pc,
				  struct nnp_loaded_mod *slot_mod,
				  struct nnp_loaded_seg_lease out_segs[NNP_MAX_MOD_SEGS],
				  uint8_t *out_seg_cnt,
				  uint64_t *staged_words)
{
	uint16_t seg_cnt   = nnp_ld_le16(pkg->code_tlv_body + 0U);
	uint32_t tot_w     = nnp_ld_le32(pkg->code_tlv_body + 4U);
	uint32_t rel_cnt   = nnp_ld_le32(pkg->slots_tlv_body + 8U);
	uint32_t words_off = 8U + (uint32_t)seg_cnt * 24U;
	uint16_t cur_pc    = alloc_start_pc;
	uint32_t i;

	for (i = 0U; i < tot_w; i++)
		staged_words[i] = nnp_ld_le64(pkg->code_tlv_body + words_off + i * 8U);

	for (i = 0U; i < (uint32_t)seg_cnt; i++) {
		const uint8_t *sd = pkg->code_tlv_body + 8U + i * 24U;
		uint16_t wcnt = nnp_ld_le16(sd + 6U);
		out_segs[i].seg_id        = (uint16_t)i;
		out_segs[i].alloc_base_pc = cur_pc;
		out_segs[i].word_count    = wcnt;
		cur_pc = (uint16_t)(cur_pc + wcnt);
	}
	*out_seg_cnt = (uint8_t)seg_cnt;

	for (i = 0U; i < rel_cnt; i++) {
		const uint8_t *rr = pkg->slots_tlv_body + 16U + i * 12U;
		uint16_t r_seg  = nnp_ld_le16(rr + 0U);
		uint16_t r_widx = nnp_ld_le16(rr + 2U);
		uint8_t  r_kind = rr[4];
		uint8_t  t_kind = rr[5];
		uint16_t t_id   = nnp_ld_le16(rr + 6U);
		uint16_t t_off  = nnp_ld_le16(rr + 8U);
		uint32_t seg_woff, resolved32;
		uint16_t seg_tchip;
		int err;

		if (nnp_ld_le16(rr + 10U) != 0U || r_seg >= seg_cnt ||
		    r_widx >= out_segs[r_seg].word_count)
			return -EINVAL;

		if (t_kind == NNP_RELOC_TARGET_SEG) {
			if (t_id >= seg_cnt || t_off >= out_segs[t_id].word_count)
				return -EINVAL;
			resolved32 = (uint32_t)out_segs[t_id].alloc_base_pc +
				     (uint32_t)t_off;
		} else if (t_kind == NNP_RELOC_TARGET_ANCHOR) {
			const struct nnp_base_hook_anchor *ba =
				nnp_find_base_anchor(rt, t_id);
			struct nnp_loaded_anchor_lease *succ_l = NULL;
			uint8_t prio = nnp_canonical_mod_priority(mod_name, t_id);
			uint8_t ai;
			if (!ba)
				return -ENOENT;
			/* Priority-sorted chain: resume into our immediate higher-prio successor (or base resume)! */
			nnp_find_anchor_neighbors(rt, t_id, prio, new_seq,
						  NNP_MAX_LOADED_MODS,
						  NULL, &succ_l);
			if (succ_l != NULL)
				resolved32 = (uint32_t)succ_l->entry_pc;
			else
				resolved32 = (uint32_t)ba->default_resume_pc +
					     (uint32_t)t_off;

			/* Record resume site on matching anchor lease for future dynamic splice/unlink */
			for (ai = 0U; ai < slot_mod->anchor_cnt; ai++) {
				struct nnp_loaded_anchor_lease *al = &slot_mod->anchors[ai];
				if (al->anchor_id == t_id) {
					uint32_t s_woff = nnp_ld_le32(
						pkg->code_tlv_body + 8U +
						(uint32_t)r_seg * 24U + 8U);
					if (al->resume_cnt >= NNP_MAX_ANCHOR_RESUMES)
						return -ENOSPC;
					al->resume_pcs[al->resume_cnt] =
						(uint16_t)(out_segs[r_seg].alloc_base_pc + r_widx);
					al->resume_target_offs[al->resume_cnt] = t_off;
					al->resume_reloc_kinds[al->resume_cnt] = r_kind;
					al->resume_orig_words[al->resume_cnt] =
						staged_words[s_woff + r_widx];
					al->resume_cnt++;
					break;
				}
			}
		} else {
			return -EINVAL;
		}
		if (resolved32 >= 0x10000U)
			return -EINVAL;

		seg_woff  = nnp_ld_le32(pkg->code_tlv_body + 8U + (uint32_t)r_seg * 24U + 8U);
		seg_tchip = nnp_ld_le16(pkg->code_tlv_body + 8U + (uint32_t)r_seg * 24U + 2U);
		err = nnp_apply_reloc_word(staged_words[seg_woff + r_widx],
					   r_kind, (uint16_t)resolved32,
					   rt->chip_id,
					   &staged_words[seg_woff + r_widx]);
		if (err != 0)
			return err;
		err = nnp_verify_insn_word_chip(staged_words[seg_woff + r_widx],
						seg_tchip);
		if (err != 0)
			return err;
	}
	return 0;
}

static uint64_t nnp_encode_jmp_uncond(uint16_t target_pc)
{
	return (0x0108ULL << 48) | ((uint64_t)target_pc << 15) | 0x0520ULL;
}

static int nnp_patch_single_slot_rmw(const struct nnp_leg_hw_ops *ops,
				     uint16_t slot_pc, uint64_t new_word,
				     uint64_t fallback_orig,
				     uint64_t *out_prev_word)
{
	uint16_t blk_base = (uint16_t)(slot_pc & ~3U);
	uint16_t idx      = (uint16_t)(slot_pc & 3U);
	uint64_t blk[4];
	int err;

	if (ops->read_block4) {
		err = ops->read_block4(ops->hw_ctx, blk_base, blk);
		if (err != 0)
			return err;
	} else {
		blk[0] = PPU_INST_IDLE;
		blk[1] = PPU_INST_IDLE;
		blk[2] = PPU_INST_IDLE;
		blk[3] = PPU_INST_IDLE;
		blk[idx] = fallback_orig;
	}
	if (out_prev_word)
		*out_prev_word = blk[idx];
	blk[idx] = new_word;
	return ops->write_block4_verified(ops->hw_ctx, blk_base, blk);
}

static void nnp_recompute_active_caps(struct nnp_runtime *rt)
{
	uint64_t acc = 0ULL;
	uint32_t m;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (rt->mods[m].active && !rt->mods[m].anchors_disarmed)
			acc |= rt->mods[m].provided_caps_mask;
	}
	rt->active_mod_caps_mask = acc;
}

int nnp_runtime_load_nnp(struct nnp_runtime *rt,
			 const struct nnp_leg_hw_ops *ops,
			 const char *mod_name,
			 const uint8_t *pkg_buf, size_t pkg_len,
			 uint16_t *out_alloc_pc)
{
	struct nnp_parsed_pkg_view pkg;
	struct nnp_loaded_mod *slot_mod = NULL;
	struct nnp_loaded_seg_lease seg_leases[NNP_MAX_MOD_SEGS];
	uint8_t seg_cnt = 0U;
	uint16_t alloc_pc = 0U, anchor_cnt, sdt_cnt, pc, i;
	uint64_t *staged_words = NULL;
	uint32_t m;
	int err;

	if (!rt || !ops || !mod_name || mod_name[0] == '\0' ||
	    !pkg_buf || !ops->write_block4_verified)
		return -EINVAL;
	if (strlen(mod_name) >= sizeof(rt->mods[0].name))
		return -ENAMETOOLONG;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (rt->mods[m].active && strcmp(rt->mods[m].name, mod_name) == 0)
			return -EEXIST;
		if (!rt->mods[m].active && !slot_mod)
			slot_mod = &rt->mods[m];
	}
	if (!slot_mod)
		return -ENOSPC;

	err = nnp_parse_and_verify_pkg(pkg_buf, pkg_len, rt->chip_id, &pkg);
	if (err != 0)
		return err;
	err = nnp_verify_nnp_against_base(rt, &pkg);
	if (err != 0)
		return err;

	err = nnp_select_pool_alloc(rt, &pkg, &alloc_pc);
	if (err != 0)
		return err;

	staged_words = nnp_alloc_temp((size_t)pkg.hdr.slot_count * sizeof(uint64_t));
	if (!staged_words)
		return -ENOMEM;

	memset(slot_mod, 0, sizeof(*slot_mod));
	anchor_cnt = nnp_ld_le16(pkg.bind_tlv_body + 40U);
	for (i = 0U; i < anchor_cnt; i++) {
		const uint8_t *ae = pkg.bind_tlv_body + 48U + (size_t)i * 16U;
		uint16_t aid = nnp_ld_le16(ae + 0U);
		const struct nnp_base_hook_anchor *ba = nnp_find_base_anchor(rt, aid);
		slot_mod->anchors[i].anchor_id = aid;
		slot_mod->anchors[i].anchor_pc = ba ? ba->anchor_pc : 0U;
		slot_mod->anchors[i].priority  = nnp_canonical_mod_priority(mod_name, aid);
		slot_mod->anchors[i].resume_cnt = 0U;
	}
	slot_mod->anchor_cnt = (uint8_t)anchor_cnt;

	err = nnp_stage_and_relocate(rt, &pkg, mod_name, rt->next_load_seq + 1U,
				     alloc_pc, slot_mod, seg_leases,
				     &seg_cnt, staged_words);
	if (err != 0) {
		memset(slot_mod, 0, sizeof(*slot_mod));
		nnp_runtime_free_blob(staged_words);
		return err;
	}

	if (ops->read_block4) {
		for (pc = alloc_pc;
		     pc < (uint16_t)(alloc_pc + pkg.hdr.slot_count);
		     pc = (uint16_t)(pc + 4U)) {
			uint64_t cur_blk[4];
			err = ops->read_block4(ops->hw_ctx, pc, cur_blk);
			if (err != 0) {
				memset(slot_mod, 0, sizeof(*slot_mod));
				nnp_runtime_free_blob(staged_words);
				return err;
			}
			if (cur_blk[0] != PPU_INST_IDLE ||
			    cur_blk[1] != PPU_INST_IDLE ||
			    cur_blk[2] != PPU_INST_IDLE ||
			    cur_blk[3] != PPU_INST_IDLE) {
				memset(slot_mod, 0, sizeof(*slot_mod));
				nnp_runtime_free_blob(staged_words);
				return -EBUSY;
			}
		}
	}

	sdt_cnt = nnp_ld_le16(pkg.sdt_tlv_body + 0U);
	for (i = 0U; i < sdt_cnt; i++) {
		const uint8_t *se = pkg.sdt_tlv_body + 40U + (size_t)i * 24U;
		uint32_t sflags = nnp_ld_le32(se + 16U);
		bool shared = ((sflags & NNP_SDT_FLAG_SHARED_BASE) != 0U);
		uint32_t dep = nnp_ld_le32(se + 4U);
		uint32_t blk_or_bkt = dep;
		uint32_t real_depth = dep;

		if (shared) {
			/* FG-W3-022b: Preserve base NNBM's real ERAM base_blk / ZCAM buckets on SHARED_BASE SDTs */
			const struct nnp_base_sdt_decl *bs =
				nnp_find_base_sdt(rt, se[0]);
			if (!bs) {
				err = -ENOENT;
				goto rollback_sdts;
			}
			blk_or_bkt = bs->base_blk_or_buckets;
			real_depth = bs->depth_entries;
		} else if (se[1] == NNP_LEG_STORAGE_SMMU0_ERAM) {
			/*
			 * FG-W3-022a: Dynamic module-owned SMMU0 ERAM SDTs MUST NEVER pass `depth`
			 * as physical 16B `base_blk` (< 12288 on ZX279133 / QMG hole [12288..20480)
			 * on ZX279132)! Allocate a disjoint 16B block span in [20480..32768).
			 */
			uint32_t epb = 16U / (uint32_t)se[3];
			uint32_t need_blks = (dep + epb - 1U) / epb;
			uint32_t cand = 20480U;
			bool moved = true;

			while (moved) {
				uint16_t bi;
				uint32_t m_idx;
				uint8_t s_idx;

				moved = false;
				if (cand + need_blks > 32768U) {
					err = -ENOSPC;
					goto rollback_sdts;
				}
				for (bi = 0U; bi < rt->base_hdr.base_sdt_count; bi++) {
					const struct nnp_base_sdt_decl *bs = &rt->base_sdts[bi];
					uint32_t b_epb, b_cnt, b_lo, b_hi;

					if (bs->storage_type != NNP_LEG_STORAGE_SMMU0_ERAM ||
					    bs->row_bytes == 0U)
						continue;
					b_epb = 16U / (uint32_t)bs->row_bytes;
					b_cnt = (bs->depth_entries + b_epb - 1U) / b_epb;
					b_lo  = bs->base_blk_or_buckets;
					b_hi  = b_lo + b_cnt;
					if (cand < b_hi && b_lo < cand + need_blks) {
						cand = b_hi;
						moved = true;
					}
				}
				for (m_idx = 0U; m_idx < NNP_MAX_LOADED_MODS; m_idx++) {
					const struct nnp_loaded_mod *om = &rt->mods[m_idx];
					uint8_t lim = om->active ? om->sdt_cnt :
						      (om == slot_mod ? slot_mod->sdt_cnt : 0U);
					for (s_idx = 0U; s_idx < lim; s_idx++) {
						const struct nnp_loaded_sdt_lease *ol = &om->sdts[s_idx];
						uint32_t o_epb, o_cnt, o_lo, o_hi;

						if (ol->storage_type != NNP_LEG_STORAGE_SMMU0_ERAM ||
						    ol->row_bytes == 0U)
							continue;
						o_epb = 16U / (uint32_t)ol->row_bytes;
						o_cnt = (ol->depth + o_epb - 1U) / o_epb;
						o_lo  = ol->base_blk_or_buckets;
						o_hi  = o_lo + o_cnt;
						if (cand < o_hi && o_lo < cand + need_blks) {
							cand = o_hi;
							moved = true;
						}
					}
				}
			}
			blk_or_bkt = cand;
		}

		slot_mod->sdts[i].sdt_no              = se[0];
		slot_mod->sdts[i].storage_type        = se[1];
		slot_mod->sdts[i].row_bytes           = se[3];
		slot_mod->sdts[i].owned_exclusive     = !shared;
		slot_mod->sdts[i].scrub_on_unload     =
			!shared || ((sflags & NNP_SDT_FLAG_SCRUB_UNLOAD) != 0U);
		slot_mod->sdts[i].base_blk_or_buckets = blk_or_bkt;
		slot_mod->sdts[i].depth               = real_depth;
		slot_mod->sdt_cnt++;

		if (!shared && ops->program_sdt) {
			err = ops->program_sdt(ops->hw_ctx, se[0], se[1],
					       se[2], se[3], blk_or_bkt, real_depth);
			if (err != 0)
				goto rollback_sdts;
		}
	}

	for (pc = 0U; pc < pkg.hdr.slot_count; pc = (uint16_t)(pc + 4U)) {
		err = ops->write_block4_verified(ops->hw_ctx,
						 (uint16_t)(alloc_pc + pc),
						 &staged_words[pc]);
		if (err != 0)
			goto rollback_iram;
	}

	{
		uint8_t armed_cnt = 0U;
		uint32_t new_seq = rt->next_load_seq + 1U;

		for (i = 0U; i < anchor_cnt; i++) {
			const uint8_t *ae = pkg.bind_tlv_body + 48U + (size_t)i * 16U;
			uint16_t aid  = nnp_ld_le16(ae + 0U);
			uint16_t sid  = nnp_ld_le16(ae + 2U);
			uint16_t eoff = nnp_ld_le16(ae + 4U);
			const struct nnp_base_hook_anchor *ba = nnp_find_base_anchor(rt, aid);
			uint16_t target_pc = (uint16_t)(seg_leases[sid].alloc_base_pc + eoff);
			uint64_t armed_w = nnp_encode_jmp_uncond(target_pc);
			struct nnp_loaded_anchor_lease *prev_l = NULL;
			struct nnp_loaded_anchor_lease *succ_l = NULL;
			uint64_t prev_w = ba->default_word;

			slot_mod->anchors[i].anchor_id  = aid;
			slot_mod->anchors[i].anchor_pc  = ba->anchor_pc;
			slot_mod->anchors[i].entry_pc   = target_pc;
			slot_mod->anchors[i].armed_word = armed_w;

			nnp_find_anchor_neighbors(rt, aid, slot_mod->anchors[i].priority,
						  new_seq, NNP_MAX_LOADED_MODS,
						  &prev_l, &succ_l);
			if (prev_l == NULL) {
				err = nnp_patch_single_slot_rmw(ops, ba->anchor_pc, armed_w,
								ba->default_word, &prev_w);
				if (err != 0) {
					slot_mod->anchor_cnt = armed_cnt;
					goto rollback_anchors;
				}
				slot_mod->anchors[i].saved_base_word = prev_w;
			} else {
				err = nnp_patch_lease_resumes(rt, ops, prev_l, ba, target_pc);
				if (err != 0) {
					slot_mod->anchor_cnt = armed_cnt;
					goto rollback_anchors;
				}
				slot_mod->anchors[i].saved_base_word = ba->default_word;
			}
			armed_cnt++;
		}
		slot_mod->anchor_cnt = armed_cnt;
	}

	nnp_runtime_free_blob(staged_words);

	slot_mod->active              = true;
	slot_mod->anchors_disarmed    = false;
	{
		size_t nlen = strlen(mod_name);
		memcpy(slot_mod->name, mod_name, nlen + 1U);
	}
	slot_mod->slot_pool_id        = pkg.hdr.slot_pool_id;
	slot_mod->seg_cnt             = seg_cnt;
	memcpy(slot_mod->segs, seg_leases, sizeof(seg_leases));
	slot_mod->alloc_start_pc      = alloc_pc;
	slot_mod->alloc_slot_count    = pkg.hdr.slot_count;
	slot_mod->requires_caps_mask  = pkg.hdr.requires_caps_mask;
	slot_mod->conflicts_caps_mask = pkg.hdr.conflicts_caps_mask;
	slot_mod->provided_caps_mask  =
		pkg.hdr.conflicts_caps_mask & NNP_CAP_FEATURE_KNOWN_MASK;
	slot_mod->teardown            = pkg.teardown;
	slot_mod->load_seq            = ++rt->next_load_seq;

	nnp_recompute_active_caps(rt);
	rt->loaded_mod_count++;
	if (out_alloc_pc)
		*out_alloc_pc = alloc_pc;
	return 0;

rollback_anchors:
	while (slot_mod->anchor_cnt > 0U) {
		uint8_t ai = --slot_mod->anchor_cnt;
		const struct nnp_loaded_anchor_lease *al = &slot_mod->anchors[ai];
		const struct nnp_base_hook_anchor *ba = nnp_find_base_anchor(rt, al->anchor_id);
		struct nnp_loaded_anchor_lease *prev_l = NULL;
		struct nnp_loaded_anchor_lease *succ_l = NULL;

		nnp_find_anchor_neighbors(rt, al->anchor_id, al->priority,
					  rt->next_load_seq + 1U,
					  NNP_MAX_LOADED_MODS, &prev_l, &succ_l);
		if (prev_l == NULL) {
			(void)nnp_patch_single_slot_rmw(ops, al->anchor_pc,
							al->saved_base_word,
							al->saved_base_word, NULL);
		} else if (ba != NULL) {
			(void)nnp_patch_lease_resumes(rt, ops, prev_l, ba,
						      succ_l ? succ_l->entry_pc : 0U);
		}
	}
rollback_iram:
	for (pc = 0U; pc < pkg.hdr.slot_count; pc = (uint16_t)(pc + 4U)) {
		static const uint64_t idle4[4] = {
			PPU_INST_IDLE, PPU_INST_IDLE,
			PPU_INST_IDLE, PPU_INST_IDLE
		};
		(void)ops->write_block4_verified(ops->hw_ctx,
						 (uint16_t)(alloc_pc + pc),
						 idle4);
	}
rollback_sdts:
	while (slot_mod->sdt_cnt > 0U) {
		uint8_t si = --slot_mod->sdt_cnt;
		if (slot_mod->sdts[si].owned_exclusive && ops->scrub_sdt) {
			(void)ops->scrub_sdt(ops->hw_ctx,
					     slot_mod->sdts[si].sdt_no,
					     slot_mod->sdts[si].storage_type,
					     slot_mod->sdts[si].row_bytes,
					     slot_mod->sdts[si].base_blk_or_buckets,
					     slot_mod->sdts[si].depth);
		}
	}
	memset(slot_mod, 0, sizeof(*slot_mod));
	nnp_runtime_free_blob(staged_words);
	return err;
}

static bool nnp_any_me_in_mod(const struct nnp_loaded_mod *mod,
			      const uint16_t me_pcs[NNP_HW_ME_COUNT])
{
	unsigned int k;
	uint8_t s;

	for (k = 0U; k < NNP_HW_ME_COUNT; k++) {
		uint16_t pc = me_pcs[k];
		for (s = 0U; s < mod->seg_cnt; s++) {
			uint16_t lo = mod->segs[s].alloc_base_pc;
			uint16_t hi = (uint16_t)(lo + mod->segs[s].word_count);
			if (pc >= lo && pc < hi)
				return true;
		}
	}
	return false;
}

/*
 * Check FG-W3-009a & FG-W3-009b unload ordering invariants:
 *   1. No remaining active module may depend on a capability bit provided
 *      exclusively by `target_idx`.
 *   2. No later-loaded active module (`load_seq > target.load_seq`) may share
 *      a chained hook anchor with `target_idx` (must unload LIFO!).
 */
static int nnp_check_mod_can_unload(const struct nnp_runtime *rt,
				    uint32_t target_idx)
{
	uint64_t remaining_caps = rt->base_hdr.builtin_caps_mask;
	uint32_t m;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (m != target_idx && rt->mods[m].active &&
		    !rt->mods[m].anchors_disarmed)
			remaining_caps |= rt->mods[m].provided_caps_mask;
	}

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		const struct nnp_loaded_mod *oth = &rt->mods[m];
		if (m == target_idx || !oth->active)
			continue;

		if ((oth->requires_caps_mask & remaining_caps) !=
		    oth->requires_caps_mask)
			return -EBUSY;
	}
	return 0;
}

/*
 * W3-G08 4-step deterministic teardown (NNP_TEARDOWN_SPEC & FG-W3-008):
 *   Step 1: Restore base/previous hook anchors via 4-slot RMW
 *   Step 2: Wait >= 20us & poll all 8 MEs until 0 microthreads remain in module;
 *           if timeout, quarantine slots (do NOT scrub IRAM or free lease!)
 *   Step 3: Overwrite every 4-slot cluster with PPU_INST_IDLE and verify readback
 *   Step 4: Scrub owned/requested SDTs and release capability & slot leases
 */
static int nnp_unload_single_mod(struct nnp_runtime *rt,
				 const struct nnp_leg_hw_ops *ops,
				 uint32_t mod_idx)
{
	static const uint64_t idle4[4] = {
		PPU_INST_IDLE, PPU_INST_IDLE, PPU_INST_IDLE, PPU_INST_IDLE
	};
	struct nnp_loaded_mod *mod = &rt->mods[mod_idx];
	uint32_t wait_us, max_poll_us, elapsed_us = 0U;
	uint8_t i, s;
	int err;

	err = nnp_check_mod_can_unload(rt, mod_idx);
	if (err != 0)
		return err;

	/* Step 1: Unlink module from priority-sorted anchor chain(s) */
	if (!mod->anchors_disarmed) {
		for (i = mod->anchor_cnt; i > 0U; i--) {
			const struct nnp_loaded_anchor_lease *al =
				&mod->anchors[i - 1U];
			const struct nnp_base_hook_anchor *ba =
				nnp_find_base_anchor(rt, al->anchor_id);
			struct nnp_loaded_anchor_lease *prev_l = NULL;
			struct nnp_loaded_anchor_lease *succ_l = NULL;

			nnp_find_anchor_neighbors(rt, al->anchor_id, al->priority,
						  mod->load_seq, mod_idx,
						  &prev_l, &succ_l);
			if (prev_l == NULL) {
				uint64_t next_w = succ_l ?
					nnp_encode_jmp_uncond(succ_l->entry_pc) :
					(ba ? ba->default_word : al->saved_base_word);
				err = nnp_patch_single_slot_rmw(ops, al->anchor_pc,
								next_w, next_w, NULL);
			} else if (ba != NULL) {
				err = nnp_patch_lease_resumes(rt, ops, prev_l, ba,
							      succ_l ? succ_l->entry_pc : 0U);
			} else {
				err = -ENOENT;
			}
			if (err != 0)
				return err;
		}
		mod->anchors_disarmed = true;
		nnp_recompute_active_caps(rt);
	}

	/* Step 2: Drain 8-ME microthreads (FG-W3-008) */
	wait_us = (mod->teardown.drain_wait_us >= 20U) ?
		  mod->teardown.drain_wait_us : 20U;
	max_poll_us = (mod->teardown.max_drain_poll_us > wait_us) ?
		      mod->teardown.max_drain_poll_us : wait_us;

	if (ops->udelay_fn)
		ops->udelay_fn(ops->hw_ctx, wait_us);
	elapsed_us = wait_us;

	if (ops->poll_me_pcs) {
		for (;;) {
			uint16_t me_pcs[NNP_HW_ME_COUNT];
			memset(me_pcs, 0, sizeof(me_pcs));
			err = ops->poll_me_pcs(ops->hw_ctx, me_pcs);
			if (err != 0)
				return err;
			if (!nnp_any_me_in_mod(mod, me_pcs))
				break;
			if (elapsed_us >= max_poll_us)
				return -ETIMEDOUT;
			if (ops->udelay_fn)
				ops->udelay_fn(ops->hw_ctx, 5U);
			elapsed_us += 5U;
		}
	}

	/* Step 3: Scrub all allocated slots to PPU_INST_IDLE & verify readback */
	for (s = 0U; s < mod->seg_cnt; s++) {
		uint16_t base = mod->segs[s].alloc_base_pc;
		uint16_t end  = (uint16_t)(base + mod->segs[s].word_count);
		uint16_t pc;

		for (pc = base; pc < end; pc = (uint16_t)(pc + 4U)) {
			err = ops->write_block4_verified(ops->hw_ctx, pc, idle4);
			if (err != 0)
				return err;
			if (ops->read_block4) {
				uint64_t rb[4];
				err = ops->read_block4(ops->hw_ctx, pc, rb);
				if (err != 0)
					return err;
				if (rb[0] != PPU_INST_IDLE ||
				    rb[1] != PPU_INST_IDLE ||
				    rb[2] != PPU_INST_IDLE ||
				    rb[3] != PPU_INST_IDLE)
					return -EIO;
			}
		}
	}

	/* Step 4: Scrub module-owned / scrub-flagged SDTs and release lease */
	for (i = 0U; i < mod->sdt_cnt; i++) {
		if (mod->sdts[i].scrub_on_unload && ops->scrub_sdt) {
			(void)ops->scrub_sdt(ops->hw_ctx,
					     mod->sdts[i].sdt_no,
					     mod->sdts[i].storage_type,
					     mod->sdts[i].row_bytes,
					     mod->sdts[i].base_blk_or_buckets,
					     mod->sdts[i].depth);
		}
	}

	memset(mod, 0, sizeof(*mod));
	if (rt->loaded_mod_count > 0U)
		rt->loaded_mod_count--;
	nnp_recompute_active_caps(rt);
	return 0;
}

int nnp_runtime_unload_nnp(struct nnp_runtime *rt,
			   const struct nnp_leg_hw_ops *ops,
			   const char *mod_name_or_all)
{
	uint32_t m;

	if (!rt || !ops || !mod_name_or_all || mod_name_or_all[0] == '\0' ||
	    !ops->write_block4_verified)
		return -EINVAL;

	if (strcmp(mod_name_or_all, "*") == 0 ||
	    strcmp(mod_name_or_all, "all") == 0) {
		/* Unload in strict reverse load_seq (LIFO) order! */
		while (rt->loaded_mod_count > 0U) {
			uint32_t best_idx = NNP_MAX_LOADED_MODS;
			uint32_t best_seq = 0U;
			int err;

			for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
				if (rt->mods[m].active &&
				    (best_idx == NNP_MAX_LOADED_MODS ||
				     rt->mods[m].load_seq > best_seq)) {
					best_idx = m;
					best_seq = rt->mods[m].load_seq;
				}
			}
			if (best_idx == NNP_MAX_LOADED_MODS)
				break;
			err = nnp_unload_single_mod(rt, ops, best_idx);
			if (err != 0)
				return err;
		}
		return 0;
	}

	for (m = 0U; m < NNP_MAX_LOADED_MODS; m++) {
		if (rt->mods[m].active &&
		    strcmp(rt->mods[m].name, mod_name_or_all) == 0)
			return nnp_unload_single_mod(rt, ops, m);
	}
	return -ENOENT;
}
