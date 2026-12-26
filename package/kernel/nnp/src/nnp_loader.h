/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_loader.h — libnnp Base ([prefix-]nnp.bin) & Offload (.nnp) Runtime State Machine
 */
#ifndef NNP_LOADER_H
#define NNP_LOADER_H

#include "nnp_core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NNP_MAX_LOADED_MODS       32U
#define NNP_MAX_MOD_SEGS          8U
#define NNP_MAX_MOD_ANCHORS       8U
#define NNP_MAX_ANCHOR_RESUMES    8U
#define NNP_MAX_MOD_SDTS          16U
#define NNP_MAX_BASE_ANCHORS      64U
#define NNP_MAX_BASE_SDTS         128U
#define NNP_HW_ME_COUNT           8U

struct nnp_leg_hw_ops {
	void *hw_ctx;
	int (*quiesce_spa)(void *ctx);
	int (*apply_spa_trailer)(void *ctx, const uint8_t *spa_bytes,
				 size_t spa_len, uint16_t chip_id);
	int (*write_block4_verified)(void *ctx, uint16_t base_pc,
				     const uint64_t words[4]);
	int (*read_block4)(void *ctx, uint16_t base_pc,
			   uint64_t out_words[4]);
	int (*program_sdt)(void *ctx, uint8_t sdt_no, uint8_t storage_type,
			   uint8_t key_bytes, uint8_t row_bytes,
			   uint32_t base_blk_or_buckets, uint32_t depth);
	int (*scrub_sdt)(void *ctx, uint8_t sdt_no, uint8_t storage_type,
			 uint8_t row_bytes, uint32_t base_blk_or_buckets,
			 uint32_t depth);
	int (*poll_me_pcs)(void *ctx, uint16_t out_me_pcs[NNP_HW_ME_COUNT]);
	void (*udelay_fn)(void *ctx, uint32_t usec);
};

struct nnp_loaded_seg_lease {
	uint16_t seg_id;
	uint16_t alloc_base_pc;
	uint16_t word_count;
};

struct nnp_loaded_anchor_lease {
	uint16_t anchor_id;
	uint16_t anchor_pc;
	uint16_t entry_pc;
	uint8_t  priority;
	uint8_t  resume_cnt;
	uint64_t saved_base_word;
	uint64_t armed_word;
	uint16_t resume_pcs[NNP_MAX_ANCHOR_RESUMES];
	uint16_t resume_target_offs[NNP_MAX_ANCHOR_RESUMES];
	uint8_t  resume_reloc_kinds[NNP_MAX_ANCHOR_RESUMES];
	uint64_t resume_orig_words[NNP_MAX_ANCHOR_RESUMES];
};

struct nnp_loaded_sdt_lease {
	uint8_t  sdt_no;
	uint8_t  storage_type;
	uint8_t  row_bytes;
	bool     owned_exclusive;
	bool     scrub_on_unload;
	uint32_t base_blk_or_buckets;
	uint32_t depth;
};

struct nnp_loaded_mod {
	bool     active;
	bool     anchors_disarmed;
	char     name[64];
	uint8_t  slot_pool_id;
	uint8_t  seg_cnt;
	struct nnp_loaded_seg_lease segs[NNP_MAX_MOD_SEGS];
	uint16_t alloc_start_pc;
	uint16_t alloc_slot_count;
	uint64_t requires_caps_mask;
	uint64_t conflicts_caps_mask;
	uint64_t provided_caps_mask;
	struct nnp_teardown_spec teardown;
	uint8_t  anchor_cnt;
	struct nnp_loaded_anchor_lease anchors[NNP_MAX_MOD_ANCHORS];
	uint8_t  sdt_cnt;
	struct nnp_loaded_sdt_lease sdts[NNP_MAX_MOD_SDTS];
	uint32_t load_seq;
};

struct nnp_runtime {
	uint16_t chip_id;
	bool     base_loaded;
	uint16_t reserved_top_slots;
	struct nnp_base_manifest_hdr base_hdr;
	uint8_t  base_manifest_sha256[32];
	struct nnp_base_sdt_decl base_sdts[NNP_MAX_BASE_SDTS];
	struct nnp_base_hook_anchor base_anchors[NNP_MAX_BASE_ANCHORS];

	uint8_t *active_base_blob;
	size_t   active_base_blob_len;

	uint64_t active_mod_caps_mask;
	uint32_t loaded_mod_count;
	uint32_t next_load_seq;
	uint32_t reload_generation;
	struct nnp_loaded_mod mods[NNP_MAX_LOADED_MODS];
};

int nnp_runtime_init(struct nnp_runtime *rt, uint16_t chip_id);
void nnp_runtime_free_blob(void *ptr);

/* Canonical pipeline priority (0..255, smaller runs first on shared anchor). */
uint8_t nnp_canonical_mod_priority(const char *mod_name, uint16_t anchor_id);

int nnp_apply_reloc_word(uint64_t word, uint8_t reloc_kind,
			 uint16_t resolved_pc, uint16_t chip_id,
			 uint64_t *out_word);

int nnp_runtime_load_base(struct nnp_runtime *rt,
			  const struct nnp_leg_hw_ops *ops,
			  const uint8_t *img_buf, size_t img_len,
			  uint8_t *owned_copy_buf,
			  bool force_unload_nnp);

int nnp_verify_nnp_against_base(const struct nnp_runtime *rt,
				const struct nnp_parsed_pkg_view *pkg);

int nnp_runtime_load_nnp(struct nnp_runtime *rt,
			 const struct nnp_leg_hw_ops *ops,
			 const char *mod_name,
			 const uint8_t *pkg_buf, size_t pkg_len,
			 uint16_t *out_alloc_pc);

int nnp_runtime_unload_nnp(struct nnp_runtime *rt,
			   const struct nnp_leg_hw_ops *ops,
			   const char *mod_name_or_all);

#ifdef __cplusplus
}
#endif

#endif /* NNP_LOADER_H */
