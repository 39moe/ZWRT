/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Scheme-A Pure-C11 Zero-libm `< 512 B`-Stack ZFP 5.0 Control/Data-Plane Implementation (`znpa_zfp5.c`)
 * Strict compiler flags: `-std=c11 -Wall -Wextra -Werror -pedantic -Wframe-larger-than=512`.
 */
#include "znpa_zfp5.h"
#include <string.h>

/* =========================================================================
 * 1. FG-67: Two-Level Paired-Gen4 SE Pool (`Leaf-First/Root-Last` Publish,
 *    `Root-First + Shared 2us Drain` Batch Teardown, `Disarm-First` Policer)
 * ========================================================================= */

int znpa_zfp5_pool_init(struct znpa_zfp5_ext_pool *pool, uint16_t capacity)
{
    if (!pool || capacity == 0U || capacity > ZNPA_ZFP5_MAX_EXT_SLOTS)
        return ZNPA_ERR_INVAL;

    memset(pool, 0, sizeof(*pool));
    pool->capacity = capacity;
    return ZNPA_OK;
}

int znpa_zfp5_flow_publish(struct znpa_zfp5_ext_pool *pool,
                           const struct znpa_zfp5_se_hal *hal,
                           uint32_t flow_id,
                           uint8_t type3,
                           uint32_t payload24,
                           const uint32_t extra_words3[3],
                           uint8_t plcr_en,
                           uint16_t *out_slot_idx,
                           uint8_t *out_gen4)
{
    uint16_t cap;
    uint16_t chosen = 0xffffU;
    uint8_t gen4;
    uint32_t w4[4];

    if (!pool || !out_slot_idx || !out_gen4 || pool->capacity == 0U || type3 > 7U ||
        (payload24 & ~ZNP_ZFP5_EXT_W0_PAYLOAD24_MASK) != 0U)
        return ZNPA_ERR_INVAL;

    cap = pool->capacity;
    if (pool->active_count >= cap)
        return ZNPA_ERR_NOSPC;

    /* Rotating cursor `(alloc_cursor + step) % cap` maximizes 4-bit GEN4 cooldown distance */
    for (uint16_t step = 0U; step < cap; ++step) {
        uint16_t idx = (uint16_t)((((uint32_t)pool->alloc_cursor) + (uint32_t)step) % (uint32_t)cap);
        if (!pool->in_use[idx] && !pool->root_live[idx]) {
            chosen = idx;
            pool->alloc_cursor = (uint16_t)(((uint32_t)idx + 1U) % (uint32_t)cap);
            break;
        }
    }
    if (chosen == 0xffffU)
        return ZNPA_ERR_NOSPC;

    if (!pool->gen4_seeded[chosen]) {
        /* First allocation avoids GEN4=0 too, though bit-31 VALID=1 already guards cold-boot 0 */
        gen4 = 1U;
        pool->gen4_seeded[chosen] = 1U;
    } else {
        gen4 = (uint8_t)((pool->last_gen4[chosen] + 1U) & 0x0fU);
    }

    w4[0] = znp_zfp5_pack_paired_gen_w0(type3, gen4, payload24);
    if (extra_words3) {
        w4[1] = extra_words3[0];
        w4[2] = extra_words3[1];
        w4[3] = extra_words3[2];
    } else {
        w4[1] = 0U;
        w4[2] = 0U;
        w4[3] = 0U;
    }

    /* Step 1 (LEAF-FIRST): Write Level-2 Extended ERAM entry BEFORE publishing ZCAM root! */
    if (hal && hal->eram_write128) {
        int rc = hal->eram_write128(hal->ctx, chosen, w4);
        if (rc != 0)
            return rc;
    }
    memcpy(pool->eram_words[chosen], w4, sizeof(w4));
    pool->leaf_writes += 1U;

    /* Verify invariant: leaf bit-31 VALID MUST be 1 before root is armed */
    if ((pool->eram_words[chosen][0] & (uint32_t)ZNP_ZFP5_EXT_W0_VALID_BIT) == 0U) {
        pool->order_violations += 1U;
        return ZNPA_ERR_IO;
    }

    /* Step 2 (ROOT-LAST): Publish Level-1 ZCAM `{slot_idx, type3, gen4}` pointer */
    if (hal && hal->zcam_write_root) {
        int rc = hal->zcam_write_root(hal->ctx, flow_id, chosen, type3, gen4,
                                      (uint8_t)(plcr_en ? 1U : 0U));
        if (rc != 0) {
            memset(pool->eram_words[chosen], 0, sizeof(w4));
            if (hal->eram_write128)
                (void)hal->eram_write128(hal->ctx, chosen, pool->eram_words[chosen]);
            return rc;
        }
    }

    pool->in_use[chosen] = 1U;
    pool->last_gen4[chosen] = gen4;
    pool->root_live[chosen] = 1U;
    pool->plcr_armed[chosen] = (uint8_t)(plcr_en ? 1U : 0U);
    pool->owner_flow_id[chosen] = flow_id;
    pool->active_count += 1U;
    pool->root_writes += 1U;

    *out_slot_idx = chosen;
    *out_gen4 = gen4;
    return ZNPA_OK;
}

