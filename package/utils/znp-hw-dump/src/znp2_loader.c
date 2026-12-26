/* SPDX-License-Identifier: GPL-2.0-only */
/* ZNP (`npu-oem`) Atomic Plugin Loader, 64-Section/64-Hook Multi-Overlay Registry,
 * Extended Trailer (Conditional Board Gates, Runtime Patch Table, SPA Descriptors, Host Caps),
 * FG-34/FG-79 Per-Chip Hook Validator, FG-46 <512B Zero-Alloc Byte-Cursor Engine,
 * FG-49 SSH-Isolated lan4 Sandbox, FG-76 Zero-Write Pre-Checks, FG-82 Chained Sub-Hook Pinning,
 * and FG-83 Runtime Hook Coordination (Pure C11, Zero libm)
 */
#include "znp2_loader.h"
#include <string.h>

static uint16_t znp2_get_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8U));
}

static uint32_t znp2_get_le32(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8U)
         | ((uint32_t)p[2] << 16U)
         | ((uint32_t)p[3] << 24U);
}

static uint64_t znp2_get_le64(const uint8_t *p)
{
    return (uint64_t)znp2_get_le32(p) | ((uint64_t)znp2_get_le32(p + 4) << 32U);
}

uint32_t znp2_crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (unsigned int b = 0; b < 8U; ++b) {
            if (crc & 1U)
                crc = (crc >> 1U) ^ 0xedb88320U;
            else
                crc >>= 1U;
        }
    }
    return ~crc;
}

static void znp2_read_sec_at(const uint8_t *pkg_bytes,
                             uint16_t idx,
                             struct znp2_section_desc *s)
{
    size_t pos = 32U + (size_t)idx * 24U;
    s->section_id = znp2_get_le16(pkg_bytes + pos + 0);
    s->chip_mask = pkg_bytes[pos + 2];
    s->zone_id = pkg_bytes[pos + 3];
    s->slot_pc = znp2_get_le16(pkg_bytes + pos + 4);
    s->word_count = znp2_get_le16(pkg_bytes + pos + 6);
    s->preserved_spr_mask = znp2_get_le32(pkg_bytes + pos + 8);
    s->live_out_spr_mask = znp2_get_le32(pkg_bytes + pos + 12);
    s->word_offset = znp2_get_le32(pkg_bytes + pos + 16);
    s->name_hash32 = znp2_get_le32(pkg_bytes + pos + 20);
}

static void znp2_read_hook_at(const uint8_t *pkg_bytes,
                              uint16_t sec_cnt,
                              uint16_t idx,
                              struct znp2_hook_desc *h)
{
    size_t pos = 32U + (size_t)sec_cnt * 24U + (size_t)idx * 32U;
    h->hook_id = znp2_get_le16(pkg_bytes + pos + 0);
    h->section_id = znp2_get_le16(pkg_bytes + pos + 2);
    h->hook_pc = znp2_get_le16(pkg_bytes + pos + 4);
    h->entry_mode = pkg_bytes[pos + 6];
    h->chip_mask = pkg_bytes[pos + 7];
    h->expected_oem_word = znp2_get_le64(pkg_bytes + pos + 8);
    h->armed_word_133 = znp2_get_le64(pkg_bytes + pos + 16);
    h->armed_word_132 = znp2_get_le64(pkg_bytes + pos + 24);
}

static void znp2_read_cond_gate_at(const uint8_t *pkg_bytes,
                                   size_t gates_off,
                                   uint16_t idx,
                                   struct znp2_cond_gate_desc *g)
{
    size_t pos = gates_off + (size_t)idx * 8U;
    g->target_kind = pkg_bytes[pos + 0];
    g->req_hw_mask = pkg_bytes[pos + 1];
    g->forbid_hw_mask = pkg_bytes[pos + 2];
    g->chip_mask = pkg_bytes[pos + 3];
    g->target_idx = znp2_get_le16(pkg_bytes + pos + 4);
    g->reserved = znp2_get_le16(pkg_bytes + pos + 6);
}

static void znp2_read_patch_at(const uint8_t *pkg_bytes,
                               size_t patches_off,
                               uint16_t idx,
                               struct znp2_patch_desc *p)
{
    size_t pos = patches_off + (size_t)idx * 16U;
    p->target_pc = znp2_get_le16(pkg_bytes + pos + 0);
    p->patch_kind = pkg_bytes[pos + 2];
    p->chip_mask = pkg_bytes[pos + 3];
    p->param_a = pkg_bytes[pos + 4];
    p->param_b = pkg_bytes[pos + 5];
    p->req_hw_mask = pkg_bytes[pos + 6];
    p->forbid_hw_mask = pkg_bytes[pos + 7];
    p->imm_word64 = znp2_get_le64(pkg_bytes + pos + 8);
}

static void znp2_read_spa_at(const uint8_t *pkg_bytes,
                             size_t spa_off,
                             uint16_t idx,
                             struct znp2_spa_desc *s)
{
    size_t pos = spa_off + (size_t)idx * 16U;
    s->spa_kind = pkg_bytes[pos + 0];
    s->chip_mask = pkg_bytes[pos + 1];
    s->req_hw_mask = pkg_bytes[pos + 2];
    s->forbid_hw_mask = pkg_bytes[pos + 3];
    s->entry_idx = znp2_get_le16(pkg_bytes + pos + 4);
    s->start_pc = znp2_get_le16(pkg_bytes + pos + 6);
    s->template_val = znp2_get_le32(pkg_bytes + pos + 8);
    s->clear_mask = znp2_get_le32(pkg_bytes + pos + 12);
}

static void znp2_read_host_cap_at(const uint8_t *pkg_bytes,
                                  size_t caps_off,
                                  uint16_t idx,
                                  struct znp2_host_cap_desc *c)
{
    size_t pos = caps_off + (size_t)idx * 8U;
    c->chip_mask = pkg_bytes[pos + 0];
    c->req_hw_mask = pkg_bytes[pos + 1];
    c->forbid_hw_mask = pkg_bytes[pos + 2];
    c->reserved = pkg_bytes[pos + 3];
    c->cap_flags = znp2_get_le32(pkg_bytes + pos + 4);
}

static int znp2_is_inline1_forbidden_cf(uint64_t w)
{
    uint16_t op16 = (uint16_t)((w >> 48U) & 0xffffULL);
    if (w == ZNP2_PPU_INST_IDLE)
        return 1;
    if ((w >> 47U) == 0x0210ULL) /* 0x0108 / 0x0109 BR */
        return 1;
    if (op16 == 0x0110U) /* CALL */
        return 1;
    if ((op16 >= 0x0280U && op16 <= 0x02ffU) || (op16 >= 0x0680U && op16 <= 0x06bfU))
        return 1;
    if (op16 == 0x0508U || op16 == 0x0510U || op16 == 0x0080U)
        return 1;
    return 0;
}

/* FG-46 + FG-80: Compact 64-byte metadata cursor (< 512 B stack frame!) */
struct znp2_pkg_meta {
    uint32_t rom_crc;
    uint32_t word_cnt;
    uint16_t flags;
    uint16_t sec_cnt;
    uint16_t hook_cnt;
    uint16_t gate_cnt;
    uint16_t patch_cnt;
    uint16_t spa_cnt;
    uint16_t cap_cnt;
    size_t payload_byte_off;
    size_t gates_byte_off;
    size_t patches_byte_off;
    size_t spa_byte_off;
    size_t caps_byte_off;
};

static void znp2_lookup_gate(const uint8_t *pkg_bytes,
                             const struct znp2_pkg_meta *meta,
                             uint8_t target_kind,
                             uint16_t target_idx,
                             uint8_t *out_req,
                             uint8_t *out_forbid)
{
    uint8_t req = 0U, forbid = 0U;
    for (uint16_t g = 0; g < meta->gate_cnt; ++g) {
        struct znp2_cond_gate_desc gd;
        znp2_read_cond_gate_at(pkg_bytes, meta->gates_byte_off, g, &gd);
        if (gd.target_kind == target_kind && gd.target_idx == target_idx) {
            req |= gd.req_hw_mask;
            forbid |= gd.forbid_hw_mask;
        }
    }
    *out_req = req;
    *out_forbid = forbid;
}

static int znp2_hw_gate_matches(uint8_t board_hw_mask, uint8_t req, uint8_t forbid)
{
    if ((board_hw_mask & req) != req)
        return 0;
    if ((board_hw_mask & forbid) != 0U)
        return 0;
    return 1;
}

static int znp2_gates_mutually_exclusive(uint8_t req_a,
                                         uint8_t forbid_a,
                                         uint8_t req_b,
                                         uint8_t forbid_b)
{
    return (((req_a & forbid_b) != 0U) || ((req_b & forbid_a) != 0U)) ? 1 : 0;
}

static int znp2_pc_in_non_idle_section_raw(const uint8_t *pkg_bytes,
                                           uint16_t sec_cnt,
                                           size_t payload_off,
                                           uint32_t word_cnt,
                                           uint8_t chip_bit,
                                           uint16_t target_pc)
{
    uint32_t tpc = (uint32_t)target_pc;
    for (uint16_t i = 0; i < sec_cnt; ++i) {
        struct znp2_section_desc s;
        uint32_t s0, s1, idx;
        uint64_t w;
        znp2_read_sec_at(pkg_bytes, i, &s);
        if ((s.chip_mask & chip_bit) == 0U)
            continue;
        s0 = (uint32_t)s.slot_pc;
        s1 = s0 + (uint32_t)s.word_count;
        if (tpc >= s0 && tpc < s1) {
            idx = s.word_offset + (tpc - s0);
            if (idx >= word_cnt)
                return 0;
            w = znp2_get_le64(pkg_bytes + payload_off + (size_t)idx * 8U);
            if ((w & ZNP2_PPU_VALID_59BIT_MASK) != ZNP2_PPU_INST_IDLE)
                return 1;
        }
    }
    return 0;
}

