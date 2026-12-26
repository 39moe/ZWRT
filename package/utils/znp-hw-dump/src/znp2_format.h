/* SPDX-License-Identifier: GPL-2.0-only */
/* ZNP (ZTE NPU Programmable Microcode Offload) v2 Modular PPU Plugin Container Wire Format
 * (Pure C11, Kernel & Userspace Portable, 100% Backward-Compatible with Wave-1..3 `.znp2` Binaries)
 */
#ifndef ZNP2_FORMAT_H
#define ZNP2_FORMAT_H

#include <stdint.h>
#include <stddef.h>

#define ZNP2_MAGIC                  0x32504e5aU /* "ZNP2" LE */
#define ZNP2_VERSION                2U
#define ZNP2_FLAG_DUAL_CHIP         (1U << 0)
#define ZNP2_FLAG_Z3_PROVEN         (1U << 1)
#define ZNP2_FLAG_EXT_TRAILER       (1U << 2)   /* FG-80: `header.reserved` holds `ext_trailer_byte_len` */
#define ZNP2_FLAG_CHAINED_HOOK      (1U << 3)   /* FG-82: Allows chained sub-hooks into active >=5272 sections */

#define ZNP2_CHIP_133               (1U << 0)
#define ZNP2_CHIP_132               (1U << 1)
#define ZNP2_CHIP_BOTH              (ZNP2_CHIP_133 | ZNP2_CHIP_132)

#define ZNP2_PPU_VALID_59BIT_MASK   0x07ffffffffffffffULL
#define ZNP2_PPU_INST_IDLE          0x0018000000000040ULL
#define ZNP2_OEM_FIRST_PC           5272U

/* Hook `entry_mode` encodings */
#define ZNP2_ENTRY_JMP              0U
#define ZNP2_ENTRY_CALL             1U
#define ZNP2_ENTRY_INLINE1          2U
#define ZNP2_ENTRY_CBR_DISP         3U
#define ZNP2_ENTRY_OEM_REWIRE       4U /* FG-79: Verified Zone-B -> Zone-B internal `0x0108 BR` rewire (e.g. PC 606) */

/* Board hardware feature bitmask for conditional section/hook/patch/SPA/capability activation */
#define ZNP2_HW_MULTI_PORT          (1U << 0)
#define ZNP2_HW_HAS_PON             (1U << 1)
#define ZNP2_HW_HAS_USB             (1U << 2)
#define ZNP2_HW_HAS_WOE_MTK         (1U << 3)
#define ZNP2_HW_HAS_WOE_QCA         (1U << 4)
#define ZNP2_HW_ZX201               (1U << 5)
#define ZNP2_HW_FTTR                (1U << 6)
#define ZNP2_HW_VLAN_OFFLOAD        (1U << 7)

/* Extended Trailer TLV types (each TLV starts with 4-byte `{ uint16_t tlv_type; uint16_t record_count; }`) */
#define ZNP2_TLV_COND_GATES         1U
#define ZNP2_TLV_RUNTIME_PATCHES    2U
#define ZNP2_TLV_SPA_ENTRIES        3U
#define ZNP2_TLV_HOST_CAPS          4U

/* Runtime microcode patch kinds (`ZNP2_TLV_RUNTIME_PATCHES`) */
#define ZNP2_PATCH_RSS_MAP_BIT27    1U /* `param_a = port (0..1)`, `param_b = bucket (0..7)` -> `BIT_ULL(27)` */
#define ZNP2_PATCH_PRIMARY_HW_PORT  2U /* `param_a = lsb (25)`, `param_b = width (6)` -> `(primary_hw_port & mask) << lsb` */
#define ZNP2_PATCH_CONST_WORD64     3U /* Replace instruction at `target_pc` with `imm_word64` when hw gate matches */

/* SPA entry descriptor kinds (`ZNP2_TLV_SPA_ENTRIES`) */
#define ZNP2_SPA_PKT_TYPE           1U /* `mem_id = 64`, `addr = entry_idx < 512`: `template_val | (remapped_pc & 0x3fff)` */
#define ZNP2_SPA_PRIMARY_COMP_FLOW0 2U /* `mem_id = (primary_hw_port == 5) ? 10 : 12`, `addr = 0`: `template_val | ((remapped_pc & 0x3fff) << 1) | 1` */
#define ZNP2_SPA_PORT_FLOW0         3U /* `mem_id = entry_idx < 64 (not 62)`, `addr = 0`: `(old & ~clear_mask) | ((remapped_pc & 0x3fff) << 1) | 1` */

