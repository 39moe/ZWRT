/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Scheme-A Pure C11 Zero-libm `< 512 B`-Stack OEM Control-Plane Library (`libznpa`)
 * Anchored directly to Slot C `linux-7.3.8/drivers/net/ethernet/zte/zx279133-offload.c`
 * and verified against Z3 + Rust differential fuzzing (`Gen 27: FG-55..FG-57`).
 */
#ifndef ZNPA_CTL_H
#define ZNPA_CTL_H

#include <stddef.h>
#include <stdint.h>

/* Error codes matching negative POSIX errnos (zero kernel header dependency) */
#define ZNPA_OK             0
#define ZNPA_ERR_ENOENT    (-2)  /* -ENOENT */
#define ZNPA_ERR_IO        (-5)  /* -EIO: counter reset underflow / ordering violation */
#define ZNPA_ERR_AGAIN     (-11) /* -EAGAIN: ZX279133 TKPLA PA pending, TX_FREE deferred */
#define ZNPA_ERR_BUSY      (-16) /* -EBUSY: ZX279132 CPU-DMAD lockstep busy */
#define ZNPA_ERR_EXIST     (-17) /* -EEXIST: duplicate TX_FREE filtered */
#define ZNPA_ERR_INVAL     (-22) /* -EINVAL */
#define ZNPA_ERR_NOSPC     (-28) /* -ENOSPC */
#define ZNPA_ERR_MSGSIZE   (-90) /* -EMSGSIZE: half_delta != 0 or encap headroom/MTU punt */

/*
 * Board-calibrated ZX279133/ZX279132 SE Policer Crystal & Token Quantum
 * (`zx279133-offload.c:134-141`, calibrated across 300/600/1200/1400B UDP & CIR454 holdout):
 *   crystal_hz      = 336000 * 1024 = 344,064,000 Hz (NOT 344,000,000 Hz!)
 *   time_count      = 62,500
 *   exact bps/token = 344064000 / 62500 * 8 = 44040.192 bps
 *   unit_bps_ceil   = ceil(44040.192) = 44,041 bps (rounded UP so floor(rate_bps / 44041)
 *                     NEVER issues excess tokens exceeding the requested wire rate!)
 */
#define ZNPA_PLCR_CRYSTAL_HZ      344064000ULL
#define ZNPA_PLCR_TIME_COUNT      62500ULL
#define ZNPA_PLCR_UNIT_BPS_CEIL   ((8ULL * ZNPA_PLCR_CRYSTAL_HZ + ZNPA_PLCR_TIME_COUNT - 1ULL) / ZNPA_PLCR_TIME_COUNT)

_Static_assert(ZNPA_PLCR_UNIT_BPS_CEIL == 44041ULL,
               "FG-57: ZX279133 board-calibrated PLCR token quantum MUST equal 44,041 bps");

/* Non-reflected MSB-first hardware hash polynomial (`zx279133-offload.c:387`) */
#define ZNPA_HW_HASH_CRC32_POLY   0x04c11db7U

/* OEM FAST_MULTI (SDT 0x0d/0x43) vs FAST_FULL (SDT 0x0e) hardware row footers */
#define ZNPA_FAST_MULTI_FOOTER    0xc1U
#define ZNPA_FAST_FULL_FOOTER     0xe0U

/* Rollback-safe Atomic 4-Way Dual-Hash ZCAM Cuckoo Planner (`FG-56`) */
#define ZNPA_ZCAM_WAYS            4U
#define ZNPA_ZCAM_MAX_BUCKETS     256U
#define ZNPA_ZCAM_MAX_HOPS        8U
#define ZNPA_ZCAM_KEY_BYTES       16U

struct znpa_zcam_slot {
    uint8_t  occupied;
    uint8_t  reserved;
    uint16_t epoch16;
    uint32_t flow_id;
    uint8_t  key[ZNPA_ZCAM_KEY_BYTES];
};

struct znpa_zcam_table {
    uint32_t num_buckets;
    uint32_t active_count;
    struct znpa_zcam_slot buckets[ZNPA_ZCAM_MAX_BUCKETS][ZNPA_ZCAM_WAYS];
};