static int znp2_pc_in_any_section_raw(const uint8_t *pkg_bytes,
                                      uint16_t sec_cnt,
                                      uint8_t chip_bit,
                                      uint16_t target_pc)
{
    uint32_t tpc = (uint32_t)target_pc;
    for (uint16_t i = 0; i < sec_cnt; ++i) {
        struct znp2_section_desc s;
        uint32_t s0, s1;
        znp2_read_sec_at(pkg_bytes, i, &s);
        if ((s.chip_mask & chip_bit) == 0U)
            continue;
        s0 = (uint32_t)s.slot_pc;
        s1 = s0 + (uint32_t)s.word_count;
        if (tpc >= s0 && tpc < s1)
            return 1;
    }
    return 0;
}

/* Full structural + FG-27 CRC32 + FG-33 Disjointness (XOR-gate aware) + FG-34/FG-79/FG-80/FG-82 Validator */
static int znp2_validate_meta(const uint8_t *pkg_bytes,
                              size_t pkg_len,
                              struct znp2_pkg_meta *out)
{
    uint32_t magic, word_cnt, body_len, body_crc, ext_len;
    uint16_t ver, flags, sec_cnt, hook_cnt;
    size_t base_body_len, payload_off;

    if (!pkg_bytes || !out || pkg_len < 32U)
        return ZNP2_ERR_INVAL;

    memset(out, 0, sizeof(*out));
    magic = znp2_get_le32(pkg_bytes + 0);
    ver = znp2_get_le16(pkg_bytes + 4);
    flags = znp2_get_le16(pkg_bytes + 6);
    out->rom_crc = znp2_get_le32(pkg_bytes + 8);
    sec_cnt = znp2_get_le16(pkg_bytes + 12);
    hook_cnt = znp2_get_le16(pkg_bytes + 14);
    word_cnt = znp2_get_le32(pkg_bytes + 16);
    body_len = znp2_get_le32(pkg_bytes + 20);
    body_crc = znp2_get_le32(pkg_bytes + 24);
    ext_len = znp2_get_le32(pkg_bytes + 28);

    if (magic != ZNP2_MAGIC || ver != ZNP2_VERSION)
        return ZNP2_ERR_INVAL;
    if (sec_cnt > ZNP2_MAX_SECTIONS_PER_PKG || hook_cnt > ZNP2_MAX_HOOKS_PER_PKG)
        return ZNP2_ERR_INVAL;

    base_body_len = (size_t)sec_cnt * 24U + (size_t)hook_cnt * 32U + (size_t)word_cnt * 8U;
    if ((flags & ZNP2_FLAG_EXT_TRAILER) == 0U) {
        if (ext_len != 0U || base_body_len != (size_t)body_len)
            return ZNP2_ERR_INVAL;
    } else {
        if (ext_len == 0U || (ext_len & 3U) != 0U || ext_len > 4096U)
            return ZNP2_ERR_INVAL;
        if (base_body_len + (size_t)ext_len != (size_t)body_len)
            return ZNP2_ERR_INVAL;
    }
    if (32U + (size_t)body_len != pkg_len)
        return ZNP2_ERR_INVAL;

    /* FG-27: Full-container IEEE CRC32 over [0..pkg_len) treating bytes [24..28) as zero */
    {
        uint32_t crc = 0xffffffffU;
        for (size_t i = 0; i < pkg_len; ++i) {
            uint8_t b = (i >= 24U && i < 28U) ? 0U : pkg_bytes[i];
            crc ^= (uint32_t)b;
            for (unsigned int bit = 0; bit < 8U; ++bit) {
                if (crc & 1U)
                    crc = (crc >> 1U) ^ 0xedb88320U;
                else
                    crc >>= 1U;
            }
        }
        if ((~crc) != body_crc)
            return ZNP2_ERR_INVAL;
    }

    payload_off = 32U + (size_t)sec_cnt * 24U + (size_t)hook_cnt * 32U;
    out->flags = flags;
    out->payload_byte_off = payload_off;
    out->sec_cnt = sec_cnt;
    out->hook_cnt = hook_cnt;
    out->word_cnt = word_cnt;

    /* Parse & bound-check Extended Trailer TLVs if present */
    if ((flags & ZNP2_FLAG_EXT_TRAILER) != 0U) {
        size_t tlv_pos = 32U + base_body_len;
        size_t tlv_end = tlv_pos + (size_t)ext_len;
        uint8_t seen_tlvs = 0U;

        while (tlv_pos < tlv_end) {
            uint16_t ttype, rcnt;
            size_t rbytes;
            if (tlv_pos + 4U > tlv_end)
                return ZNP2_ERR_INVAL;
            ttype = znp2_get_le16(pkg_bytes + tlv_pos + 0);
            rcnt = znp2_get_le16(pkg_bytes + tlv_pos + 2);
            tlv_pos += 4U;

            if (ttype < 1U || ttype > 4U || rcnt == 0U ||
                (seen_tlvs & (uint8_t)(1U << ttype)) != 0U)
                return ZNP2_ERR_INVAL;
            seen_tlvs |= (uint8_t)(1U << ttype);

            if (ttype == ZNP2_TLV_COND_GATES) {
                if (rcnt > 128U)
                    return ZNP2_ERR_INVAL;
                rbytes = (size_t)rcnt * 8U;
                if (tlv_pos + rbytes > tlv_end)
                    return ZNP2_ERR_INVAL;
                out->gates_byte_off = tlv_pos;
                out->gate_cnt = rcnt;
            } else if (ttype == ZNP2_TLV_RUNTIME_PATCHES) {
                if (rcnt > ZNP2_MAX_PATCHES_PER_PKG)
                    return ZNP2_ERR_INVAL;
                rbytes = (size_t)rcnt * 16U;
                if (tlv_pos + rbytes > tlv_end)
                    return ZNP2_ERR_INVAL;
                out->patches_byte_off = tlv_pos;
                out->patch_cnt = rcnt;
            } else if (ttype == ZNP2_TLV_SPA_ENTRIES) {
                if (rcnt > ZNP2_MAX_SPA_ENTRIES_PER_PKG)
                    return ZNP2_ERR_INVAL;
                rbytes = (size_t)rcnt * 16U;
                if (tlv_pos + rbytes > tlv_end)
                    return ZNP2_ERR_INVAL;
                out->spa_byte_off = tlv_pos;
                out->spa_cnt = rcnt;
            } else {
                if (rcnt > 16U)
                    return ZNP2_ERR_INVAL;
                rbytes = (size_t)rcnt * 8U;
                if (tlv_pos + rbytes > tlv_end)
                    return ZNP2_ERR_INVAL;
                out->caps_byte_off = tlv_pos;
                out->cap_cnt = rcnt;
            }
            tlv_pos += rbytes;
        }
    }

    for (uint16_t i = 0; i < sec_cnt; ++i) {
        struct znp2_section_desc s;
        znp2_read_sec_at(pkg_bytes, i, &s);

        if ((s.chip_mask & ZNP2_CHIP_BOTH) == 0U || (s.chip_mask & (uint8_t)~ZNP2_CHIP_BOTH) != 0U)
            return ZNP2_ERR_INVAL;
        if ((s.slot_pc & 3U) != 0U || s.word_count == 0U || (s.word_count & 3U) != 0U)
            return ZNP2_ERR_INVAL;
        if ((uint64_t)s.word_offset + (uint64_t)s.word_count > (uint64_t)word_cnt)
            return ZNP2_ERR_INVAL;
        if (s.slot_pc < ZNP2_OEM_FIRST_PC)
            return ZNP2_ERR_INVAL;
        if ((s.chip_mask & ZNP2_CHIP_133) != 0U &&
            ((uint32_t)s.slot_pc + (uint32_t)s.word_count > 12208U))
            return ZNP2_ERR_INVAL;
        if ((s.chip_mask & ZNP2_CHIP_132) != 0U) {
            uint32_t s0 = (uint32_t)s.slot_pc;
            uint32_t s1 = s0 + (uint32_t)s.word_count;
            if (s1 > 16304U)
                return ZNP2_ERR_INVAL;
            /* FG-59: Protect ZX279132 cold-boot SE translation trampolines [9016, 9028) */
            if (s0 < 9028U && 9016U < s1)
                return ZNP2_ERR_BUSY;
        }
    }

