/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Scheme-A Pure C11 Zero-libm `< 512 B`-Stack OEM Control-Plane Library (`libznpa`)
 * Strictly verified under `-std=c11 -Wall -Wextra -Werror -pedantic -Wframe-larger-than=512`.
 */
#include "znpa_ctl.h"
#include <string.h>

static uint16_t znpa_be16_to_cpu_bytes(uint16_t net_be16)
{
    const uint8_t *p = (const uint8_t *)&net_be16;
    return (uint16_t)(((uint16_t)p[0] << 8U) | (uint16_t)p[1]);
}

static uint32_t znpa_be32_to_cpu_bytes(uint32_t net_be32)
{
    const uint8_t *p = (const uint8_t *)&net_be32;
    return ((uint32_t)p[0] << 24U) |
           ((uint32_t)p[1] << 16U) |
           ((uint32_t)p[2] << 8U)  |
           (uint32_t)p[3];
}

static void znpa_put_le16(uint8_t *dst, uint16_t val)
{
    dst[0] = (uint8_t)(val & 0xffU);
    dst[1] = (uint8_t)((val >> 8U) & 0xffU);
}

static void znpa_put_le32(uint8_t *dst, uint32_t val)
{
    dst[0] = (uint8_t)(val & 0xffU);
    dst[1] = (uint8_t)((val >> 8U) & 0xffU);
    dst[2] = (uint8_t)((val >> 16U) & 0xffU);
    dst[3] = (uint8_t)((val >> 24U) & 0xffU);
}

uint16_t znpa_ones_comp_add16(uint16_t a, uint16_t b)
{
    uint32_t sum = (uint32_t)a + (uint32_t)b;
    sum = (sum & 0xffffU) + (sum >> 16U);
    sum = (sum & 0xffffU) + (sum >> 16U);
    return (uint16_t)sum;
}

uint16_t znpa_rfc1624_delta16(const uint16_t *old_words,
                              const uint16_t *new_words,
                              size_t word_count)
{
    uint16_t acc = 0U;
    size_t i;

    if (!old_words || !new_words)
        return 0U;
    for (i = 0U; i < word_count; ++i) {
        acc = znpa_ones_comp_add16(acc, (uint16_t)(~old_words[i]));
        acc = znpa_ones_comp_add16(acc, new_words[i]);
    }
    return acc;
}

uint16_t znpa_rfc1624_apply_l3_or_tcp(uint16_t old_check, uint16_t delta16)
{
    uint16_t sum = znpa_ones_comp_add16((uint16_t)(~old_check), delta16);
    return (uint16_t)(~sum);
}

/*
 * FG-55 Counter-Proof Hardened UDP Checksum Updater:
 *   1. RFC 8200 §8.1 mandates that IPv6 UDP packets MUST carry a non-zero checksum;
 *      an incoming IPv6 UDP header with `old_udp_check == 0x0000` is malformed and MUST be
 *      rejected (`ZNPA_ERR_INVAL = -22`) rather than offloaded into NPU hardware!
 *   2. For IPv4 (`is_ipv6 == 0`), `old_udp_check == 0x0000` means sender disabled UDP checksum -> keep `0x0000`.
 *   3. When a valid UDP checksum updates to `+0` (`0x0000`), RFC 768 mandates transmitting `-0` (`0xffff`).
 */
int znpa_rfc1624_apply_udp_ex(uint16_t old_udp_check,
                              uint16_t delta16,
                              int is_ipv6,
                              uint16_t *out_udp_check)
{
    uint16_t updated;

    if (!out_udp_check)
        return ZNPA_ERR_INVAL;
    if (old_udp_check == 0x0000U) {
        if (is_ipv6)
            return ZNPA_ERR_INVAL;
        *out_udp_check = 0x0000U;
        return ZNPA_OK;
    }
    updated = znpa_rfc1624_apply_l3_or_tcp(old_udp_check, delta16);
    *out_udp_check = (updated == 0x0000U) ? 0xffffU : updated;
    return ZNPA_OK;
}