/* Host `eth->*` acceleration capability flags synchronized atomically on ZNP load/unload */
#define ZNP2_CAP_VID_KEY_V4         (1U << 0)
#define ZNP2_CAP_VID_KEY_V6         (1U << 1)
#define ZNP2_CAP_RX_HASH            (1U << 2)
#define ZNP2_CAP_RX_HASH_IPV6       (1U << 3)
#define ZNP2_CAP_RX_HASH_ESP        (1U << 4)
#define ZNP2_CAP_TNL_RSS            (1U << 5)
#define ZNP2_CAP_TNL_4IN6           (1U << 6)
#define ZNP2_CAP_SQM_EXT_LOADED     (1U << 7)
#define ZNP2_CAP_WIFI_D15_LOADED    (1U << 8)
#define ZNP2_CAP_WIFI_D16_LOADED    (1U << 9)
#define ZNP2_CAP_WIFI_D17_LOADED    (1U << 10)
#define ZNP2_CAP_WIFI_D18_LOADED    (1U << 11)
#define ZNP2_CAP_USB_D22_LOADED     (1U << 12)
#define ZNP2_CAP_L2BR_EXT_ACTIVE    (1U << 13)
#define ZNP2_CAP_L2BR_D13U_ACTIVE   (1U << 14)
#define ZNP2_CAP_L2BR_D21_ACTIVE    (1U << 15)
#define ZNP2_CAP_TUN_EXT_ACTIVE     (1U << 16)
#define ZNP2_CAP_MESH_LOADED        (1U << 17)
#define ZNP2_CAP_FTTR_ACTIVE        (1U << 18)

#define ZNP2_ERR_OK                  0
#define ZNP2_ERR_INVAL              (-22)  /* -EINVAL */
#define ZNP2_ERR_IO                 (-5)   /* -EIO (BIT(12) readback mismatch) */
#define ZNP2_ERR_STALE              (-116) /* -ESTALE (OEM anchor or CRC mismatch) */
#define ZNP2_ERR_BUSY               (-16)  /* -EBUSY (slot, hook, or pinned parent busy) */
#define ZNP2_ERR_NOSPC              (-28)  /* -ENOSPC (overlay registry full) */

struct znp2_header {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t expected_rom_crc32;
    uint16_t section_count;
    uint16_t hook_count;
    uint32_t payload_word_count;
    uint32_t body_byte_len;
    uint32_t body_crc32;
    uint32_t reserved; /* `ext_trailer_byte_len` when `ZNP2_FLAG_EXT_TRAILER` is set; 0 otherwise */
};

struct znp2_section_desc {
    uint16_t section_id;
    uint8_t  chip_mask;
    uint8_t  zone_id;
    uint16_t slot_pc;
    uint16_t word_count;
    uint32_t preserved_spr_mask;
    uint32_t live_out_spr_mask;
    uint32_t word_offset;
    uint32_t name_hash32;
};

struct znp2_hook_desc {
    uint16_t hook_id;
    uint16_t section_id;
    uint16_t hook_pc;
    uint8_t  entry_mode;
    uint8_t  chip_mask;
    uint64_t expected_oem_word;
    uint64_t armed_word_133;
    uint64_t armed_word_132;
};

struct znp2_tlv_header {
    uint16_t tlv_type;
    uint16_t record_count;
};

struct znp2_cond_gate_desc {
    uint8_t  target_kind; /* 0 = section index, 1 = hook index */
    uint8_t  req_hw_mask;
    uint8_t  forbid_hw_mask;
    uint8_t  chip_mask;
    uint16_t target_idx;
    uint16_t reserved;
};

struct znp2_patch_desc {
    uint16_t target_pc;
    uint8_t  patch_kind;
    uint8_t  chip_mask;
    uint8_t  param_a;
    uint8_t  param_b;
    uint8_t  req_hw_mask;
    uint8_t  forbid_hw_mask;
    uint64_t imm_word64;
};

struct znp2_spa_desc {
    uint8_t  spa_kind;
    uint8_t  chip_mask;
    uint8_t  req_hw_mask;
    uint8_t  forbid_hw_mask;
    uint16_t entry_idx;
    uint16_t start_pc;
    uint32_t template_val;
    uint32_t clear_mask;
};

struct znp2_host_cap_desc {
    uint8_t  chip_mask;
    uint8_t  req_hw_mask;
    uint8_t  forbid_hw_mask;
    uint8_t  reserved;
    uint32_t cap_flags;
};

_Static_assert(sizeof(struct znp2_header) == 32U, "znp2_header must be 32 bytes");
_Static_assert(sizeof(struct znp2_section_desc) == 24U, "znp2_section_desc must be 24 bytes");
_Static_assert(sizeof(struct znp2_hook_desc) == 32U, "znp2_hook_desc must be 32 bytes");
_Static_assert(sizeof(struct znp2_tlv_header) == 4U, "znp2_tlv_header must be 4 bytes");
_Static_assert(sizeof(struct znp2_cond_gate_desc) == 8U, "znp2_cond_gate_desc must be 8 bytes");
_Static_assert(sizeof(struct znp2_patch_desc) == 16U, "znp2_patch_desc must be 16 bytes");
_Static_assert(sizeof(struct znp2_spa_desc) == 16U, "znp2_spa_desc must be 16 bytes");
_Static_assert(sizeof(struct znp2_host_cap_desc) == 8U, "znp2_host_cap_desc must be 8 bytes");

#endif /* ZNP2_FORMAT_H */