    for (uint16_t i = 0; i < hook_cnt; ++i) {
        struct znp2_hook_desc h;
        znp2_read_hook_at(pkg_bytes, sec_cnt, i, &h);

        if ((h.chip_mask & ZNP2_CHIP_BOTH) == 0U || (h.chip_mask & (uint8_t)~ZNP2_CHIP_BOTH) != 0U)
            return ZNP2_ERR_INVAL;
        if ((flags & ZNP2_FLAG_CHAINED_HOOK) == 0U) {
            if (h.hook_pc >= ZNP2_OEM_FIRST_PC)
                return ZNP2_ERR_INVAL;
        } else {
            uint16_t max_hpc = ((h.chip_mask & ZNP2_CHIP_133) != 0U) ? 12208U : 16304U;
            if (h.hook_pc >= max_hpc || h.expected_oem_word == ZNP2_PPU_INST_IDLE)
                return ZNP2_ERR_INVAL;
            if (((h.chip_mask & ZNP2_CHIP_133) != 0U &&
                 znp2_pc_in_any_section_raw(pkg_bytes, sec_cnt, ZNP2_CHIP_133, h.hook_pc)) ||
                ((h.chip_mask & ZNP2_CHIP_132) != 0U &&
                 znp2_pc_in_any_section_raw(pkg_bytes, sec_cnt, ZNP2_CHIP_132, h.hook_pc)))
                return ZNP2_ERR_BUSY;
        }
        if (((h.expected_oem_word | h.armed_word_133 | h.armed_word_132) & ~ZNP2_PPU_VALID_59BIT_MASK) != 0ULL)
            return ZNP2_ERR_INVAL;
    }

    for (uint32_t wi = 0; wi < word_cnt; ++wi) {
        uint64_t w = znp2_get_le64(pkg_bytes + payload_off + (size_t)wi * 8U);
        if ((w & ~ZNP2_PPU_VALID_59BIT_MASK) != 0ULL)
            return ZNP2_ERR_INVAL;
    }

    /* Validate Extended Trailer descriptors */
    for (uint16_t g = 0; g < out->gate_cnt; ++g) {
        struct znp2_cond_gate_desc gd;
        znp2_read_cond_gate_at(pkg_bytes, out->gates_byte_off, g, &gd);
        if (gd.target_kind > 1U || (gd.req_hw_mask & gd.forbid_hw_mask) != 0U)
            return ZNP2_ERR_INVAL;
        if (gd.target_kind == 0U && gd.target_idx >= sec_cnt)
            return ZNP2_ERR_INVAL;
        if (gd.target_kind == 1U && gd.target_idx >= hook_cnt)
            return ZNP2_ERR_INVAL;
    }

    for (uint16_t pi = 0; pi < out->patch_cnt; ++pi) {
        struct znp2_patch_desc pd;
        znp2_read_patch_at(pkg_bytes, out->patches_byte_off, pi, &pd);
        if ((pd.chip_mask & ZNP2_CHIP_BOTH) == 0U || (pd.chip_mask & (uint8_t)~ZNP2_CHIP_BOTH) != 0U)
            return ZNP2_ERR_INVAL;
        if ((pd.req_hw_mask & pd.forbid_hw_mask) != 0U)
            return ZNP2_ERR_INVAL;
        if ((pd.imm_word64 & ~ZNP2_PPU_VALID_59BIT_MASK) != 0ULL)
            return ZNP2_ERR_INVAL;
        if (pd.patch_kind == ZNP2_PATCH_RSS_MAP_BIT27) {
            if (pd.param_a >= 2U || pd.param_b >= 8U)
                return ZNP2_ERR_INVAL;
        } else if (pd.patch_kind == ZNP2_PATCH_PRIMARY_HW_PORT) {
            if (pd.param_b == 0U || pd.param_b > 16U || (uint32_t)pd.param_a + pd.param_b > 59U)
                return ZNP2_ERR_INVAL;
        } else if (pd.patch_kind != ZNP2_PATCH_CONST_WORD64) {
            return ZNP2_ERR_INVAL;
        }
        for (unsigned int ci = 0; ci < 2U; ++ci) {
            uint8_t cbit = (ci == 0U) ? ZNP2_CHIP_133 : ZNP2_CHIP_132;
            if ((pd.chip_mask & cbit) != 0U &&
                !znp2_pc_in_any_section_raw(pkg_bytes, sec_cnt, cbit, pd.target_pc))
                return ZNP2_ERR_INVAL;
        }
    }

    for (uint16_t si = 0; si < out->spa_cnt; ++si) {
        struct znp2_spa_desc sd;
        znp2_read_spa_at(pkg_bytes, out->spa_byte_off, si, &sd);
        if ((sd.chip_mask & ZNP2_CHIP_BOTH) == 0U || (sd.chip_mask & (uint8_t)~ZNP2_CHIP_BOTH) != 0U)
            return ZNP2_ERR_INVAL;
        if ((sd.req_hw_mask & sd.forbid_hw_mask) != 0U)
            return ZNP2_ERR_INVAL;
        if (sd.spa_kind == ZNP2_SPA_PKT_TYPE) {
            if (sd.entry_idx >= 512U)
                return ZNP2_ERR_INVAL;
        } else if (sd.spa_kind == ZNP2_SPA_PRIMARY_COMP_FLOW0) {
            if (sd.entry_idx != 0U)
                return ZNP2_ERR_INVAL;
        } else if (sd.spa_kind == ZNP2_SPA_PORT_FLOW0) {
            if (sd.entry_idx >= 64U || sd.entry_idx == 62U)
                return ZNP2_ERR_INVAL;
        } else {
            return ZNP2_ERR_INVAL;
        }
        for (unsigned int ci = 0; ci < 2U; ++ci) {
            uint8_t cbit = (ci == 0U) ? ZNP2_CHIP_133 : ZNP2_CHIP_132;
            if ((sd.chip_mask & cbit) != 0U &&
                !znp2_pc_in_non_idle_section_raw(
                    pkg_bytes, sec_cnt, payload_off, word_cnt, cbit, sd.start_pc))
                return ZNP2_ERR_INVAL;
        }
    }

    for (uint16_t ci = 0; ci < out->cap_cnt; ++ci) {
        struct znp2_host_cap_desc cd;
        znp2_read_host_cap_at(pkg_bytes, out->caps_byte_off, ci, &cd);
        if ((cd.chip_mask & ZNP2_CHIP_BOTH) == 0U || (cd.chip_mask & (uint8_t)~ZNP2_CHIP_BOTH) != 0U)
            return ZNP2_ERR_INVAL;
        if ((cd.req_hw_mask & cd.forbid_hw_mask) != 0U)
            return ZNP2_ERR_INVAL;
    }

    /* FG-33 + FG-80: Pairwise section overlap & duplicate hook_pc on ANY shared chip_mask
     * unless gated by strictly mutually-exclusive board feature masks (e.g. WOE MTK vs QCA)!
     */
    for (uint16_t i = 0; i < sec_cnt; ++i) {
        struct znp2_section_desc sa;
        uint32_t a0, a1;
        uint8_t req_a = 0U, forb_a = 0U;
        znp2_read_sec_at(pkg_bytes, i, &sa);
        znp2_lookup_gate(pkg_bytes, out, 0U, i, &req_a, &forb_a);
        a0 = (uint32_t)sa.slot_pc;
        a1 = a0 + (uint32_t)sa.word_count;
        for (uint16_t j = (uint16_t)(i + 1U); j < sec_cnt; ++j) {
            struct znp2_section_desc sb;
            uint32_t b0, b1;
            uint8_t req_b = 0U, forb_b = 0U;
            znp2_read_sec_at(pkg_bytes, j, &sb);
            if ((sa.chip_mask & sb.chip_mask) == 0U)
                continue;
            b0 = (uint32_t)sb.slot_pc;
            b1 = b0 + (uint32_t)sb.word_count;
            if (a0 < b1 && b0 < a1) {
                znp2_lookup_gate(pkg_bytes, out, 0U, j, &req_b, &forb_b);
                if (!znp2_gates_mutually_exclusive(req_a, forb_a, req_b, forb_b))
                    return ZNP2_ERR_BUSY;
            }
        }
    }