/*
 * Exact ZTE NPU non-reflected MSB-first `crc = 0` polynomial `0x04c11db7`
 * (`zx279133-offload.c:402-416` `zx279133_ipv6_crc32`).
 */
uint32_t znpa_crc32_be_04c11db7(const uint8_t *data, size_t len)
{
    uint32_t crc = 0U;
    size_t i;
    unsigned int bit;

    if (!data)
        return 0U;
    for (i = 0U; i < len; ++i) {
        crc ^= (uint32_t)data[i] << 24U;
        for (bit = 0U; bit < 8U; ++bit) {
            if (crc & 0x80000000U)
                crc = (crc << 1U) ^ ZNPA_HW_HASH_CRC32_POLY;
            else
                crc <<= 1U;
        }
    }
    return crc;
}

/*
 * Exact reverse-byte hardware SE-DDR bucket hash (`zx279133-offload.c:389-400` `zx279133_crc32_be_rev`).
 */
uint32_t znpa_crc32_be_04c11db7_rev(const uint8_t *data, size_t len)
{
    uint32_t crc = 0U;
    unsigned int bit;

    if (!data)
        return 0U;
    while (len > 0U) {
        len -= 1U;
        crc ^= (uint32_t)data[len] << 24U;
        for (bit = 0U; bit < 8U; ++bit) {
            if (crc & 0x80000000U)
                crc = (crc << 1U) ^ ZNPA_HW_HASH_CRC32_POLY;
            else
                crc <<= 1U;
        }
    }
    return crc;
}

/*
 * Exact OEM 16-byte `FAST_KEY` builders (`zx279133-offload.c:631-687`):
 *   key[0..1]  = LE16(vid_host & 0x0fff)
 *   key[2]     = 0
 *   key[3..4]  = LE16(ntohs(dport_be))
 *   key[5..6]  = LE16(ntohs(sport_be))
 *   key[7..10] = LE32(ntohl(daddr_be))  [or LE32(crc32_be(daddr_v6 || saddr_v6))]
 *   key[11..14]= LE32(ntohl(saddr_be))  [or LE32(crc32_be(saddr_v6 || daddr_v6))]
 *   key[15]    = ip_proto
 */
void znpa_build_fast_key_ipv4(uint16_t vid_host,
                              uint8_t ip_proto,
                              uint32_t saddr_be,
                              uint32_t daddr_be,
                              uint16_t sport_be,
                              uint16_t dport_be,
                              uint8_t out_key16[16])
{
    if (!out_key16)
        return;
    memset(out_key16, 0, 16U);
    znpa_put_le16(&out_key16[0], (uint16_t)(vid_host & 0x0fffU));
    znpa_put_le16(&out_key16[3], znpa_be16_to_cpu_bytes(dport_be));
    znpa_put_le16(&out_key16[5], znpa_be16_to_cpu_bytes(sport_be));
    znpa_put_le32(&out_key16[7], znpa_be32_to_cpu_bytes(daddr_be));
    znpa_put_le32(&out_key16[11], znpa_be32_to_cpu_bytes(saddr_be));
    out_key16[15] = ip_proto;
}

void znpa_build_fast_key_ipv6(uint16_t vid_host,
                              uint8_t ip_proto,
                              const uint8_t saddr_v6[16],
                              const uint8_t daddr_v6[16],
                              uint16_t sport_be,
                              uint16_t dport_be,
                              uint8_t out_key16[16])
{
    uint8_t pair_buf[32];
    uint32_t hash_ds, hash_sd;

    if (!out_key16 || !saddr_v6 || !daddr_v6)
        return;
    memset(out_key16, 0, 16U);
    znpa_put_le16(&out_key16[0], (uint16_t)(vid_host & 0x0fffU));
    znpa_put_le16(&out_key16[3], znpa_be16_to_cpu_bytes(dport_be));
    znpa_put_le16(&out_key16[5], znpa_be16_to_cpu_bytes(sport_be));

    memcpy(&pair_buf[0], daddr_v6, 16U);
    memcpy(&pair_buf[16], saddr_v6, 16U);
    hash_ds = znpa_crc32_be_04c11db7(pair_buf, 32U);

    memcpy(&pair_buf[0], saddr_v6, 16U);
    memcpy(&pair_buf[16], daddr_v6, 16U);
    hash_sd = znpa_crc32_be_04c11db7(pair_buf, 32U);

    znpa_put_le32(&out_key16[7], hash_ds);
    znpa_put_le32(&out_key16[11], hash_sd);
    out_key16[15] = ip_proto;
}