int znpa_zfp5_flow_teardown_batch(struct znpa_zfp5_ext_pool *pool,
                                  const struct znpa_zfp5_se_hal *hal,
                                  const uint16_t *slot_indices,
                                  size_t count)
{
    uint32_t zero4[4] = { 0U, 0U, 0U, 0U };

    if (!pool || (!slot_indices && count > 0U) || count > ZNPA_ZFP5_MAX_EXT_SLOTS)
        return ZNPA_ERR_INVAL;
    if (count == 0U)
        return ZNPA_OK;

    for (size_t i = 0U; i < count; ++i) {
        uint16_t idx = slot_indices[i];
        if (idx >= pool->capacity || !pool->in_use[idx])
            return ZNPA_ERR_ENOENT;
    }

    /* Phase 1 (ROOT-FIRST): Clear ALL Level-1 ZCAM roots so new packets stop entering leaves */
    for (size_t i = 0U; i < count; ++i) {
        uint16_t idx = slot_indices[i];
        if (pool->root_live[idx]) {
            if (hal && hal->zcam_clear_root) {
                int rc = hal->zcam_clear_root(hal->ctx, pool->owner_flow_id[idx]);
                if (rc != 0)
                    return rc;
            }
            pool->root_live[idx] = 0U;
            pool->plcr_armed[idx] = 0U;
            pool->root_clears += 1U;
        }
    }

    /* Phase 2 (SHARED 2us DRAIN BARRIER, `> 6 * PPU WCET`):
     * Amortizes 4,000-flow WAN redial teardown into ONE 2..4 us drain instead of 4000 * 10 us!
     */
    if (hal && hal->drain_microthreads_us)
        hal->drain_microthreads_us(hal->ctx, ZNPA_ZFP5_DRAIN_MIN_US, ZNPA_ZFP5_DRAIN_MAX_US);
    pool->drain_barriers += 1U;

    /* Phase 3 (LEAF-CLEAR): Invalidate Level-2 ERAM leaves (`VALID = 0`) while keeping `last_gen4` */
    for (size_t i = 0U; i < count; ++i) {
        uint16_t idx = slot_indices[i];
        if (pool->root_live[idx]) {
            pool->order_violations += 1U;
            return ZNPA_ERR_IO;
        }
        if (pool->in_use[idx]) {
            if (hal && hal->eram_write128) {
                int rc = hal->eram_write128(hal->ctx, idx, zero4);
                if (rc != 0)
                    return rc;
            }
            memset(pool->eram_words[idx], 0, sizeof(zero4));
            pool->in_use[idx] = 0U;
            pool->owner_flow_id[idx] = 0U;
            pool->active_count -= 1U;
            pool->leaf_clears += 1U;
        }
    }

    return ZNPA_OK;
}