    for (uint16_t i = 0; i < hook_cnt; ++i) {
        struct znp2_hook_desc ha;
        uint8_t req_a = 0U, forb_a = 0U;
        znp2_read_hook_at(pkg_bytes, sec_cnt, i, &ha);
        znp2_lookup_gate(pkg_bytes, out, 1U, i, &req_a, &forb_a);
        for (uint16_t j = (uint16_t)(i + 1U); j < hook_cnt; ++j) {
            struct znp2_hook_desc hb;
            uint8_t req_b = 0U, forb_b = 0U;
            znp2_read_hook_at(pkg_bytes, sec_cnt, j, &hb);
            if ((ha.chip_mask & hb.chip_mask) != 0U && ha.hook_pc == hb.hook_pc) {
                znp2_lookup_gate(pkg_bytes, out, 1U, j, &req_b, &forb_b);
                if (!znp2_gates_mutually_exclusive(req_a, forb_a, req_b, forb_b))
                    return ZNP2_ERR_BUSY;
            }
        }
        /* FG-34 + FG-79: Per-chip armed word opcode, sel=0,inv=0 no_pc guard, & active non-IDLE target check */
        for (unsigned int ci = 0; ci < 2U; ++ci) {
            uint8_t cbit = (ci == 0U) ? ZNP2_CHIP_133 : ZNP2_CHIP_132;
            uint64_t aw = (ci == 0U) ? ha.armed_word_133 : ha.armed_word_132;
            if ((ha.chip_mask & cbit) == 0U)
                continue;
            if (aw == ZNP2_PPU_INST_IDLE)
                return ZNP2_ERR_INVAL;
            if (ha.entry_mode == ZNP2_ENTRY_INLINE1) {
                if (znp2_is_inline1_forbidden_cf(aw))
                    return ZNP2_ERR_INVAL;
            } else if (ha.entry_mode == ZNP2_ENTRY_OEM_REWIRE) {
                /* FG-79: Explicit Zone-B -> Zone-B internal `0x0108 BR` rewire (e.g. PC 606) */
                uint16_t no_pc, yes_pc;
                if ((aw >> 47U) != 0x0210ULL || ha.hook_pc >= ZNP2_OEM_FIRST_PC)
                    return ZNP2_ERR_INVAL;
                no_pc = (uint16_t)((aw >> 31U) & 0xffffULL);
                yes_pc = (uint16_t)((aw >> 15U) & 0xffffULL);
                if (yes_pc >= ZNP2_OEM_FIRST_PC || no_pc >= ZNP2_OEM_FIRST_PC)
                    return ZNP2_ERR_INVAL;
            } else if (ha.entry_mode == ZNP2_ENTRY_JMP || ha.entry_mode == ZNP2_ENTRY_CBR_DISP) {
                uint16_t no_pc, yes_pc, cond15, sel, inv;
                int yes_sec, no_sec, yes_oem, no_oem;
                if ((aw >> 47U) != 0x0210ULL)
                    return ZNP2_ERR_INVAL;
                no_pc = (uint16_t)((aw >> 31U) & 0xffffULL);
                yes_pc = (uint16_t)((aw >> 15U) & 0xffffULL);
                cond15 = (uint16_t)(aw & 0x7fffULL);
                sel = (uint16_t)((cond15 >> 11U) & 0xfU);
                inv = (uint16_t)((cond15 >> 10U) & 0x1U);
                yes_sec = znp2_pc_in_non_idle_section_raw(
                    pkg_bytes, sec_cnt, payload_off, word_cnt, cbit, yes_pc);
                no_sec = znp2_pc_in_non_idle_section_raw(
                    pkg_bytes, sec_cnt, payload_off, word_cnt, cbit, no_pc);
                yes_oem = (yes_pc < ZNP2_OEM_FIRST_PC) ? 1 : 0;
                no_oem = (no_pc < ZNP2_OEM_FIRST_PC) ? 1 : 0;
                /* Chained sub-hook (`hook_pc >= 5272`) may fall through to `hook_pc + 1` in parent slot */
                if ((flags & ZNP2_FLAG_CHAINED_HOOK) != 0U && ha.hook_pc >= ZNP2_OEM_FIRST_PC) {
                    if (no_pc == (uint16_t)(ha.hook_pc + 1U))
                        no_oem = 1;
                }
                if (sel == 0U && inv == 1U) {
                    if (!yes_sec)
                        return ZNP2_ERR_INVAL;
                } else if (sel == 0U && inv == 0U) {
                    if (!no_sec)
                        return ZNP2_ERR_INVAL;
                } else {
                    if (!(yes_sec || yes_oem) || !(no_sec || no_oem) || !(yes_sec || no_sec))
                        return ZNP2_ERR_INVAL;
                }
            } else if (ha.entry_mode == ZNP2_ENTRY_CALL) {
                uint16_t target_pc, cond15, sel, inv;
                if (((aw >> 48U) & 0xffffULL) != 0x0110ULL)
                    return ZNP2_ERR_INVAL;
                target_pc = (uint16_t)((aw >> 15U) & 0xffffULL);
                cond15 = (uint16_t)(aw & 0x7fffULL);
                sel = (uint16_t)((cond15 >> 11U) & 0xfU);
                inv = (uint16_t)((cond15 >> 10U) & 0x1U);
                if (sel == 0U && inv == 0U)
                    return ZNP2_ERR_INVAL;
                if (!znp2_pc_in_non_idle_section_raw(
                        pkg_bytes, sec_cnt, payload_off, word_cnt, cbit, target_pc))
                    return ZNP2_ERR_INVAL;
            } else {
                return ZNP2_ERR_INVAL;
            }
        }
    }
    return ZNP2_ERR_OK;
}

int znp2_validate_package(const uint8_t *pkg_bytes, size_t pkg_len)
{
    struct znp2_pkg_meta meta;
    return znp2_validate_meta(pkg_bytes, pkg_len, &meta);
}

static int znp2_write_and_verify_cluster(const struct znp2_hal_ops *hal,
                                         uint16_t aligned_pc,
                                         const uint64_t words[4])
{
    uint64_t rb[4] = {0, 0, 0, 0};
    int rc;

    if ((aligned_pc & 3U) != 0U)
        return ZNP2_ERR_INVAL;
    for (unsigned int i = 0; i < 4U; ++i) {
        if ((words[i] & ~ZNP2_PPU_VALID_59BIT_MASK) != 0ULL)
            return ZNP2_ERR_INVAL;
    }
    rc = hal->write_cluster4(hal->ctx, aligned_pc, words);
    if (rc != 0)
        return rc;
    rc = hal->read_cluster4_bit12(hal->ctx, aligned_pc, rb);
    if (rc != 0)
        return rc;
    for (unsigned int i = 0; i < 4U; ++i) {
        if ((rb[i] & ZNP2_PPU_VALID_59BIT_MASK) != words[i])
            return ZNP2_ERR_IO;
    }
    return ZNP2_ERR_OK;
}

static int znp2_scrub_section_idle(const struct znp2_hal_ops *hal,
                                   uint16_t slot_pc,
                                   uint16_t word_count)
{
    static const uint64_t idle_cluster[4] = {
        ZNP2_PPU_INST_IDLE,
        ZNP2_PPU_INST_IDLE,
        ZNP2_PPU_INST_IDLE,
        ZNP2_PPU_INST_IDLE,
    };
    for (uint16_t off = 0; off < word_count; off = (uint16_t)(off + 4U)) {
        int rc = znp2_write_and_verify_cluster(hal, (uint16_t)(slot_pc + off), idle_cluster);
        if (rc != 0)
            return rc;
    }
    return ZNP2_ERR_OK;
}

static int znp2_restore_single_hook(const struct znp2_hal_ops *hal,
                                    const struct znp2_hook_desc *hk)
{
    uint16_t base_pc = (uint16_t)(hk->hook_pc & (uint16_t)~3U);
    uint16_t lane = (uint16_t)(hk->hook_pc & 3U);
    uint64_t cluster[4] = {0, 0, 0, 0};
    int rc = hal->read_cluster4_bit12(hal->ctx, base_pc, cluster);
    if (rc != 0)
        return rc;
    cluster[lane] = hk->expected_oem_word;
    return znp2_write_and_verify_cluster(hal, base_pc, cluster);
}

static uint64_t znp2_apply_patch_word(const struct znp2_hal_ops *hal,
                                      const struct znp2_patch_desc *pd,
                                      uint64_t word)
{
    if (pd->patch_kind == ZNP2_PATCH_RSS_MAP_BIT27) {
        uint8_t map = hal->rx_rss_map[pd->param_a & 1U];
        uint64_t bit = (uint64_t)((map >> (pd->param_b & 7U)) & 1U) << 27U;
        return (word & ~(1ULL << 27U)) | bit;
    }
    if (pd->patch_kind == ZNP2_PATCH_PRIMARY_HW_PORT) {
        uint64_t width_mask = (pd->param_b >= 16U) ? 0xffffULL : ((1ULL << pd->param_b) - 1ULL);
        uint64_t field_mask = width_mask << pd->param_a;
        uint64_t val = ((uint64_t)hal->primary_hw_port & width_mask) << pd->param_a;
        return (word & ~field_mask) | val;
    }
    if (pd->patch_kind == ZNP2_PATCH_CONST_WORD64)
        return pd->imm_word64;
    return word;
}

static int znp2_hal_spa_read(const struct znp2_hal_ops *hal,
                             uint32_t mem_id,
                             uint32_t addr,
                             uint32_t *out_val)
{
    if (hal->spa_read_ind)
        return hal->spa_read_ind(hal->ctx, mem_id, addr, out_val);
    if (addr == 0U && mem_id < 64U && hal->spa_read_addr0)
        return hal->spa_read_addr0(hal->ctx, mem_id, out_val);
    return ZNP2_ERR_INVAL;
}

static int znp2_hal_spa_write(const struct znp2_hal_ops *hal,
                              uint32_t mem_id,
                              uint32_t addr,
                              uint32_t val)
{
    if (hal->spa_write_ind)
        return hal->spa_write_ind(hal->ctx, mem_id, addr, val);
    if (addr == 0U && mem_id < 64U && hal->spa_write_addr0)
        return hal->spa_write_addr0(hal->ctx, mem_id, val);
    return ZNP2_ERR_INVAL;
}

static int znp2_restore_spa_records(const struct znp2_hal_ops *hal,
                                    const struct znp2_loaded_handle *handle,
                                    uint16_t count)
{
    int first_err = ZNP2_ERR_OK;
    for (uint16_t i = count; i > 0U; --i) {
        const struct znp2_active_spa_record *sr = &handle->spa_records[i - 1U];
        int rc = znp2_hal_spa_write(hal, sr->mem_id, sr->addr, sr->saved_val);
        if (rc != 0 && first_err == 0)
            first_err = rc;
    }
    return first_err;
}