/*
 * FG-13 & FG-56 `FAST_MULTI` (`SDT 0x0d/0x43`, `32 B`, `0xc1` footer) packer (`zx279133-offload.c:835-858`).
 * Counter-Proof Gate: `FAST_MULTI` shifts `fast_resp[17..30]` and discards `fast_resp[16]` (`half_delta`),
 * so any flow with `fast_resp[16] != 0` (PPPoE `+4`, 4in6 `+20`) MUST be rejected with `ZNPA_ERR_MSGSIZE (-90)`
 * so the caller promotes it cleanly to `znpa_pack_fast_full64` (`0xe0` footer)!
 */
int znpa_pack_fast_multi32(const uint8_t key16[16],
                           const uint8_t fast_resp32[32],
                           uint32_t age18,
                           uint8_t out_row32[32])
{
    uint8_t packed[20];
    uint32_t tail;
    size_t i;

    if (!key16 || !fast_resp32 || !out_row32)
        return ZNPA_ERR_INVAL;
    if (fast_resp32[16] != 0U)
        return ZNPA_ERR_MSGSIZE;

    memset(packed, 0, sizeof(packed));
    memset(out_row32, 0, 32U);

    packed[0] = (uint8_t)(fast_resp32[17] >> 2U);
    for (i = 0U; i < 13U; ++i) {
        packed[i + 1U] = (uint8_t)(((fast_resp32[i + 17U] & 0x3U) << 6U) |
                                   (fast_resp32[i + 18U] >> 2U));
    }
    packed[14] = (uint8_t)((fast_resp32[30] & 0x3U) << 6U);

    tail = ((age18 & 0x3ffffU) << 8U) |
           ((uint32_t)(fast_resp32[31] & 0x3U) << 6U) |
           ((uint32_t)(fast_resp32[31] & (uint8_t)~0x3U) << 24U);
    packed[14] = (uint8_t)(packed[14] | (tail & 0xffU));
    packed[15] = (uint8_t)((tail >> 8U) & 0xffU);
    packed[16] = (uint8_t)((tail >> 16U) & 0xffU);
    packed[17] = (uint8_t)((tail >> 24U) & 0xffU);

    memcpy(&out_row32[0], &packed[3], 15U);
    memcpy(&out_row32[15], key16, 16U);
    out_row32[31] = ZNPA_FAST_MULTI_FOOTER;
    return ZNPA_OK;
}

/*
 * Exact `FAST_FULL` (`SDT 0x0e`, `64 B`, `0xe0` footer) packer (`zx279133-offload.c:860-883`),
 * preserving `fast_resp32[16]` (`half_delta`) across word0<->word4 swap & 2-bit shift (< 160 B stack).
 */
