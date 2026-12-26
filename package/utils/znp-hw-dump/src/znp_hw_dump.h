/* SPDX-License-Identifier: GPL-2.0-only */
/* Unified Scheme-A / Scheme-B Live Hardware Snapshot (`hw-dump`) Format & API (Pure C11, Zero libm) */
#ifndef ZNP_HW_DUMP_H
#define ZNP_HW_DUMP_H

#include <stdint.h>
#include <stddef.h>
#include "znp_oem_schema.h"

#define ZNP_HWDUMP_MAGIC             0x48504e5aU /* "ZNPH" LE */
#define ZNP_HWDUMP_VERSION           1U
#define ZNP_HWDUMP_MAX_IRAM          16384U
#define ZNP_HWDUMP_SPA_PORTS         64U
#define ZNP_HWDUMP_SPA_PKTTYPES      512U
#define ZNP_HWDUMP_DUP_ENTRIES       64U
#define ZNP_HWDUMP_TAIL80_CRC32      0xd93c938fU

struct znp_hw_snapshot {
    uint32_t magic;
    uint16_t version;
    uint16_t is_zx279132;
    uint32_t active_rom_crc32;
    uint32_t iram_slots;
    uint32_t bmu_free_buffers;
    uint32_t spa_port_addr0[ZNP_HWDUMP_SPA_PORTS];
    uint32_t spa_port_addr19[ZNP_HWDUMP_SPA_PORTS];
    uint32_t spa_pkt_type[ZNP_HWDUMP_SPA_PKTTYPES];
    uint32_t dup_table[ZNP_HWDUMP_DUP_ENTRIES];
    uint64_t iram[ZNP_HWDUMP_MAX_IRAM];
    uint8_t  sample_fast_resp[32];
    uint8_t  sample_wanid16[16];
};

uint32_t znp_hwdump_crc32_words64(const uint64_t *words, size_t count);

/* Closed-form algebraic 32-microthread silicon tail_80 filler (`CRC32 == 0xd93c938f`, zero OEM bytes) */
void znp_hwdump_fill_silicon_tail80(uint64_t tail_out[80]);

/* Format deterministic JSON oracle summary for cross-window Scheme-A vs Scheme-B comparison */
int znp_hwdump_format_json(const struct znp_hw_snapshot *snap,
                           char *out_buf,
                           size_t out_cap);

#endif /* ZNP_HW_DUMP_H */