static int znp2_sec_list_covers_non_idle(const uint8_t *pkg_bytes,
                                         const struct znp2_pkg_meta *meta,
                                         const struct znp2_loaded_handle *hdl,
                                         uint16_t active_secs,
                                         uint16_t pc)
{
    for (uint16_t i = 0; i < active_secs; ++i) {
        const struct znp2_section_desc *s = &hdl->sections[i];
        uint32_t s0 = (uint32_t)s->slot_pc;
        uint32_t s1 = s0 + (uint32_t)s->word_count;
        if ((uint32_t)pc >= s0 && (uint32_t)pc < s1) {
            size_t widx = (size_t)s->word_offset + ((size_t)pc - (size_t)s->slot_pc);
            uint64_t w = znp2_get_le64(pkg_bytes + meta->payload_byte_off + widx * 8U);
            return ((w & ZNP2_PPU_VALID_59BIT_MASK) != ZNP2_PPU_INST_IDLE) ? 1 : 0;
        }
    }
    return 0;
}

int znp2_plugin_load(const struct znp2_hal_ops *hal,
                     const uint8_t *pkg_bytes,
                     size_t pkg_len,
                     struct znp2_loaded_handle *out_handle)
{
    struct znp2_pkg_meta meta;
    uint8_t chip_bit, hw_mask;
    uint16_t active_secs = 0U, active_hooks = 0U, active_patches = 0U, active_spas = 0U;
    uint32_t active_caps = 0U;
    int vrc;

    if (!hal || !pkg_bytes || !out_handle)
        return ZNP2_ERR_INVAL;
    if (!hal->write_cluster4 || !hal->read_cluster4_bit12 || !hal->drain_microthreads_us)
        return ZNP2_ERR_INVAL;

    memset(out_handle, 0, sizeof(*out_handle));
    vrc = znp2_validate_meta(pkg_bytes, pkg_len, &meta);
    if (vrc != ZNP2_ERR_OK)
        return vrc;
    if (meta.rom_crc != hal->active_rom_crc32)
        return ZNP2_ERR_STALE;

    chip_bit = hal->is_zx279132 ? ZNP2_CHIP_132 : ZNP2_CHIP_133;
    hw_mask = hal->board_hw_mask;

    for (uint16_t i = 0; i < meta.sec_cnt; ++i) {
        struct znp2_section_desc s;
        uint8_t req = 0U, forb = 0U;
        znp2_read_sec_at(pkg_bytes, i, &s);
        if ((s.chip_mask & chip_bit) == 0U)
            continue;
        znp2_lookup_gate(pkg_bytes, &meta, 0U, i, &req, &forb);
        if (znp2_hw_gate_matches(hw_mask, req, forb))
            out_handle->sections[active_secs++] = s;
    }

    for (uint16_t i = 0; i < meta.hook_cnt; ++i) {
        struct znp2_hook_desc h;
        uint8_t req = 0U, forb = 0U;
        znp2_read_hook_at(pkg_bytes, meta.sec_cnt, i, &h);
        if ((h.chip_mask & chip_bit) == 0U)
            continue;
        znp2_lookup_gate(pkg_bytes, &meta, 1U, i, &req, &forb);
        if (znp2_hw_gate_matches(hw_mask, req, forb))
            out_handle->hooks[active_hooks++] = h;
    }

    /* Verify every active hook's >= 5272 branch target lands inside an ACTIVE gated section! */
    for (uint16_t hi = 0; hi < active_hooks; ++hi) {
        const struct znp2_hook_desc *hk = &out_handle->hooks[hi];
        uint64_t aw = hal->is_zx279132 ? hk->armed_word_132 : hk->armed_word_133;
        if (hk->entry_mode == ZNP2_ENTRY_JMP || hk->entry_mode == ZNP2_ENTRY_CBR_DISP) {
            uint16_t no_pc = (uint16_t)((aw >> 31U) & 0xffffULL);
            uint16_t yes_pc = (uint16_t)((aw >> 15U) & 0xffffULL);
            uint16_t cond15 = (uint16_t)(aw & 0x7fffULL);
            uint16_t sel = (uint16_t)((cond15 >> 11U) & 0xfU);
            uint16_t inv = (uint16_t)((cond15 >> 10U) & 0x1U);
            if (!(sel == 0U && inv == 0U) && yes_pc >= ZNP2_OEM_FIRST_PC) {
                if (!znp2_sec_list_covers_non_idle(pkg_bytes, &meta, out_handle, active_secs, yes_pc)) {
                    memset(out_handle, 0, sizeof(*out_handle));
                    return ZNP2_ERR_INVAL;
                }
            }
            if (!(sel == 0U && inv == 1U) && no_pc >= ZNP2_OEM_FIRST_PC &&
                !(hk->hook_pc >= ZNP2_OEM_FIRST_PC && no_pc == (uint16_t)(hk->hook_pc + 1U))) {
                if (!znp2_sec_list_covers_non_idle(pkg_bytes, &meta, out_handle, active_secs, no_pc)) {
                    memset(out_handle, 0, sizeof(*out_handle));
                    return ZNP2_ERR_INVAL;
                }
            }
        } else if (hk->entry_mode == ZNP2_ENTRY_CALL) {
            uint16_t tpc = (uint16_t)((aw >> 15U) & 0xffffULL);
            if (!znp2_sec_list_covers_non_idle(pkg_bytes, &meta, out_handle, active_secs, tpc)) {
                memset(out_handle, 0, sizeof(*out_handle));
                return ZNP2_ERR_INVAL;
            }
        }
    }

    for (uint16_t pi = 0; pi < meta.patch_cnt; ++pi) {
        struct znp2_patch_desc pd;
        znp2_read_patch_at(pkg_bytes, meta.patches_byte_off, pi, &pd);
        if ((pd.chip_mask & chip_bit) == 0U)
            continue;
        if (znp2_hw_gate_matches(hw_mask, pd.req_hw_mask, pd.forbid_hw_mask))
            out_handle->patches[active_patches++] = pd;
    }

    for (uint16_t ci = 0; ci < meta.cap_cnt; ++ci) {
        struct znp2_host_cap_desc cd;
        znp2_read_host_cap_at(pkg_bytes, meta.caps_byte_off, ci, &cd);
        if ((cd.chip_mask & chip_bit) == 0U)
            continue;
        if (znp2_hw_gate_matches(hw_mask, cd.req_hw_mask, cd.forbid_hw_mask))
            active_caps |= cd.cap_flags;
    }

    /* FG-76 PRE-CHECK A: Verify ALL target `[slot_pc, slot_pc + word_count)` slots in physical
     * IRAM are currently `PPU_INST_IDLE` (`0x0018000000000040ULL`) via BIT(12) BEFORE writing
     * a single SRAM word (`-EBUSY` with 0 SRAM writes).
     */
    for (uint16_t si = 0; si < active_secs; ++si) {
        const struct znp2_section_desc *s = &out_handle->sections[si];
        for (uint16_t off = 0; off < s->word_count; off = (uint16_t)(off + 4U)) {
            uint64_t rb[4] = {0, 0, 0, 0};
            int rc = hal->read_cluster4_bit12(hal->ctx, (uint16_t)(s->slot_pc + off), rb);
            if (rc != 0) {
                memset(out_handle, 0, sizeof(*out_handle));
                return rc;
            }
            for (unsigned int k = 0; k < 4U; ++k) {
                if ((rb[k] & ZNP2_PPU_VALID_59BIT_MASK) != ZNP2_PPU_INST_IDLE) {
                    memset(out_handle, 0, sizeof(*out_handle));
                    return ZNP2_ERR_BUSY;
                }
            }
        }
    }

    /* FG-76 PRE-CHECK B: Pre-verify ALL active `hook_pc` anchors match `expected_oem_word` via
     * BIT(12) BEFORE writing any Phase-1 section body (`-ESTALE` with 0 SRAM writes).
     */
    for (uint16_t hi = 0; hi < active_hooks; ++hi) {
        const struct znp2_hook_desc *hk = &out_handle->hooks[hi];
        uint16_t base_pc = (uint16_t)(hk->hook_pc & (uint16_t)~3U);
        uint16_t lane = (uint16_t)(hk->hook_pc & 3U);
        uint64_t cluster[4] = {0, 0, 0, 0};
        int rc = hal->read_cluster4_bit12(hal->ctx, base_pc, cluster);
        if (rc != 0 || (cluster[lane] & ZNP2_PPU_VALID_59BIT_MASK) != hk->expected_oem_word) {
            memset(out_handle, 0, sizeof(*out_handle));
            return (rc != 0) ? rc : ZNP2_ERR_STALE;
        }
    }

    /* PHASE 1: Write all high-PC plugin bodies (applying active runtime patches in-place)
     * and verify every 4-word cluster via BIT(12)!
     */
    for (uint16_t si = 0; si < active_secs; ++si) {
        const struct znp2_section_desc *s = &out_handle->sections[si];
        for (uint16_t off = 0; off < s->word_count; off = (uint16_t)(off + 4U)) {
            uint64_t cluster[4];
            for (unsigned int k = 0; k < 4U; ++k) {
                uint16_t cur_pc = (uint16_t)(s->slot_pc + off + (uint16_t)k);
                size_t w_idx = (size_t)s->word_offset + (size_t)off + (size_t)k;
                uint64_t w = znp2_get_le64(pkg_bytes + meta.payload_byte_off + w_idx * 8U);
                for (uint16_t pi = 0; pi < active_patches; ++pi) {
                    if (out_handle->patches[pi].target_pc == cur_pc)
                        w = znp2_apply_patch_word(hal, &out_handle->patches[pi], w);
                }
                cluster[k] = w;
            }
            int rc = znp2_write_and_verify_cluster(hal, (uint16_t)(s->slot_pc + off), cluster);
            if (rc != 0) {
                (void)znp2_scrub_section_idle(hal, s->slot_pc, (uint16_t)(off + 4U));
                for (uint16_t prev = si; prev > 0U; --prev) {
                    const struct znp2_section_desc *ps = &out_handle->sections[prev - 1U];
                    (void)znp2_scrub_section_idle(hal, ps->slot_pc, ps->word_count);
                }
                memset(out_handle, 0, sizeof(*out_handle));
                return rc;
            }
        }
    }

