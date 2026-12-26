/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_format.h — Native NPU Programmable Microcode Offload (NNP)
 * Unified C11 / Linux Kernel Binary Format & Anti-Collision ABI (v1.0)
 */
#ifndef NNP_FORMAT_H
#define NNP_FORMAT_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#include <linux/build_bug.h>
#define NNP_LEG_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <errno.h>
#define NNP_LEG_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 1. Unified 64-bit Capability & Hook Anchor Bitmap (NNP_CAP_*) */
#define NNP_CAP_IPV4_NAT             (1ULL << 0)
#define NNP_CAP_IPV6_FWD             (1ULL << 1)
#define NNP_CAP_PPPOE                (1ULL << 2)
#define NNP_CAP_VLAN_QINQ            (1ULL << 3)
#define NNP_CAP_VXLAN_TUN            (1ULL << 4)
#define NNP_CAP_DDOS_SYN             (1ULL << 5)
#define NNP_CAP_WIRETAP              (1ULL << 6)
#define NNP_CAP_L2_BRIDGE            (1ULL << 7)
#define NNP_CAP_SQM_PLCR             (1ULL << 8)
#define NNP_CAP_TUN_FAKEIP           (1ULL << 9)
#define NNP_CAP_WOE_WIFI             (1ULL << 10)
#define NNP_CAP_FEATURE_KNOWN_MASK   0x00000000000007ffULL

#define NNP_CAP_ANCHOR_INGRESS_RAW   (1ULL << 32)
#define NNP_CAP_ANCHOR_L3_PARSED     (1ULL << 33)
#define NNP_CAP_ANCHOR_POST_LOOKUP   (1ULL << 34)
#define NNP_CAP_ANCHOR_EGRESS_PRE    (1ULL << 35)
#define NNP_CAP_INFRA_CPU_PUNT_MULTI (1ULL << 36)
#define NNP_CAP_ANCHOR_KNOWN_MASK    0x0000001f00000000ULL

#define NNP_CAP_ALL_KNOWN_MASK \
	(NNP_CAP_FEATURE_KNOWN_MASK | NNP_CAP_ANCHOR_KNOWN_MASK)

#define NNP_BASE_MINIMAL_CAPS \
	(NNP_CAP_ANCHOR_INGRESS_RAW | NNP_CAP_ANCHOR_L3_PARSED | \
	 NNP_CAP_ANCHOR_POST_LOOKUP | NNP_CAP_ANCHOR_EGRESS_PRE | \
	 NNP_CAP_INFRA_CPU_PUNT_MULTI)

/* 2. Shared 80-Byte Package Header (struct ppu_pkg_header) */
#define PPU_MAGIC_ZNP_LE             0x00504e5aU
#define PPU_MAGIC_NNP_LE             0x00504e4eU
#define PPU_MAGIC_LEGACY_NNP_LE     0x42504e5aU
#define PPU_MAGIC_LEGACY_ZNP2_LE     0x32504e5aU

#define ZNP_FORMAT_VERSION           2U
#define NNP_FORMAT_VERSION           1U

#define PPU_CHIP_ZX279133            0x9133U
#define PPU_CHIP_ZX279132            0x9132U
#define PPU_CHIP_DUAL_133_132        0x91ffU

#define PPU_PKG_KIND_ZNP             0x01U
#define PPU_PKG_KIND_NNP             0x02U

#define NNP_POOL_OFFLOAD_MAIN        0x10U
#define NNP_POOL_OFFLOAD_LOW         0x11U
#define NNP_POOL_SANDBOX             0x12U

#define PPU_PKG_FLAG_Z3_PROVEN       (1U << 0)
#define PPU_PKG_FLAG_SIM_VERIFIED    (1U << 1)
#define PPU_PKG_FLAG_RELOCATABLE     (1U << 2)
#define PPU_PKG_FLAG_SPA_OVERRIDE    (1U << 3)
#define PPU_PKG_FLAG_PORTABLE_IR     (1U << 4)
#define PPU_PKG_FLAGS_KNOWN_MASK     0x001fU

#define PPU_ENTRY_PC_MULTI_HOOK      0xffffU
#define PPU_MAX_TLV_COUNT            64U
#define PPU_VALID_WORD_MASK          0x07ffffffffffffffULL /* FG-003 */
#define PPU_INST_IDLE                0x0018000000000040ULL /* FG-011 */
#define PPU_INST_COMMIT_EOP          0x0018000000000000ULL /* FG-066 */
#define PPU_TAIL80_BE59_CRC32        0xd93c938fU           /* FG-017 */