int znpa_zfp5_flow_update_policer_disarm_first(struct znpa_zfp5_ext_pool *pool,
                                               const struct znpa_zfp5_se_hal *hal,
                                               uint16_t slot_idx,
                                               uint8_t exp_type3,
                                               const struct znpa_plcr_hw_cfg *new_cfg)
{
    uint32_t fid;
    uint8_t gen4;

    if (!pool || !new_cfg || slot_idx >= pool->capacity || !pool->in_use[slot_idx] ||
        !pool->root_live[slot_idx] || exp_type3 > 7U)
        return ZNPA_ERR_INVAL;

    fid = pool->owner_flow_id[slot_idx];
    gen4 = pool->last_gen4[slot_idx];

    /* 1. DISARM-FIRST: Clear `plcr_en = 0` in root before touching live token-bucket parameters */
    if (pool->plcr_armed[slot_idx]) {
        if (hal && hal->zcam_write_root) {
            int rc = hal->zcam_write_root(hal->ctx, fid, slot_idx, exp_type3, gen4, 0U);
            if (rc != 0)
                return rc;
        }
        pool->plcr_armed[slot_idx] = 0U;
        pool->root_writes += 1U;

        if (hal && hal->drain_microthreads_us)
            hal->drain_microthreads_us(hal->ctx, ZNPA_ZFP5_DRAIN_MIN_US, ZNPA_ZFP5_DRAIN_MAX_US);
        pool->drain_barriers += 1U;
    }

    /* 2. Reprogram hardware Policer profile while disarmed (`plcr_armed == 0`) */
    if (pool->plcr_armed[slot_idx] != 0U) {
        pool->order_violations += 1U;
        return ZNPA_ERR_IO;
    }
    if (hal && hal->plcr_program_profile) {
        int rc = hal->plcr_program_profile(hal->ctx, fid, new_cfg);
        if (rc != 0)
            return rc;
    }
    pool->plcr_shadow[slot_idx] = *new_cfg;

    /* 3. Re-arm `plcr_en = 1` */
    if (hal && hal->zcam_write_root) {
        int rc = hal->zcam_write_root(hal->ctx, fid, slot_idx, exp_type3, gen4, 1U);
        if (rc != 0)
            return rc;
    }
    pool->plcr_armed[slot_idx] = 1U;
    pool->root_writes += 1U;
    return ZNPA_OK;
}

int znpa_zfp5_sim_lookup(const struct znpa_zfp5_ext_pool *pool,
                         uint16_t slot_idx,
                         uint8_t exp_type3,
                         uint8_t exp_gen4,
                         uint32_t *out_payload24)
{
    uint32_t w0;

    if (!pool || !out_payload24 || slot_idx >= pool->capacity || exp_type3 > 7U || exp_gen4 > 15U)
        return ZNPA_ERR_INVAL;

    w0 = pool->eram_words[slot_idx][0];
    if (!znp_zfp5_paired_gen_matches(w0, exp_type3, exp_gen4)) {
        *out_payload24 = 0U;
        return ZNPA_ERR_ENOENT;
    }
    *out_payload24 = w0 & ZNP_ZFP5_EXT_W0_PAYLOAD24_MASK;
    return ZNPA_OK;
}

/* =========================================================================
 * 2. FG-66 (`V-02`): Encapsulation `L2_off` Headroom & `mtu_limit14` Gate
 * ========================================================================= */

int znpa_zfp5_check_encap_bounds(uint8_t l2_off,
                                 uint16_t pkt_len14,
                                 uint8_t delta_bytes,
                                 uint16_t mtu_limit14,
                                 struct znpa_zfp5_encap_decision *out_dec)
{
    if (!out_dec || delta_bytes == 0U || delta_bytes > 128U ||
        pkt_len14 > 0x3fffU || mtu_limit14 == 0U || mtu_limit14 > 0x3fffU)
        return ZNPA_ERR_INVAL;