    /* PHASE 2: Arm hooks atomically; on mid-sequence error, reverse-unhook (FG-26), drain threads, and scrub IDLE! */
    for (uint16_t hi = 0; hi < active_hooks; ++hi) {
        const struct znp2_hook_desc *hk = &out_handle->hooks[hi];
        uint16_t base_pc = (uint16_t)(hk->hook_pc & (uint16_t)~3U);
        uint16_t lane = (uint16_t)(hk->hook_pc & 3U);
        uint64_t cluster[4] = {0, 0, 0, 0};
        uint64_t armed = hal->is_zx279132 ? hk->armed_word_132 : hk->armed_word_133;
        int rc = hal->read_cluster4_bit12(hal->ctx, base_pc, cluster);
        if (rc == 0) {
            if ((cluster[lane] & ZNP2_PPU_VALID_59BIT_MASK) != hk->expected_oem_word)
                rc = ZNP2_ERR_STALE;
            else {
                cluster[lane] = armed;
                rc = znp2_write_and_verify_cluster(hal, base_pc, cluster);
            }
        }
        if (rc != 0) {
            for (uint16_t u = (uint16_t)(hi + 1U); u > 0U; --u)
                (void)znp2_restore_single_hook(hal, &out_handle->hooks[u - 1U]);
            hal->drain_microthreads_us(hal->ctx, 10U, 20U);
            for (uint16_t prev = active_secs; prev > 0U; --prev) {
                const struct znp2_section_desc *ps = &out_handle->sections[prev - 1U];
                (void)znp2_scrub_section_idle(hal, ps->slot_pc, ps->word_count);
            }
            memset(out_handle, 0, sizeof(*out_handle));
            return rc;
        }
    }

    /* PHASE 2.5: Program active SPA descriptors (if HAL provides SPA indirect callbacks) */
    if (meta.spa_cnt > 0U && (hal->spa_read_ind || hal->spa_read_addr0)) {
        for (uint16_t si = 0; si < meta.spa_cnt; ++si) {
            struct znp2_spa_desc sd;
            uint32_t mem_id, addr, old_val = 0U, new_val, rb_val = 0U;
            uint16_t entry_pc;
            int rc;

            znp2_read_spa_at(pkg_bytes, meta.spa_byte_off, si, &sd);
            if ((sd.chip_mask & chip_bit) == 0U ||
                !znp2_hw_gate_matches(hw_mask, sd.req_hw_mask, sd.forbid_hw_mask))
                continue;
            if (!znp2_sec_list_covers_non_idle(pkg_bytes, &meta, out_handle, active_secs, sd.start_pc))
                continue;

            entry_pc = (hal->is_zx279132 && hal->remap_entry_pc_132)
                     ? hal->remap_entry_pc_132(hal->ctx, sd.start_pc)
                     : sd.start_pc;
            if (sd.spa_kind == ZNP2_SPA_PKT_TYPE) {
                if (!hal->spa_read_ind || !hal->spa_write_ind)
                    continue;
                mem_id = 64U;
                addr = (uint32_t)sd.entry_idx;
                rc = znp2_hal_spa_read(hal, mem_id, addr, &old_val);
                new_val = sd.template_val | ((uint32_t)entry_pc & 0x3fffU);
            } else if (sd.spa_kind == ZNP2_SPA_PRIMARY_COMP_FLOW0) {
                mem_id = (hal->primary_hw_port == 5U || hal->primary_hw_port == 0U) ? 10U : 12U;
                addr = 0U;
                rc = znp2_hal_spa_read(hal, mem_id, addr, &old_val);
                new_val = sd.template_val | (((uint32_t)entry_pc & 0x3fffU) << 1U) | 1U;
            } else {
                mem_id = (uint32_t)sd.entry_idx;
                addr = 0U;
                rc = znp2_hal_spa_read(hal, mem_id, addr, &old_val);
                new_val = (old_val & ~(sd.clear_mask ? sd.clear_mask : 0x00007fffU))
                        | (((uint32_t)entry_pc & 0x3fffU) << 1U) | 1U;
            }
            if (rc == 0)
                rc = znp2_hal_spa_write(hal, mem_id, addr, new_val);
            if (rc == 0) {
                rc = znp2_hal_spa_read(hal, mem_id, addr, &rb_val);
                if (rc == 0 && rb_val != new_val)
                    rc = ZNP2_ERR_IO;
            }
            if (rc != 0) {
                (void)znp2_restore_spa_records(hal, out_handle, active_spas);
                for (uint16_t u = active_hooks; u > 0U; --u)
                    (void)znp2_restore_single_hook(hal, &out_handle->hooks[u - 1U]);
                hal->drain_microthreads_us(hal->ctx, 10U, 20U);
                for (uint16_t prev = active_secs; prev > 0U; --prev) {
                    const struct znp2_section_desc *ps = &out_handle->sections[prev - 1U];
                    (void)znp2_scrub_section_idle(hal, ps->slot_pc, ps->word_count);
                }
                memset(out_handle, 0, sizeof(*out_handle));
                return rc;
            }
            out_handle->spa_records[active_spas].mem_id = mem_id;
            out_handle->spa_records[active_spas].addr = addr;
            out_handle->spa_records[active_spas].saved_val = old_val;
            out_handle->spa_records[active_spas].armed_val = new_val;
            active_spas++;
        }
    }

    out_handle->active = 1;
    out_handle->target_chip_bit = chip_bit;
    out_handle->section_count = active_secs;
    out_handle->hook_count = active_hooks;
    out_handle->patch_count = active_patches;
    out_handle->spa_count = active_spas;
    out_handle->active_host_caps = active_caps;
    if (hal->host_caps_mask)
        *hal->host_caps_mask |= active_caps;
    return ZNP2_ERR_OK;
}

int znp2_plugin_unload(const struct znp2_hal_ops *hal,
                       struct znp2_loaded_handle *handle)
{
    int first_err = ZNP2_ERR_OK;

    if (!hal || !handle || !handle->active)
        return ZNP2_ERR_INVAL;

    if (handle->spa_count > 0U) {
        int src = znp2_restore_spa_records(hal, handle, handle->spa_count);
        if (src != 0 && first_err == 0)
            first_err = src;
    }

    for (uint16_t u = handle->hook_count; u > 0U; --u) {
        int rc = znp2_restore_single_hook(hal, &handle->hooks[u - 1U]);
        if (rc != 0 && first_err == 0)
            first_err = rc;
    }

    hal->drain_microthreads_us(hal->ctx, 10U, 20U);

    for (uint16_t s = handle->section_count; s > 0U; --s) {
        const struct znp2_section_desc *sec = &handle->sections[s - 1U];
        int rc = znp2_scrub_section_idle(hal, sec->slot_pc, sec->word_count);
        if (rc != 0 && first_err == 0)
            first_err = rc;
    }

    if (hal->host_caps_mask)
        *hal->host_caps_mask &= ~handle->active_host_caps;
    memset(handle, 0, sizeof(*handle));
    return first_err;
}

void znp2_registry_init(struct znp2_registry *reg)
{
    if (reg)
        memset(reg, 0, sizeof(*reg));
}

static void znp2_registry_recompute_caps(const struct znp2_hal_ops *hal,
                                         const struct znp2_registry *reg)
{
    uint32_t union_caps = 0U;
    if (!hal || !hal->host_caps_mask || !reg)
        return;
    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        if (reg->slots[k].active)
            union_caps |= reg->slots[k].active_host_caps;
    }
    *hal->host_caps_mask = union_caps;
}

static int znp2_handle_owns_sec_pc(const struct znp2_loaded_handle *h, uint16_t pc)
{
    if (!h || !h->active)
        return 0;
    for (uint16_t i = 0; i < h->section_count; ++i) {
        uint32_t s0 = (uint32_t)h->sections[i].slot_pc;
        uint32_t s1 = s0 + (uint32_t)h->sections[i].word_count;
        if ((uint32_t)pc >= s0 && (uint32_t)pc < s1)
            return 1;
    }
    return 0;
}

static int znp2_handle_owns_hook_pc(const struct znp2_loaded_handle *h,
                                    uint16_t hook_pc,
                                    uint64_t *out_saved_oem)
{
    if (!h || !h->active)
        return 0;
    for (uint16_t i = 0; i < h->hook_count; ++i) {
        if (h->hooks[i].hook_pc == hook_pc) {
            if (out_saved_oem)
                *out_saved_oem = h->hooks[i].expected_oem_word;
            return 1;
        }
    }
    return 0;
}