#define NNP_LEG_ZX279133_MAX_PC          12288U
#define NNP_ZX279133_ADAPTER_START   12128U
#define NNP_ZX279133_TAIL80_START    12208U

#define NNP_LEG_ZX279132_MAX_PC          16384U
#define NNP_ZX279132_ADAPTER_START   16224U
#define NNP_ZX279132_TAIL80_START    16304U

#define NNP_LEG_ADAPTER_SLOTS            80U
#define NNP_LEG_TAIL80_SLOTS             80U
#define NNP_LEG_CBR13_WALL_PC            8192U                 /* FG-009 */

struct ppu_pkg_header {
	uint8_t  magic[4];
	uint16_t format_ver;
	uint16_t chip_id;
	uint8_t  pkg_kind;
	uint8_t  slot_pool_id;
	uint16_t flags;
	uint16_t entry_pc;
	uint16_t slot_count;
	uint16_t tlv_count;
	uint16_t reserved16;
	uint32_t payload_byte_len;
	uint32_t header_crc32;
	uint32_t reserved32;
	uint64_t requires_caps_mask;
	uint64_t conflicts_caps_mask;
	uint8_t  payload_sha256[32];
};
NNP_LEG_STATIC_ASSERT(sizeof(struct ppu_pkg_header) == 80,
		  "ppu_pkg_header MUST be exactly 80 bytes (0x50)");

/* 3. TLV Framing & NNP Mandatory TLV Payloads */
#define PPU_TLV_FLAG_CRITICAL        (1U << 0)

#define PPU_TLV_CODE_SLOTS           0x0001U
#define PPU_TLV_META_INFO            0x0002U
#define PPU_TLV_PORTABLE_IR_DIGEST   0x0003U

#define NNP_TLV_BASE_BIND            0x0201U
#define NNP_TLV_OFFLOAD_SLOTS        0x0202U
#define NNP_TLV_SDT_REQ              0x0203U
#define NNP_TLV_TEARDOWN_SPEC        0x0204U

struct ppu_tlv_header {
	uint16_t tlv_type;
	uint16_t tlv_flags;
	uint32_t tlv_len;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct ppu_tlv_header) == 8,
		  "ppu_tlv_header MUST be 8 bytes");

struct ppu_code_slots_hdr {
	uint16_t seg_count;
	uint16_t reserved16;
	uint32_t total_words;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct ppu_code_slots_hdr) == 8,
		  "ppu_code_slots_hdr MUST be 8 bytes");

struct ppu_code_segment_desc {
	uint16_t seg_id;
	uint16_t target_chip;
	uint16_t base_pc;
	uint16_t word_count;
	uint32_t word_array_offset;
	uint32_t preserved_spr_mask;
	uint32_t live_out_spr_mask;
	uint32_t wcet_cycles;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct ppu_code_segment_desc) == 24,
		  "ppu_code_segment_desc MUST be 24 bytes");

#define NNP_ANCHOR_INGRESS_RAW       1U
#define NNP_ANCHOR_L3_PARSED         2U
#define NNP_ANCHOR_POST_LOOKUP       3U
#define NNP_ANCHOR_EGRESS_PRE        4U

#define NNP_BIND_FLAG_STRICT_SHA256  (1U << 0)

struct nnp_anchor_bind_entry {
	uint16_t anchor_id;
	uint16_t seg_id;
	uint16_t seg_entry_offset;
	uint16_t expected_resume_pc;
	uint32_t required_live_in;
	uint32_t allowed_live_out;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_anchor_bind_entry) == 16,
		  "nnp_anchor_bind_entry MUST be 16 bytes");

struct nnp_base_bind_hdr {
	uint16_t min_base_abi_major;
	uint16_t min_base_abi_minor;
	uint32_t bind_flags;
	uint8_t  base_manifest_sha256[32];
	uint16_t anchor_bind_count;
	uint16_t reserved16;
	uint32_t reserved32;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_base_bind_hdr) == 48,
		  "nnp_base_bind_hdr MUST be 48 bytes");

#define NNP_RELOC_BR_YES_PC          1U
#define NNP_RELOC_BR_NO_PC           2U
#define NNP_RELOC_CALL_TARGET        3U
#define NNP_RELOC_LOOP_BODY          4U
#define NNP_RELOC_LOOP_EXIT          5U
#define NNP_RELOC_CBR13_TARGET       6U
#define NNP_RELOC_ANCHOR_RESUME      7U