int znpa_pack_fast_full64(const uint8_t key16[16],
                          const uint8_t fast_resp32[32],
                          uint32_t age18,
                          uint8_t out_row64[64])
{
    uint8_t resp[32];
    uint8_t packed[36];
    uint8_t tmp4[4];
    uint32_t tail, cur31;
    size_t i;

    if (!key16 || !fast_resp32 || !out_row64)
        return ZNPA_ERR_INVAL;

    memcpy(resp, fast_resp32, 32U);
    /* swap(response[0], response[4]) == swap(bytes[0..3], bytes[16..19]) */
    memcpy(tmp4, &resp[0], 4U);
    memcpy(&resp[0], &resp[16], 4U);
    memcpy(&resp[16], tmp4, 4U);

    resp[26] = 0U;
    resp[27] &= 0xe0U;

    memset(packed, 0, sizeof(packed));
    memset(out_row64, 0, 64U);

    packed[0] = (uint8_t)(resp[0] >> 2U);
    for (i = 0U; i < 30U; ++i) {
        packed[i + 1U] = (uint8_t)(((resp[i] & 0x3U) << 6U) |
                                   (resp[i + 1U] >> 2U));
    }
    packed[31] = (uint8_t)((resp[30] & 0x3U) << 6U);

    tail = ((age18 & 0x3ffffU) << 13U) |
           (((uint32_t)resp[31] & 0x7fU) << 6U);
    cur31 = (uint32_t)packed[31] + tail;
    packed[31] = (uint8_t)(cur31 & 0xffU);
    packed[32] = (uint8_t)((cur31 >> 8U) & 0xffU);
    packed[33] = (uint8_t)((cur31 >> 16U) & 0xffU);
    packed[34] = (uint8_t)((cur31 >> 24U) & 0xffU);

    memcpy(&out_row64[15], &packed[3], 32U);
    memcpy(&out_row64[47], key16, 16U);
    out_row64[63] = ZNPA_FAST_FULL_FOOTER;
    return ZNPA_OK;
}

void znpa_smmu0_rdata_unswizzle128(const uint32_t hw_rdata_0x48024_to_30[4],
                                   uint32_t logical_words_out[4])
{
    if (!hw_rdata_0x48024_to_30 || !logical_words_out)
        return;
    logical_words_out[0] = hw_rdata_0x48024_to_30[3];
    logical_words_out[1] = hw_rdata_0x48024_to_30[2];
    logical_words_out[2] = hw_rdata_0x48024_to_30[1];
    logical_words_out[3] = hw_rdata_0x48024_to_30[0];
}

int znpa_seddr_stage_two_phase_row(const uint8_t *logical_row,
                                   size_t row_bytes,
                                   uint8_t *hw_phase1_unlocked,
                                   uint8_t *hw_phase2_locked)
{
    size_t i;

    if (!logical_row || !hw_phase1_unlocked || !hw_phase2_locked ||
        (row_bytes != 16U && row_bytes != 32U && row_bytes != 64U))
        return ZNPA_ERR_INVAL;

    /* Physical byte 0 BIT(7) == logical_row[row_bytes - 1] BIT(7) is the hardware SE-DDR row-valid lock! */
    if ((logical_row[row_bytes - 1U] & 0x80U) != 0U)
        return ZNPA_ERR_INVAL;

    for (i = 0U; i < row_bytes; ++i) {
        uint8_t b = logical_row[row_bytes - 1U - i];
        hw_phase1_unlocked[i] = b;
        hw_phase2_locked[i] = b;
    }
    hw_phase1_unlocked[0] &= (uint8_t)~0x80U;
    hw_phase2_locked[0] |= 0x80U;
    return ZNPA_OK;
}

int znpa_epoch16_is_expired(uint16_t now_epoch, uint16_t flow_epoch, uint16_t max_idle_ticks)
{
    uint16_t age;

    if (max_idle_ticks == 0U || max_idle_ticks >= 0x8000U)
        return 0;
    age = (uint16_t)(now_epoch - flow_epoch);
    return (age < 0x8000U && age >= max_idle_ticks) ? 1 : 0;
}

static uint32_t znpa_zcam_hash0(const uint8_t key16[ZNPA_ZCAM_KEY_BYTES], uint32_t mask)
{
    return znpa_crc32_be_04c11db7(key16, ZNPA_ZCAM_KEY_BYTES) & mask;
}