/* FG-38 + FG-82 + FG-84: Atomic load or hot-replace at explicit `target_slot` (`0..3`) (< 288 B stack!) */
int znp2_registry_load_at_slot(const struct znp2_hal_ops *hal,
                               struct znp2_registry *reg,
                               uint16_t target_slot,
                               const uint8_t *pkg_bytes,
                               size_t pkg_len)
{
    struct znp2_pkg_meta meta;
    struct znp2_loaded_handle *cur;
    uint8_t chip_bit, hw_mask, pinned_parents = 0U;
    int rc;

    if (!hal || !reg || !pkg_bytes || target_slot >= ZNP2_MAX_ACTIVE_PKGS)
        return ZNP2_ERR_INVAL;

    /* FG-82: Cannot replace a parent slot while a child slot actively pins/hooks into it! */
    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        if (k != target_slot && reg->slots[k].active &&
            (reg->slots[k].pinned_parent_mask & (uint8_t)(1U << target_slot)) != 0U)
            return ZNP2_ERR_BUSY;
    }

    rc = znp2_validate_meta(pkg_bytes, pkg_len, &meta);
    if (rc != ZNP2_ERR_OK)
        return rc;
    if (meta.rom_crc != hal->active_rom_crc32)
        return ZNP2_ERR_STALE;

    chip_bit = hal->is_zx279132 ? ZNP2_CHIP_132 : ZNP2_CHIP_133;
    hw_mask = hal->board_hw_mask;
    cur = &reg->slots[target_slot];

    /* 1. Cross-package section overlap & hook_pc collision against OTHER active slots */
    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        const struct znp2_loaded_handle *ex = &reg->slots[k];
        if (k == target_slot || !ex->active)
            continue;
        for (uint16_t ns = 0; ns < meta.sec_cnt; ++ns) {
            struct znp2_section_desc sn;
            uint8_t req = 0U, forb = 0U;
            uint32_t a0, a1;
            znp2_read_sec_at(pkg_bytes, ns, &sn);
            if ((sn.chip_mask & chip_bit) == 0U)
                continue;
            znp2_lookup_gate(pkg_bytes, &meta, 0U, ns, &req, &forb);
            if (!znp2_hw_gate_matches(hw_mask, req, forb))
                continue;
            a0 = (uint32_t)sn.slot_pc;
            a1 = a0 + (uint32_t)sn.word_count;
            for (uint16_t es = 0; es < ex->section_count; ++es) {
                uint32_t b0 = (uint32_t)ex->sections[es].slot_pc;
                uint32_t b1 = b0 + (uint32_t)ex->sections[es].word_count;
                if (a0 < b1 && b0 < a1)
                    return ZNP2_ERR_BUSY;
            }
        }
        for (uint16_t nh = 0; nh < meta.hook_cnt; ++nh) {
            struct znp2_hook_desc hn;
            uint8_t req = 0U, forb = 0U;
            znp2_read_hook_at(pkg_bytes, meta.sec_cnt, nh, &hn);
            if ((hn.chip_mask & chip_bit) == 0U)
                continue;
            znp2_lookup_gate(pkg_bytes, &meta, 1U, nh, &req, &forb);
            if (!znp2_hw_gate_matches(hw_mask, req, forb))
                continue;
            for (uint16_t eh = 0; eh < ex->hook_count; ++eh) {
                if (hn.hook_pc == ex->hooks[eh].hook_pc)
                    return ZNP2_ERR_BUSY;
            }
        }
    }

    /* 2. FG-82: Resolve parent slots for any chained sub-hooks (`hook_pc >= 5272`) */
    for (uint16_t nh = 0; nh < meta.hook_cnt; ++nh) {
        struct znp2_hook_desc hn;
        uint8_t req = 0U, forb = 0U;
        uint16_t found_parent = ZNP2_MAX_ACTIVE_PKGS;
        znp2_read_hook_at(pkg_bytes, meta.sec_cnt, nh, &hn);
        if ((hn.chip_mask & chip_bit) == 0U || hn.hook_pc < ZNP2_OEM_FIRST_PC)
            continue;
        znp2_lookup_gate(pkg_bytes, &meta, 1U, nh, &req, &forb);
        if (!znp2_hw_gate_matches(hw_mask, req, forb))
            continue;
        for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
            if (k != target_slot && znp2_handle_owns_sec_pc(&reg->slots[k], hn.hook_pc)) {
                found_parent = k;
                break;
            }
        }
        if (found_parent >= ZNP2_MAX_ACTIVE_PKGS)
            return ZNP2_ERR_STALE;
        pinned_parents |= (uint8_t)(1U << found_parent);
    }

    /* 3. FG-76 Zero-Write Pre-Check A & Pre-Check B BEFORE unloading `cur` on hot-replace! */
    for (uint16_t ns = 0; ns < meta.sec_cnt; ++ns) {
        struct znp2_section_desc sn;
        uint8_t req = 0U, forb = 0U;
        znp2_read_sec_at(pkg_bytes, ns, &sn);
        if ((sn.chip_mask & chip_bit) == 0U)
            continue;
        znp2_lookup_gate(pkg_bytes, &meta, 0U, ns, &req, &forb);
        if (!znp2_hw_gate_matches(hw_mask, req, forb))
            continue;
        for (uint16_t off = 0; off < sn.word_count; off = (uint16_t)(off + 4U)) {
            uint64_t rb[4] = {0, 0, 0, 0};
            rc = hal->read_cluster4_bit12(hal->ctx, (uint16_t)(sn.slot_pc + off), rb);
            if (rc != 0)
                return rc;
            for (unsigned int lane = 0; lane < 4U; ++lane) {
                uint16_t pc = (uint16_t)(sn.slot_pc + off + (uint16_t)lane);
                if (znp2_handle_owns_sec_pc(cur, pc))
                    continue;
                if ((rb[lane] & ZNP2_PPU_VALID_59BIT_MASK) != ZNP2_PPU_INST_IDLE)
                    return ZNP2_ERR_BUSY;
            }
        }
    }

    for (uint16_t nh = 0; nh < meta.hook_cnt; ++nh) {
        struct znp2_hook_desc hn;
        uint8_t req = 0U, forb = 0U;
        uint64_t live_w = 0ULL;
        znp2_read_hook_at(pkg_bytes, meta.sec_cnt, nh, &hn);
        if ((hn.chip_mask & chip_bit) == 0U)
            continue;
        znp2_lookup_gate(pkg_bytes, &meta, 1U, nh, &req, &forb);
        if (!znp2_hw_gate_matches(hw_mask, req, forb))
            continue;
        if (!znp2_handle_owns_hook_pc(cur, hn.hook_pc, &live_w)) {
            uint64_t rb[4] = {0, 0, 0, 0};
            rc = hal->read_cluster4_bit12(hal->ctx, (uint16_t)(hn.hook_pc & (uint16_t)~3U), rb);
            if (rc != 0)
                return rc;
            live_w = rb[hn.hook_pc & 3U] & ZNP2_PPU_VALID_59BIT_MASK;
        }
        if (live_w != hn.expected_oem_word)
            return ZNP2_ERR_STALE;
    }

    if (cur->active) {
        rc = znp2_registry_unload_slot(hal, reg, target_slot);
        if (rc != ZNP2_ERR_OK)
            return rc;
    }

    rc = znp2_plugin_load(hal, pkg_bytes, pkg_len, cur);
    if (rc == ZNP2_ERR_OK) {
        cur->pinned_parent_mask = pinned_parents;
        znp2_registry_recompute_caps(hal, reg);
    }
    return rc;
}

int znp2_registry_load(const struct znp2_hal_ops *hal,
                       struct znp2_registry *reg,
                       const uint8_t *pkg_bytes,
                       size_t pkg_len,
                       uint16_t *out_slot)
{
    uint16_t free_slot = ZNP2_MAX_ACTIVE_PKGS;
    int rc;

    if (!hal || !reg || !pkg_bytes)
        return ZNP2_ERR_INVAL;

    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        if (!reg->slots[k].active) {
            free_slot = k;
            break;
        }
    }
    if (free_slot >= ZNP2_MAX_ACTIVE_PKGS)
        return ZNP2_ERR_NOSPC;

    rc = znp2_registry_load_at_slot(hal, reg, free_slot, pkg_bytes, pkg_len);
    if (rc == ZNP2_ERR_OK && out_slot)
        *out_slot = free_slot;
    return rc;
}

int znp2_sandbox_lan4_restore(const struct znp2_hal_ops *hal,
                              struct znp2_registry *reg)
{
    uint32_t rb = 0U;
    int rc;

    if (!hal || !reg)
        return ZNP2_ERR_INVAL;
    if (!reg->lan4_probe_active)
        return ZNP2_ERR_OK;
    if ((!hal->spa_write_addr0 && !hal->spa_write_ind) ||
        (!hal->spa_read_addr0 && !hal->spa_read_ind) ||
        !hal->drain_microthreads_us)
        return ZNP2_ERR_INVAL;

    rc = znp2_hal_spa_write(hal, ZNP2_SANDBOX_LAN4_HW_PORT, 0U, reg->lan4_saved_spa_addr0);
    if (rc != 0)
        return rc;
    rc = znp2_hal_spa_read(hal, ZNP2_SANDBOX_LAN4_HW_PORT, 0U, &rb);
    if (rc != 0)
        return rc;
    if (rb != reg->lan4_saved_spa_addr0)
        return ZNP2_ERR_IO;

    hal->drain_microthreads_us(hal->ctx, 10U, 20U);
    reg->lan4_probe_active = 0;
    reg->lan4_probe_pc = 0U;
    reg->lan4_probe_owner_slot = 0U;
    return ZNP2_ERR_OK;
}

