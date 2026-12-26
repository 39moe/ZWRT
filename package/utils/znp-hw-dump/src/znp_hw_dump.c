/* SPDX-License-Identifier: GPL-2.0-only */
/* Unified Scheme-A / Scheme-B Live Hardware Snapshot (`hw-dump`) Formatter (Pure C11, Zero libm, FG-35, FG-46 & FG-61 <512B Stack) */
#include "znp_hw_dump.h"
#include "znp_oem_decode.h"
#include <stdio.h>

uint32_t znp_hwdump_crc32_words64(const uint64_t *words, size_t count)
{
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < count; ++i) {
        uint64_t w = words[i] & ZNP_PPU_VALID_59BIT_MASK;
        for (unsigned int byte_i = 0; byte_i < 8U; ++byte_i) {
            uint8_t b = (uint8_t)((w >> (56U - 8U * byte_i)) & 0xffU);
            crc ^= (uint32_t)b;
            for (unsigned int bit = 0; bit < 8U; ++bit) {
                if (crc & 1U)
                    crc = (crc >> 1U) ^ 0xedb88320U;
                else
                    crc >>= 1U;
            }
        }
    }
    return ~crc;
}

void znp_hwdump_fill_silicon_tail80(uint64_t tail_out[80])
{
    uint64_t k, d;

    if (!tail_out)
        return;
    for (k = 0ULL; k < 32ULL; ++k) {
        tail_out[k] = 0x0098000018000007ULL + (k << 44U) + (k << 20U);
        tail_out[32ULL + k] = 0x02fa000800000007ULL + (k << 44U) + (k << 36U);
    }
    tail_out[64] = 0x0094000000000001ULL;
    tail_out[65] = 0x0088000000000000ULL;
    for (d = 2ULL; d < 16ULL; ++d)
        tail_out[64ULL + d] = 0x0018000000000000ULL + (d << 5U);
}

int znp_hwdump_format_json(const struct znp_hw_snapshot *snap,
                           char *out_buf,
                           size_t out_cap)
{
    uint32_t max_pc, tail_pc;
    uint32_t crc_b, crc_g, crc_e1, crc_e2a, crc_e2b, crc_132_hi, crc_tail, crc_full;
    uint32_t non_idle_custom = 0U;
    uint32_t active_non_idle_total = 0U;
    int n1, n2, n3;

    if (!snap || !out_buf || out_cap < 8U || snap->magic != ZNP_HWDUMP_MAGIC)
        return -1;

    max_pc = snap->is_zx279132 ? 16384U : 12288U;
    if (snap->iram_slots != max_pc)
        return -1;
    tail_pc = max_pc - 80U;

    crc_b      = znp_hwdump_crc32_words64(&snap->iram[0], 5272U);
    crc_g      = znp_hwdump_crc32_words64(&snap->iram[5272], 8192U - 5272U);
    crc_e1     = znp_hwdump_crc32_words64(&snap->iram[8192], 10800U - 8192U);
    crc_e2a    = znp_hwdump_crc32_words64(&snap->iram[10800], 11800U - 10800U);
    crc_e2b    = znp_hwdump_crc32_words64(&snap->iram[11800], 12208U - 11800U);
    /* FG-35 (`b-on-a #9`): Cover `[12208..16304)` (4,096 upper slots = 25% IRAM on ZX279132) + `full_iram`! */
    crc_132_hi = snap->is_zx279132
               ? znp_hwdump_crc32_words64(&snap->iram[12208], 16304U - 12208U)
               : 0U;
    crc_tail   = znp_hwdump_crc32_words64(&snap->iram[tail_pc], 80U);
    crc_full   = znp_hwdump_crc32_words64(&snap->iram[0], max_pc);

    for (uint32_t pc = 0U; pc < tail_pc; ++pc) {
        if ((snap->iram[pc] & ZNP_PPU_VALID_59BIT_MASK) != ZNP_PPU_INST_IDLE) {
            active_non_idle_total += 1U;
            if (pc >= 5272U)
                non_idle_custom += 1U;
        }
    }

    /* FG-46 & FG-61: Direct streaming format into `out_buf` (< 128 B stack frame),
     * emitting both `non_idle_extension_slots` and cross-track `active_non_idle_slots` + `bmu_free_buffers`
     * for 100% link-level diff interoperability with Scheme B's `znpb_diff_hwdump_json`!
     */
    n1 = snprintf(
        out_buf,
        out_cap,
        "{"
        "\"schema\":\"znp-hw-dump-v1\","
        "\"track\":\"scheme-a-oem\","
        "\"chip\":\"%s\","
        "\"rom_crc32\":\"0x%08x\","
        "\"iram_slots\":%u,"
        "\"non_idle_extension_slots\":%u,"
        "\"active_non_idle_slots\":%u,"
        "\"bmu_free_buffers\":%u,"
        "\"zone_crc32\":{"
            "\"zone_b\":\"0x%08x\","
            "\"zone_g\":\"0x%08x\","
            "\"zone_e1\":\"0x%08x\","
            "\"zone_e2a\":\"0x%08x\","
            "\"zone_e2b\":\"0x%08x\","
            "\"zone_132_hi\":\"0x%08x\","
            "\"tail_80\":\"0x%08x\","
            "\"full_iram\":\"0x%08x\""
        "},"
        "\"sg350h_spa_ports\":{"
            "\"cpu0_addr0\":\"0x%08x\","
            "\"lan1_hw5_addr0\":\"0x%08x\","
            "\"lan2_hw2_addr0\":\"0x%08x\","
            "\"lan3_hw3_addr0\":\"0x%08x\","
            "\"lan4_hw4_addr0\":\"0x%08x\""
        "},"
        "\"sample_fast_response\":",
        snap->is_zx279132 ? "zx279132" : "zx279133",
        snap->active_rom_crc32,
        max_pc,
        non_idle_custom,
        active_non_idle_total,
        snap->bmu_free_buffers,
        crc_b,
        crc_g,
        crc_e1,
        crc_e2a,
        crc_e2b,
        crc_132_hi,
        crc_tail,
        crc_full,
        snap->spa_port_addr0[0],
        snap->spa_port_addr0[5],
        snap->spa_port_addr0[2],
        snap->spa_port_addr0[3],
        snap->spa_port_addr0[4]
    );
    if (n1 <= 0 || (size_t)n1 >= out_cap)
        return -1;

    n2 = znp_decode_oem_fast_response256(
        snap->sample_fast_resp,
        out_buf + (size_t)n1,
        out_cap - (size_t)n1
    );
    if (n2 <= 0 || (size_t)n1 + (size_t)n2 + 2U > out_cap)
        return -1;

    n3 = snprintf(
        out_buf + (size_t)n1 + (size_t)n2,
        out_cap - (size_t)n1 - (size_t)n2,
        "}"
    );
    if (n3 != 1)
        return -1;
    return n1 + n2 + n3;
}