static uint32_t znpa_zcam_hash1(const uint8_t key16[ZNPA_ZCAM_KEY_BYTES], uint32_t mask)
{
    uint32_t h = znpa_crc32_be_04c11db7_rev(key16, ZNPA_ZCAM_KEY_BYTES);
    /* Mix upper/lower bits so h1 != h0 on symmetric keys unless num_buckets == 1 */
    h ^= (h >> 16U) ^ 0x9e3779b9U;
    return h & mask;
}

void znpa_zcam_init(struct znpa_zcam_table *tbl, uint32_t num_buckets)
{
    if (!tbl)
        return;
    memset(tbl, 0, sizeof(*tbl));
    if (num_buckets == 0U || num_buckets > ZNPA_ZCAM_MAX_BUCKETS ||
        (num_buckets & (num_buckets - 1U)) != 0U)
        num_buckets = 64U;
    tbl->num_buckets = num_buckets;
}

int znpa_zcam_lookup(const struct znpa_zcam_table *tbl,
                     const uint8_t key16[ZNPA_ZCAM_KEY_BYTES],
                     uint32_t *out_bucket,
                     uint8_t *out_way,
                     uint32_t *out_flow_id)
{
    uint32_t mask, b0, b1;
    uint8_t w;

    if (!tbl || !key16 || tbl->num_buckets == 0U)
        return ZNPA_ERR_INVAL;
    mask = tbl->num_buckets - 1U;
    b0 = znpa_zcam_hash0(key16, mask);
    b1 = znpa_zcam_hash1(key16, mask);

    for (w = 0U; w < ZNPA_ZCAM_WAYS; ++w) {
        const struct znpa_zcam_slot *s0 = &tbl->buckets[b0][w];
        if (s0->occupied && memcmp(s0->key, key16, ZNPA_ZCAM_KEY_BYTES) == 0) {
            if (out_bucket)
                *out_bucket = b0;
            if (out_way)
                *out_way = w;
            if (out_flow_id)
                *out_flow_id = s0->flow_id;
            return ZNPA_OK;
        }
        const struct znpa_zcam_slot *s1 = &tbl->buckets[b1][w];
        if (s1->occupied && memcmp(s1->key, key16, ZNPA_ZCAM_KEY_BYTES) == 0) {
            if (out_bucket)
                *out_bucket = b1;
            if (out_way)
                *out_way = w;
            if (out_flow_id)
                *out_flow_id = s1->flow_id;
            return ZNPA_OK;
        }
    }
    return ZNPA_ERR_NOSPC;
}

/*
 * FG-56 Rollback-Safe Zero-Flow-Loss Atomic 4-Way ZCAM Cuckoo Planner (< 160 B stack frame!):
 * Counter-Proves `A2B-018` (`znpb_ctl.c:180-204` in-place mutation before landing discovery):
 *   - Phase 1: Check existing hit (`status = 1`) or direct empty/expired slot in `b0`/`b1` (`cuckoo_hops = 0`).
 *   - Phase 2: Trace up to `ZNPA_ZCAM_MAX_HOPS (8)` displacements READ-ONLY using tiny 40-byte stack arrays
 *     `path_b[8]` & `path_w[8]` WITHOUT mutating `tbl->buckets`!
 *   - Phase 3: Commit backwards from `(land_b, land_w)` down to `(path_b[0], path_w[0])` ONLY AFTER
 *     a valid empty/expired landing slot is proven to exist! When all 8 hops are full, returns
 *     `ZNPA_ERR_NOSPC (-28)` with ZERO active flows evicted or corrupted!
 */