/* FG-49: SSH-isolated `lan4` (`hw_port == 4` ONLY!) SPA[4][0] redirect with active non-IDLE BIT(12) guard */
int znp2_sandbox_lan4_arm(const struct znp2_hal_ops *hal,
                          struct znp2_registry *reg,
                          uint32_t target_hw_port,
                          uint16_t slot_pc)
{
    uint16_t owner_slot = ZNP2_MAX_ACTIVE_PKGS;
    uint32_t max_usable, cur_spa0 = 0U, new_spa0, rb_spa0 = 0U;
    uint64_t blk[4] = {0, 0, 0, 0};
    int rc;

    if (!hal || !reg || !hal->read_cluster4_bit12 ||
        (!hal->spa_read_addr0 && !hal->spa_read_ind) ||
        (!hal->spa_write_addr0 && !hal->spa_write_ind))
        return ZNP2_ERR_INVAL;
    if (target_hw_port != ZNP2_SANDBOX_LAN4_HW_PORT)
        return ZNP2_ERR_INVAL;

    max_usable = hal->is_zx279132 ? 16304U : 12208U;
    if (slot_pc < ZNP2_OEM_FIRST_PC || (uint32_t)slot_pc >= max_usable || slot_pc >= 16384U)
        return ZNP2_ERR_INVAL;

    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        const struct znp2_loaded_handle *h = &reg->slots[k];
        if (!h->active)
            continue;
        for (uint16_t s = 0; s < h->section_count; ++s) {
            uint32_t s0 = (uint32_t)h->sections[s].slot_pc;
            uint32_t s1 = s0 + (uint32_t)h->sections[s].word_count;
            if ((uint32_t)slot_pc >= s0 && (uint32_t)slot_pc < s1) {
                owner_slot = k;
                break;
            }
        }
        if (owner_slot < ZNP2_MAX_ACTIVE_PKGS)
            break;
    }
    if (owner_slot >= ZNP2_MAX_ACTIVE_PKGS)
        return ZNP2_ERR_INVAL;

    rc = hal->read_cluster4_bit12(hal->ctx, (uint16_t)(slot_pc & (uint16_t)~3U), blk);
    if (rc != 0)
        return rc;
    if ((blk[slot_pc & 3U] & ZNP2_PPU_VALID_59BIT_MASK) == ZNP2_PPU_INST_IDLE)
        return ZNP2_ERR_INVAL;

    rc = znp2_hal_spa_read(hal, ZNP2_SANDBOX_LAN4_HW_PORT, 0U, &cur_spa0);
    if (rc != 0)
        return rc;
    if (!reg->lan4_probe_active)
        reg->lan4_saved_spa_addr0 = cur_spa0;

    new_spa0 = (cur_spa0 & ~0x00007ffeU) | (((uint32_t)slot_pc & 0x3fffU) << 1U) | 1U;
    rc = znp2_hal_spa_write(hal, ZNP2_SANDBOX_LAN4_HW_PORT, 0U, new_spa0);
    if (rc != 0)
        return rc;
    rc = znp2_hal_spa_read(hal, ZNP2_SANDBOX_LAN4_HW_PORT, 0U, &rb_spa0);
    if (rc != 0)
        return rc;
    if (rb_spa0 != new_spa0)
        return ZNP2_ERR_IO;

    reg->lan4_probe_active = 1;
    reg->lan4_probe_pc = slot_pc;
    reg->lan4_probe_owner_slot = owner_slot;
    return ZNP2_ERR_OK;
}

int znp2_registry_unload_slot(const struct znp2_hal_ops *hal,
                              struct znp2_registry *reg,
                              uint16_t slot)
{
    int rc;

    if (!hal || !reg || slot >= ZNP2_MAX_ACTIVE_PKGS || !reg->slots[slot].active)
        return ZNP2_ERR_INVAL;

    /* FG-82 Dependency Pin: Refuse unloading a parent slot while any child slot hooks into it! */
    for (uint16_t k = 0; k < ZNP2_MAX_ACTIVE_PKGS; ++k) {
        if (k != slot && reg->slots[k].active &&
            (reg->slots[k].pinned_parent_mask & (uint8_t)(1U << slot)) != 0U)
            return ZNP2_ERR_BUSY;
    }

    if (reg->lan4_probe_active && reg->lan4_probe_owner_slot == slot) {
        int rrc = znp2_sandbox_lan4_restore(hal, reg);
        if (rrc != ZNP2_ERR_OK)
            return rrc;
    }
    rc = znp2_plugin_unload(hal, &reg->slots[slot]);
    znp2_registry_recompute_caps(hal, reg);
    return rc;
}

int znp2_registry_unload_all(const struct znp2_hal_ops *hal,
                             struct znp2_registry *reg)
{
    int first_err = ZNP2_ERR_OK;
    if (!hal || !reg)
        return ZNP2_ERR_INVAL;
    if (reg->lan4_probe_active) {
        int rrc = znp2_sandbox_lan4_restore(hal, reg);
        if (rrc != 0 && first_err == 0)
            first_err = rrc;
    }
    /* Reverse order `3 -> 2 -> 1 -> 0` unloads chained children BEFORE pinned parent `Slot[0]` */
    for (uint16_t k = ZNP2_MAX_ACTIVE_PKGS; k > 0U; --k) {
        if (reg->slots[k - 1U].active) {
            int rc = znp2_plugin_unload(hal, &reg->slots[k - 1U]);
            if (rc != 0 && first_err == 0)
                first_err = rc;
        }
    }
    znp2_registry_recompute_caps(hal, reg);
    return first_err;
}

int znp2_registry_resync_rss_map(const struct znp2_hal_ops *hal,
                                 const struct znp2_registry *reg,
                                 const uint8_t new_rss_map[2])
{
    if (!hal || !reg || !new_rss_map)
        return ZNP2_ERR_INVAL;

    for (uint16_t s = 0; s < ZNP2_MAX_ACTIVE_PKGS; ++s) {
        const struct znp2_loaded_handle *h = &reg->slots[s];
        if (!h->active || h->patch_count == 0U)
            continue;
        for (uint16_t pi = 0; pi < h->patch_count; ++pi) {
            const struct znp2_patch_desc *pd = &h->patches[pi];
            uint16_t base_pc;
            uint64_t blk[4] = {0, 0, 0, 0};
            uint64_t bit;
            int rc;

            if (pd->patch_kind != ZNP2_PATCH_RSS_MAP_BIT27)
                continue;
            base_pc = (uint16_t)(pd->target_pc & (uint16_t)~3U);
            rc = hal->read_cluster4_bit12(hal->ctx, base_pc, blk);
            if (rc != 0)
                return rc;
            bit = (uint64_t)((new_rss_map[pd->param_a & 1U] >> (pd->param_b & 7U)) & 1U) << 27U;
            blk[pd->target_pc & 3U] = (blk[pd->target_pc & 3U] & ~(1ULL << 27U)) | bit;
            rc = znp2_write_and_verify_cluster(hal, base_pc, blk);
            if (rc != 0)
                return rc;
        }
    }
    return ZNP2_ERR_OK;
}

int znp2_registry_query_hook_word(const struct znp2_registry *reg,
                                  uint16_t hook_pc,
                                  uint64_t *out_current_word,
                                  uint64_t *out_orig_oem_word)
{
    if (!reg)
        return ZNP2_ERR_INVAL;
    for (uint16_t s = 0; s < ZNP2_MAX_ACTIVE_PKGS; ++s) {
        const struct znp2_loaded_handle *h = &reg->slots[s];
        if (!h->active)
            continue;
        for (uint16_t i = 0; i < h->hook_count; ++i) {
            if (h->hooks[i].hook_pc == hook_pc) {
                uint64_t aw = (h->target_chip_bit == ZNP2_CHIP_132)
                            ? h->hooks[i].armed_word_132
                            : h->hooks[i].armed_word_133;
                if (out_current_word)
                    *out_current_word = aw;
                if (out_orig_oem_word)
                    *out_orig_oem_word = h->hooks[i].expected_oem_word;
                return ZNP2_ERR_OK;
            }
        }
    }
    return ZNP2_ERR_STALE;
}

int znp2_registry_sync_runtime_hook(const struct znp2_hal_ops *hal,
                                    struct znp2_registry *reg,
                                    uint16_t hook_pc,
                                    uint64_t new_word)
{
    uint16_t base_pc = (uint16_t)(hook_pc & (uint16_t)~3U);
    uint16_t lane = (uint16_t)(hook_pc & 3U);
    uint64_t blk[4] = {0, 0, 0, 0};
    int rc;

    if (!hal || !reg || (new_word & ~ZNP2_PPU_VALID_59BIT_MASK) != 0ULL)
        return ZNP2_ERR_INVAL;

    rc = hal->read_cluster4_bit12(hal->ctx, base_pc, blk);
    if (rc != 0)
        return rc;
    blk[lane] = new_word;
    rc = znp2_write_and_verify_cluster(hal, base_pc, blk);
    if (rc != 0)
        return rc;

    /* Update tracked armed word in owning slot (preserving `expected_oem_word` for clean unload!) */
    for (uint16_t s = 0; s < ZNP2_MAX_ACTIVE_PKGS; ++s) {
        struct znp2_loaded_handle *h = &reg->slots[s];
        if (!h->active)
            continue;
        for (uint16_t i = 0; i < h->hook_count; ++i) {
            if (h->hooks[i].hook_pc == hook_pc) {
                h->hooks[i].armed_word_133 = new_word;
                h->hooks[i].armed_word_132 = new_word;
                return ZNP2_ERR_OK;
            }
        }
    }
    return ZNP2_ERR_OK;
}