#define NNP_RELOC_TARGET_SEG         0U
#define NNP_RELOC_TARGET_ANCHOR      1U

struct nnp_reloc_record {
	uint16_t seg_id;
	uint16_t word_index;
	uint8_t  reloc_kind;
	uint8_t  target_kind;
	uint16_t target_id;
	uint16_t target_slot_offset;
	uint16_t reserved16;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_reloc_record) == 12,
		  "nnp_reloc_record MUST be 12 bytes");

struct nnp_offload_slots_hdr {
	uint16_t preferred_base_pc;
	uint16_t min_valid_pc;
	uint16_t max_valid_end_pc;
	uint16_t align_slots;
	uint32_t reloc_count;
	uint32_t reserved32;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_offload_slots_hdr) == 16,
		  "nnp_offload_slots_hdr MUST be 16 bytes");

#define NNP_LEG_STORAGE_SMMU0_ERAM       1U
#define NNP_LEG_STORAGE_BANNED_SE_DDR    2U /* FG-106 */
#define NNP_LEG_STORAGE_ZCAM_HASH        3U

#define NNP_SDT_FLAG_SHARED_BASE     (1U << 0)
#define NNP_SDT_FLAG_TC_FT_TARGET    (1U << 1)
#define NNP_SDT_FLAG_SCRUB_UNLOAD    (1U << 2)

struct nnp_sdt_req_hdr {
	uint16_t sdt_req_count;
	uint16_t reserved16;
	uint32_t schema_bundle_ver;
	uint8_t  c11_header_sha256[32];
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_sdt_req_hdr) == 40,
		  "nnp_sdt_req_hdr MUST be 40 bytes");

struct nnp_sdt_req_entry {
	uint8_t  sdt_no;
	uint8_t  storage_type;
	uint8_t  key_bytes;
	uint8_t  row_bytes;
	uint32_t depth_or_buckets;
	uint64_t c11_abi_hash64;
	uint32_t flags;
	uint32_t name_id;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_sdt_req_entry) == 24,
		  "nnp_sdt_req_entry MUST be 24 bytes");

#define NNP_TEARDOWN_RESTORE_ANCHORS   (1U << 0)
#define NNP_TEARDOWN_DRAIN_MICROTHREAD (1U << 1)
#define NNP_TEARDOWN_SCRUB_IDLE_VERIFY (1U << 2)
#define NNP_TEARDOWN_SCRUB_OWNED_SDTS  (1U << 3)
#define NNP_TEARDOWN_MANDATORY_MASK \
	(NNP_TEARDOWN_RESTORE_ANCHORS | NNP_TEARDOWN_DRAIN_MICROTHREAD | \
	 NNP_TEARDOWN_SCRUB_IDLE_VERIFY)

struct nnp_teardown_spec {
	uint32_t required_steps_mask;
	uint32_t drain_wait_us;
	uint32_t max_drain_poll_us;
	uint32_t reserved32;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_teardown_spec) == 16,
		  "nnp_teardown_spec MUST be 16 bytes");

/* 4. [prefix-]nnp.bin Base Firmware & NNP_BASE_MANIFEST ("NNBM") */
#define NNP_BASE_MANIFEST_MAGIC      0x4d424e4eU /* "NNBM" LE */
#define NNP_BASE_ABI_MAJOR_V1        1U
#define NNP_BASE_ABI_MINOR_V0        0U

#define NNP_LEG_SPA_TAG_DUP              0xccccccccU
#define NNP_LEG_SPA_TAG_PORT_FLOW        0xbbbbbbbbU
#define NNP_LEG_SPA_TAG_PKT_TYPE         0xbdbdbdbdU
#define NNP_LEG_SPA_TAG_SKIP             0xddddddddU
#define NNP_LEG_SPA_TAG_VERSION          0xaaaaaaaaU

#define NNP_ANCHOR_FLAG_ALLOW_JMP    (1U << 0)
#define NNP_ANCHOR_FLAG_ALLOW_CALL   (1U << 1)
#define NNP_ANCHOR_FLAG_SE_WIN_LIVE  (1U << 2)
#define NNP_ANCHOR_FLAG_ALLOW_CHAIN  (1U << 3)

#define NNP_SDT_OWNER_BASE_EXCLUSIVE 0U
#define NNP_SDT_OWNER_SHARED_LOCKED  1U