    if (l2_off < delta_bytes ||
        ((uint32_t)pkt_len14 + (uint32_t)delta_bytes) > (uint32_t)mtu_limit14) {
        out_dec->action = ZNPA_ENCAP_ACTION_PUNT_CPU;
        out_dec->new_l2_off = l2_off;
        out_dec->new_pkt_len = pkt_len14;
        out_dec->dst_port = ZNPA_ENCAP_PUNT_DST_PORT;
        out_dec->pad0 = 0U;
        out_dec->qid = ZNPA_ENCAP_PUNT_QID;
        return ZNPA_ERR_MSGSIZE;
    }

    out_dec->action = ZNPA_ENCAP_ACTION_HW_ENCAP;
    out_dec->new_l2_off = (uint8_t)(l2_off - delta_bytes);
    out_dec->new_pkt_len = (uint16_t)(pkt_len14 + (uint16_t)delta_bytes);
    out_dec->dst_port = 0U;
    out_dec->pad0 = 0U;
    out_dec->qid = 0U;
    return ZNPA_OK;
}

/* =========================================================================
 * 3. FG-69 (`V-03`): 64-Bit `FAST_STAT` (`SDT 0x1d`, Base `0x9081`) Reader
 * ========================================================================= */

void znpa_fast_stat_hw_indices(uint32_t flow_id,
                               uint32_t *out_pkt_index,
                               uint32_t *out_byte_index)
{
    if (out_pkt_index)
        *out_pkt_index = 2U * flow_id;
    if (out_byte_index)
        *out_byte_index = 2U * flow_id + 1U;
}

uint64_t znpa_fast_stat_unpack_read64(const uint32_t hw_data[4])
{
    if (!hw_data)
        return 0ULL;
    return (((uint64_t)hw_data[3]) << 32U) | ((uint64_t)hw_data[2]);
}

int znpa_fast_stat_read_delta(uint64_t hw_pkts,
                              uint64_t hw_bytes,
                              uint64_t *base_pkts,
                              uint64_t *base_bytes,
                              uint64_t *out_delta_pkts,
                              uint64_t *out_delta_bytes)
{
    if (!base_pkts || !base_bytes || !out_delta_pkts || !out_delta_bytes)
        return ZNPA_ERR_INVAL;

    /* Reject SE soft-reset / counter clear (`hw_cur < base`) instead of wrapping to ~18.4 EB! */
    if (hw_pkts < *base_pkts || hw_bytes < *base_bytes) {
        *out_delta_pkts = 0ULL;
        *out_delta_bytes = 0ULL;
        return ZNPA_ERR_IO;
    }

    *out_delta_pkts = hw_pkts - *base_pkts;
    *out_delta_bytes = hw_bytes - *base_bytes;
    *base_pkts = hw_pkts;
    *base_bytes = hw_bytes;
    return ZNPA_OK;
}

/* =========================================================================
 * 4. FG-68 (`V-04..05`): MT7916 WOE `0x004c4048` 132/133 Ring & TKPLA Engine
 * ========================================================================= */

static int woe_tok_to_bit(const struct znpa_woe_port_state *st, uint16_t tok, uint16_t *out_bit)
{
    if (tok < st->token_min || tok >= st->token_max_excl)
        return ZNPA_ERR_INVAL;
    if (st->port_id == 0U)
        *out_bit = tok; /* Band 0: 1024..3071 inside 0..4095 */
    else
        *out_bit = (uint16_t)(tok - ZNPA_WOE_BAND1_TOKEN_MIN); /* Band 1: 4096..8191 -> 0..4095 */
    return ZNPA_OK;
}

static int bmap_test(const uint64_t bm[ZNPA_WOE_BITMAP_WORDS], uint16_t bit)
{
    return (int)((bm[bit >> 6U] >> (bit & 63U)) & 1ULL);
}

static void bmap_set(uint64_t bm[ZNPA_WOE_BITMAP_WORDS], uint16_t bit)
{
    bm[bit >> 6U] |= (1ULL << (bit & 63U));
}

static void bmap_clear(uint64_t bm[ZNPA_WOE_BITMAP_WORDS], uint16_t bit)
{
    bm[bit >> 6U] &= ~(1ULL << (bit & 63U));
}