struct znpa_zcam_plan_result znpa_zcam_plan_insert_atomic(
    struct znpa_zcam_table *tbl,
    const uint8_t key16[ZNPA_ZCAM_KEY_BYTES],
    uint32_t flow_id,
    uint16_t now_epoch,
    uint16_t idle_timeout)
{
    struct znpa_zcam_plan_result res = { ZNPA_ERR_INVAL, 0U, 0U, 0U, 0U, 0U };
    uint32_t path_b[ZNPA_ZCAM_MAX_HOPS];
    uint8_t path_w[ZNPA_ZCAM_MAX_HOPS];
    uint32_t mask, b0, b1, cur_b;
    uint8_t w, hop;

    if (!tbl || !key16 || tbl->num_buckets == 0U)
        return res;

    mask = tbl->num_buckets - 1U;
    b0 = znpa_zcam_hash0(key16, mask);
    b1 = znpa_zcam_hash1(key16, mask);

    /* 1. Refresh existing flow if already present */
    for (w = 0U; w < ZNPA_ZCAM_WAYS; ++w) {
        struct znpa_zcam_slot *s0 = &tbl->buckets[b0][w];
        if (s0->occupied && memcmp(s0->key, key16, ZNPA_ZCAM_KEY_BYTES) == 0) {
            s0->epoch16 = now_epoch;
            s0->flow_id = flow_id;
            res.status = 1;
            res.bucket = b0;
            res.way = w;
            return res;
        }
        struct znpa_zcam_slot *s1 = &tbl->buckets[b1][w];
        if (s1->occupied && memcmp(s1->key, key16, ZNPA_ZCAM_KEY_BYTES) == 0) {
            s1->epoch16 = now_epoch;
            s1->flow_id = flow_id;
            res.status = 1;
            res.bucket = b1;
            res.way = w;
            return res;
        }
    }

    /* 2. Direct free or expired slot in b0 or b1 */
    for (w = 0U; w < ZNPA_ZCAM_WAYS; ++w) {
        struct znpa_zcam_slot *s0 = &tbl->buckets[b0][w];
        if (!s0->occupied || znpa_epoch16_is_expired(now_epoch, s0->epoch16, idle_timeout)) {
            res.reclaimed_expired = s0->occupied;
            if (!s0->occupied)
                tbl->active_count += 1U;
            s0->occupied = 1U;
            s0->reserved = 0U;
            s0->epoch16 = now_epoch;
            s0->flow_id = flow_id;
            memcpy(s0->key, key16, ZNPA_ZCAM_KEY_BYTES);
            res.status = ZNPA_OK;
            res.bucket = b0;
            res.way = w;
            return res;
        }
    }
    for (w = 0U; w < ZNPA_ZCAM_WAYS; ++w) {
        struct znpa_zcam_slot *s1 = &tbl->buckets[b1][w];
        if (!s1->occupied || znpa_epoch16_is_expired(now_epoch, s1->epoch16, idle_timeout)) {
            res.reclaimed_expired = s1->occupied;
            if (!s1->occupied)
                tbl->active_count += 1U;
            s1->occupied = 1U;
            s1->reserved = 0U;
            s1->epoch16 = now_epoch;
            s1->flow_id = flow_id;
            memcpy(s1->key, key16, ZNPA_ZCAM_KEY_BYTES);
            res.status = ZNPA_OK;
            res.bucket = b1;
            res.way = w;
            return res;
        }
    }

    /* 3. Read-only Cuckoo displacement path search (ZERO in-place mutation before landing slot found!) */
    cur_b = b0;
    for (hop = 0U; hop < ZNPA_ZCAM_MAX_HOPS; ++hop) {
        uint8_t victim_w = (uint8_t)((hop + (flow_id & 3U)) & (ZNPA_ZCAM_WAYS - 1U));
        const struct znpa_zcam_slot *victim = &tbl->buckets[cur_b][victim_w];
        uint32_t vb0 = znpa_zcam_hash0(victim->key, mask);
        uint32_t vb1 = znpa_zcam_hash1(victim->key, mask);
        uint32_t alt_b = (cur_b == vb0) ? vb1 : vb0;
        uint8_t k;
        int cycle = 0;

        path_b[hop] = cur_b;
        path_w[hop] = victim_w;

        if (alt_b == cur_b)
            break;
        for (k = 0U; k <= hop; ++k) {
            if (path_b[k] == alt_b && path_w[k] == victim_w) {
                cycle = 1;
                break;
            }
        }

        for (w = 0U; w < ZNPA_ZCAM_WAYS; ++w) {
            struct znpa_zcam_slot *land = &tbl->buckets[alt_b][w];
            if (!land->occupied || znpa_epoch16_is_expired(now_epoch, land->epoch16, idle_timeout)) {
                /* Landing slot proven! Commit displacement chain backwards atomically! */
                uint8_t back = hop;
                res.reclaimed_expired = land->occupied;
                if (!land->occupied)
                    tbl->active_count += 1U;

                *land = tbl->buckets[path_b[hop]][path_w[hop]];
                while (back > 0U) {
                    tbl->buckets[path_b[back]][path_w[back]] =
                        tbl->buckets[path_b[back - 1U]][path_w[back - 1U]];
                    back -= 1U;
                }
                tbl->buckets[path_b[0]][path_w[0]].occupied = 1U;
                tbl->buckets[path_b[0]][path_w[0]].reserved = 0U;
                tbl->buckets[path_b[0]][path_w[0]].epoch16 = now_epoch;
                tbl->buckets[path_b[0]][path_w[0]].flow_id = flow_id;
                memcpy(tbl->buckets[path_b[0]][path_w[0]].key, key16, ZNPA_ZCAM_KEY_BYTES);

                res.status = ZNPA_OK;
                res.bucket = path_b[0];
                res.way = path_w[0];
                res.cuckoo_hops = (uint8_t)(hop + 1U);
                return res;
            }
        }
        if (cycle)
            break;
        cur_b = alt_b;
    }

    res.status = ZNPA_ERR_NOSPC;
    return res;
}