struct znpa_zcam_plan_result {
    int32_t  status;          /* 0 = newly inserted, 1 = refreshed existing, -28 = full (0 flow loss!), -22 = invalid */
    uint32_t bucket;
    uint8_t  way;
    uint8_t  cuckoo_hops;
    uint8_t  reclaimed_expired;
    uint8_t  pad0;
};

struct znpa_plcr_hw_cfg {
    uint32_t time_count;
    uint32_t unit_bps;
    uint32_t cir_tokens;
    uint32_t pir_tokens;
    uint32_t cbs_bytes;
    uint32_t pbs_bytes;
};

/* 1. FG-55: RFC 1624 Incremental L3/TCP/UDP Checksums + RFC 8200 §8.1 IPv6 UDP Zero-Checksum Guard */
uint16_t znpa_ones_comp_add16(uint16_t a, uint16_t b);
uint16_t znpa_rfc1624_delta16(const uint16_t *old_words,
                              const uint16_t *new_words,
                              size_t word_count);
uint16_t znpa_rfc1624_apply_l3_or_tcp(uint16_t old_check, uint16_t delta16);
int znpa_rfc1624_apply_udp_ex(uint16_t old_udp_check,
                              uint16_t delta16,
                              int is_ipv6,
                              uint16_t *out_udp_check);

/* 2. FG-56: OEM Hardware Big-Endian `0x04c11db7` CRC32, `FAST_KEY` (v4/v6), `FAST_MULTI`/`FAST_FULL` Packers */
uint32_t znpa_crc32_be_04c11db7(const uint8_t *data, size_t len);
uint32_t znpa_crc32_be_04c11db7_rev(const uint8_t *data, size_t len);

void znpa_build_fast_key_ipv4(uint16_t vid_host,
                              uint8_t ip_proto,
                              uint32_t saddr_be,
                              uint32_t daddr_be,
                              uint16_t sport_be,
                              uint16_t dport_be,
                              uint8_t out_key16[16]);

void znpa_build_fast_key_ipv6(uint16_t vid_host,
                              uint8_t ip_proto,
                              const uint8_t saddr_v6[16],
                              const uint8_t daddr_v6[16],
                              uint16_t sport_be,
                              uint16_t dport_be,
                              uint8_t out_key16[16]);

int znpa_pack_fast_multi32(const uint8_t key16[16],
                           const uint8_t fast_resp32[32],
                           uint32_t age18,
                           uint8_t out_row32[32]);

int znpa_pack_fast_full64(const uint8_t key16[16],
                          const uint8_t fast_resp32[32],
                          uint32_t age18,
                          uint8_t out_row64[64]);

/* 3. FG-12 & FG-56: SMMU0 `3 - i` RDATA Unswizzle & SE-DDR Two-Phase `BIT(7)` Atomic Row Stager */
void znpa_smmu0_rdata_unswizzle128(const uint32_t hw_rdata_0x48024_to_30[4],
                                   uint32_t logical_words_out[4]);

int znpa_seddr_stage_two_phase_row(const uint8_t *logical_row,
                                   size_t row_bytes,
                                   uint8_t *hw_phase1_unlocked,
                                   uint8_t *hw_phase2_locked);

/* 4. FG-56 & FG-57: Wrap-Safe 16-bit Aging, Atomic Zero-Flow-Loss 4-Way ZCAM Cuckoo Planner & 344.064 MHz PLCR */
int znpa_epoch16_is_expired(uint16_t now_epoch, uint16_t flow_epoch, uint16_t max_idle_ticks);

void znpa_zcam_init(struct znpa_zcam_table *tbl, uint32_t num_buckets);

int znpa_zcam_lookup(const struct znpa_zcam_table *tbl,
                     const uint8_t key16[ZNPA_ZCAM_KEY_BYTES],
                     uint32_t *out_bucket,
                     uint8_t *out_way,
                     uint32_t *out_flow_id);

struct znpa_zcam_plan_result znpa_zcam_plan_insert_atomic(
    struct znpa_zcam_table *tbl,
    const uint8_t key16[ZNPA_ZCAM_KEY_BYTES],
    uint32_t flow_id,
    uint16_t now_epoch,
    uint16_t idle_timeout);

int znpa_plcr_compile_rate_bps(uint64_t cir_bps,
                               uint64_t pir_bps,
                               uint32_t burst_ms,
                               struct znpa_plcr_hw_cfg *out_cfg);

#endif /* ZNPA_CTL_H */