static void woe_fifo_push_free(struct znpa_woe_port_state *st, uint16_t tok)
{
    st->free_fifo[st->free_tail] = tok;
    st->free_tail = (uint16_t)((st->free_tail + 1U) % ZNPA_WOE_MAX_TOKENS_PER_PORT);
    st->free_count += 1U;
}

int znpa_woe_port_init(struct znpa_woe_port_state *st,
                       uint8_t is_zx279132,
                       uint8_t port_id)
{
    if (!st || port_id > 1U)
        return ZNPA_ERR_INVAL;

    memset(st, 0, sizeof(*st));
    st->is_zx279132 = (uint8_t)(is_zx279132 ? 1U : 0U);
    st->port_id = port_id;
    st->dmad1_ctrl = ZNPA_WOE_DEFAULT_DMAD1_CTRL;
    st->tx_ring_depth = ZNPA_WOE_TX_RING_DEPTH;
    st->cpu_ring_depth = ZNPA_WOE_CPU_RING_DEPTH;

    if (port_id == 0U) {
        st->token_min = ZNPA_WOE_BAND0_TOKEN_MIN;
        st->token_max_excl = ZNPA_WOE_BAND0_TOKEN_MAX_EXCL;
    } else {
        st->token_min = ZNPA_WOE_BAND1_TOKEN_MIN;
        st->token_max_excl = ZNPA_WOE_BAND1_TOKEN_MAX_EXCL;
    }
    st->token_cap = (uint16_t)(st->token_max_excl - st->token_min);

    for (uint16_t t = st->token_min; t < st->token_max_excl; ++t)
        woe_fifo_push_free(st, t);

    return ZNPA_OK;
}

uint16_t znpa_woe_tx_ring_used(const struct znpa_woe_port_state *st)
{
    if (!st || st->tx_ring_depth == 0U)
        return 0U;
    return (uint16_t)((st->tx_wr + st->tx_ring_depth - st->tx_rd) % st->tx_ring_depth);
}

int znpa_woe_tx_ring_push(struct znpa_woe_port_state *st, uint16_t *out_slot)
{
    uint16_t next_wr;

    if (!st || !out_slot || st->tx_ring_depth < 2U)
        return ZNPA_ERR_INVAL;

    /* 1-sentinel full check: max active descriptors = `tx_ring_depth - 1` (`2047`) */
    next_wr = (uint16_t)((st->tx_wr + 1U) % st->tx_ring_depth);
    if (next_wr == st->tx_rd)
        return ZNPA_ERR_NOSPC;

    *out_slot = st->tx_wr;
    st->tx_wr = next_wr;
    return ZNPA_OK;
}

int znpa_woe_tx_ring_pop(struct znpa_woe_port_state *st)
{
    if (!st || st->tx_ring_depth < 2U)
        return ZNPA_ERR_INVAL;
    if (st->tx_rd == st->tx_wr)
        return ZNPA_ERR_ENOENT;
    st->tx_rd = (uint16_t)((st->tx_rd + 1U) % st->tx_ring_depth);
    return ZNPA_OK;
}

int znpa_woe_cpu_dmad_submit(struct znpa_woe_port_state *st, uint16_t *out_wr_slot)
{
    uint16_t next_wr;

    if (!st || !out_wr_slot || st->cpu_ring_depth < 2U)
        return ZNPA_ERR_INVAL;

    next_wr = (uint16_t)((st->cpu_hw_wr + 1U) % st->cpu_ring_depth);
    if (st->is_zx279132) {
        /* ZX279132 single-slot CPU-DMAD lockstep (`zx279133-woe.c`): require `hw_rd == hw_wr`! */
        if (st->cpu_hw_rd != st->cpu_hw_wr) {
            st->cpu_dmad_ready_wr = next_wr;
            st->cpu_ready_latched = 1U;
            return ZNPA_ERR_BUSY;
        }
    } else if (next_wr == st->cpu_hw_rd) {
        return ZNPA_ERR_NOSPC;
    }

    *out_wr_slot = st->cpu_hw_wr;
    st->cpu_hw_wr = next_wr;
    st->cpu_ready_latched = 0U;
    return ZNPA_OK;
}