struct nnp_base_hook_anchor {
	uint16_t anchor_id;
	uint16_t anchor_pc;
	uint16_t default_resume_pc;
	uint16_t flags;
	uint64_t default_word;
	uint32_t guaranteed_live_in;
	uint32_t clobber_safe_mask;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_base_hook_anchor) == 24,
		  "nnp_base_hook_anchor MUST be 24 bytes");

struct nnp_base_sdt_decl {
	uint8_t  sdt_no;
	uint8_t  storage_type;
	uint8_t  key_bytes;
	uint8_t  row_bytes;
	uint32_t base_blk_or_buckets;
	uint32_t depth_entries;
	uint32_t owner_policy;
	uint64_t c11_abi_hash64;
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_base_sdt_decl) == 24,
		  "nnp_base_sdt_decl MUST be 24 bytes");

struct nnp_base_manifest_hdr {
	uint32_t magic;
	uint16_t base_abi_major;
	uint16_t base_abi_minor;
	uint16_t chip_id;
	uint16_t max_pc;
	uint16_t base_zone_start_pc;
	uint16_t base_zone_end_pc;
	uint16_t offload_pool_start;
	uint16_t offload_pool_end;
	uint16_t adapter_zone_start;
	uint16_t tail80_zone_start;
	uint16_t base_sdt_count;
	uint16_t anchor_count;
	uint32_t base_wcet_cycles;
	uint64_t builtin_caps_mask;
	uint32_t manifest_byte_len;
	uint32_t iram_crc32;
	uint32_t manifest_crc32;
	uint32_t reserved32;
	char     profile_prefix[24];
};
NNP_LEG_STATIC_ASSERT(sizeof(struct nnp_base_manifest_hdr) == 80,
		  "nnp_base_manifest_hdr MUST be exactly 80 bytes (0x50)");

/* Parsed zero-copy view of a validated .nnp container (stack < 256B!) */
struct nnp_parsed_pkg_view {
	struct ppu_pkg_header hdr;
	const uint8_t *code_tlv_body;
	uint32_t code_tlv_len;
	const uint8_t *bind_tlv_body;
	uint32_t bind_tlv_len;
	const uint8_t *slots_tlv_body;
	uint32_t slots_tlv_len;
	const uint8_t *sdt_tlv_body;
	uint32_t sdt_tlv_len;
	struct nnp_teardown_spec teardown;
};

/* Parsed zero-copy view of a validated [prefix-]nnp.bin image */
struct nnp_parsed_base_view {
	struct nnp_base_manifest_hdr manifest;
	const uint8_t *iram_le_bytes; /* max_pc * 8 */
	const uint8_t *spa_bytes;
	size_t spa_byte_len;
	const uint8_t *sdts_raw;      /* base_sdt_count * 24 */
	const uint8_t *anchors_raw;   /* anchor_count * 24 */
};

struct nnp_sha256_ctx {
	uint32_t state[8];
	uint64_t bitcount;
	uint8_t  buf[64];
};

uint32_t nnp_leg_crc32_ieee(const uint8_t *data, size_t len);
uint32_t nnp_leg_crc32_be59_words(const uint64_t *words, size_t count);
void nnp_sha256_compute(const uint8_t *data, size_t len, uint8_t out_digest[32]);
void nnp_leg_synthesize_tail80(uint64_t out_tail[NNP_LEG_TAIL80_SLOTS]);

int nnp_check_caps_collision(uint64_t active_caps_mask,
			     uint64_t base_builtin_caps_mask,
			     uint64_t mod_requires_caps_mask,
			     uint64_t mod_conflicts_caps_mask);

int nnp_verify_insn_word(uint64_t word);
int nnp_verify_insn_word_chip(uint64_t word, uint16_t chip_id);
int nnp_verify_sdt_storage(uint8_t storage_type, uint8_t key_bytes,
			   uint8_t row_bytes, uint32_t depth_or_buckets);

int nnp_verify_pkg_header(const uint8_t *buf, size_t file_len,
			  uint16_t expected_chip_id,
			  struct ppu_pkg_header *out_hdr);

int nnp_parse_and_verify_pkg(const uint8_t *buf, size_t file_len,
			     uint16_t expected_chip_id,
			     struct nnp_parsed_pkg_view *out_view);

int nnp_parse_and_verify_base_image(const uint8_t *buf, size_t file_len,
				    uint16_t expected_chip_id,
				    struct nnp_parsed_base_view *out_base);

#ifdef __cplusplus
}
#endif

#endif /* NNP_FORMAT_H */