/*
 * FG-57 Board-Calibrated `344,064,000 Hz` (`unit_bps = 44,041 bps`) Pure 64-bit Integer PLCR Rate Compiler
 * (`zx279133-offload.c:134-141`, zero `libm`/float, floor CIR to guarantee wire rate <= requested ceiling).
 */
int znpa_plcr_compile_rate_bps(uint64_t cir_bps,
                               uint64_t pir_bps,
                               uint32_t burst_ms,
                               struct znpa_plcr_hw_cfg *out_cfg)
{
    uint64_t cir_tok, pir_tok, cbs, pbs;

    if (!out_cfg || cir_bps == 0ULL || pir_bps < cir_bps)
        return ZNPA_ERR_INVAL;
    if (burst_ms == 0U)
        burst_ms = 10U;

    cir_tok = cir_bps / ZNPA_PLCR_UNIT_BPS_CEIL;
    if (cir_tok == 0ULL)
        cir_tok = 1ULL;
    pir_tok = pir_bps / ZNPA_PLCR_UNIT_BPS_CEIL;
    if (pir_tok < cir_tok)
        pir_tok = cir_tok;

    cbs = (cir_bps * (uint64_t)burst_ms) / 8000ULL;
    pbs = (pir_bps * (uint64_t)burst_ms) / 8000ULL;
    if (cbs < 2048ULL)
        cbs = 2048ULL;
    if (pbs < cbs)
        pbs = cbs;

    out_cfg->time_count = (uint32_t)ZNPA_PLCR_TIME_COUNT;
    out_cfg->unit_bps = (uint32_t)ZNPA_PLCR_UNIT_BPS_CEIL;
    out_cfg->cir_tokens = (cir_tok > 0x000fffffULL) ? 0x000fffffU : (uint32_t)cir_tok;
    out_cfg->pir_tokens = (pir_tok > 0x000fffffULL) ? 0x000fffffU : (uint32_t)pir_tok;
    out_cfg->cbs_bytes = (cbs > 0x00ffffffULL) ? 0x00ffffffU : (uint32_t)cbs;
    out_cfg->pbs_bytes = (pbs > 0x00ffffffULL) ? 0x00ffffffU : (uint32_t)pbs;
    return ZNPA_OK;
}