int znpa_woe_cpu_dmad_hw_consume(struct znpa_woe_port_state *st)
{
    if (!st || st->cpu_ring_depth < 2U)
        return ZNPA_ERR_INVAL;
    if (st->cpu_hw_rd == st->cpu_hw_wr)
        return ZNPA_ERR_ENOENT;
    st->cpu_hw_rd = (uint16_t)((st->cpu_hw_rd + 1U) % st->cpu_ring_depth);
    return ZNPA_OK;
}

int znpa_woe_alloc_token(struct znpa_woe_port_state *st, uint16_t *out_token)
{
    uint16_t tok;
    uint16_t bit = 0U;

    if (!st || !out_token)
        return ZNPA_ERR_INVAL;
    if (st->free_count == 0U)
        return ZNPA_ERR_NOSPC;

    tok = st->free_fifo[st->free_head];
    st->free_head = (uint16_t)((st->free_head + 1U) % ZNPA_WOE_MAX_TOKENS_PER_PORT);
    st->free_count -= 1U;

    if (woe_tok_to_bit(st, tok, &bit) != ZNPA_OK || bmap_test(st->token_in_flight, bit))
        return ZNPA_ERR_IO;

    bmap_set(st->token_in_flight, bit);
    if (st->is_zx279132)
        bmap_set(st->token_pa_valid, bit);
    else
        bmap_clear(st->token_pa_valid, bit); /* ZX279133 awaits TKPLA 2 KiB PA attachment */
    bmap_clear(st->deferred_free_bitmap, bit);
    st->in_flight_count += 1U;
    *out_token = tok;
    return ZNPA_OK;
}

int znpa_woe_bind_tkpla_pa(struct znpa_woe_port_state *st, uint16_t token)
{
    uint16_t bit = 0U;

    if (!st || woe_tok_to_bit(st, token, &bit) != ZNPA_OK)
        return ZNPA_ERR_INVAL;
    if (!bmap_test(st->token_in_flight, bit))
        return ZNPA_ERR_ENOENT;

    bmap_set(st->token_pa_valid, bit);

    /* If MT7916 TX_FREE arrived before TKPLA PA binding finished, complete deferred free now! */
    if (!st->is_zx279132 && bmap_test(st->deferred_free_bitmap, bit)) {
        bmap_clear(st->deferred_free_bitmap, bit);
        bmap_clear(st->token_pa_valid, bit);
        bmap_clear(st->token_in_flight, bit);
        st->deferred_free_count -= 1U;
        st->in_flight_count -= 1U;
        woe_fifo_push_free(st, token);
    }
    return ZNPA_OK;
}

int znpa_woe_on_tx_free(struct znpa_woe_port_state *st, uint16_t token)
{
    uint16_t bit = 0U;

    if (!st || woe_tok_to_bit(st, token, &bit) != ZNPA_OK)
        return ZNPA_ERR_INVAL;

    /* 4096-bit `token_in_flight` duplicate-TX_FREE filter (`dup_free_filtered++`) */
    if (!bmap_test(st->token_in_flight, bit)) {
        st->dup_free_filtered += 1U;
        return ZNPA_ERR_EXIST;
    }

    /* ZX279133 TKPLA guard: NEVER recycle token to free pool before 2 KiB PA is attached! */
    if (!st->is_zx279132 && !bmap_test(st->token_pa_valid, bit)) {
        if (!bmap_test(st->deferred_free_bitmap, bit)) {
            bmap_set(st->deferred_free_bitmap, bit);
            st->deferred_free_count += 1U;
        } else {
            st->dup_free_filtered += 1U;
            return ZNPA_ERR_EXIST;
        }
        return ZNPA_ERR_AGAIN;
    }

    bmap_clear(st->deferred_free_bitmap, bit);
    bmap_clear(st->token_pa_valid, bit);
    bmap_clear(st->token_in_flight, bit);
    st->in_flight_count -= 1U;
    woe_fifo_push_free(st, token);
    return ZNPA_OK;
}
