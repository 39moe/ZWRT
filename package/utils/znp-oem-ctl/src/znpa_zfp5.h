/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Scheme-A Pure-C11 Zero-libm `< 512 B`-Stack ZFP 5.0 Control/Data-Plane Integration Library
 * (`znpa_zfp5`: Two-Level Paired-Gen4 SE Lifecycle, V-02 Encap Gate, V-03 64-bit FAST_STAT,
 *  and V-04/V-05 MT7916 WOE 132/133 Ring & TKPLA Token Conservation).
 *
 * Anchored directly to Slot C `linux-7.3.8/drivers/net/ethernet/zte/{zx279133-np.c,zx279133-offload.c,zx279133-woe.c}`.
 */
#ifndef ZNPA_ZFP5_H
#define ZNPA_ZFP5_H

#include "znpa_ctl.h"
#include "znp_zfp5_plugins.h"

/* 1. Paired-Generation Extended ERAM (`SDT 0x2c` / `ZNP2` 2-level SE) Constants (`FG-67`) */
#define ZNPA_ZFP5_MAX_EXT_SLOTS          4096U
#define ZNPA_ZFP5_DRAIN_MIN_US           2U
#define ZNPA_ZFP5_DRAIN_MAX_US           4U

/* 2. Encapsulation Headroom & CPU Punt Constants (`FG-66` / `V-02`) */
#define ZNPA_ENCAP_DEFAULT_L2_OFF        0x80U  /* 128 B default DMA headroom at meta+20 */
#define ZNPA_ENCAP_PUNT_DST_PORT         0x0fU  /* CPU port */
#define ZNPA_ENCAP_PUNT_QID              0x19aU /* OEM exception CPU queue */
#define ZNPA_ENCAP_ACTION_HW_ENCAP       0U
#define ZNPA_ENCAP_ACTION_PUNT_CPU       1U

/* 3. Hardware `FAST_STAT` (`SDT 0x1d`, `zx279133-np.c:3719-3744`) Constants (`FG-69` / `V-03`) */
#define ZNPA_FAST_STAT_SDT_NO            0x1dU
#define ZNPA_FAST_STAT_BASE_BLOCK        0x9081U
#define ZNPA_FAST_STAT_CMD_READ64        0x08000000U

/* 4. MT7916 WOE (`zx279133-woe.c`) Hardware Ring & Dual-Band Token Constants (`FG-68` / `V-04..05`) */
#define ZNPA_WOE_DEFAULT_DMAD1_CTRL      0x004c4048U
#define ZNPA_WOE_TX_RING_DEPTH           2048U
#define ZNPA_WOE_CPU_RING_DEPTH          1024U
#define ZNPA_WOE_MAX_TOKENS_PER_PORT     4096U
#define ZNPA_WOE_BAND0_TOKEN_MIN         1024U
#define ZNPA_WOE_BAND0_TOKEN_MAX_EXCL    3072U  /* 2048 tokens inside 0..4095 */
#define ZNPA_WOE_BAND1_TOKEN_MIN         4096U
#define ZNPA_WOE_BAND1_TOKEN_MAX_EXCL    8192U  /* 4096 tokens inside 4096..8191 */
#define ZNPA_WOE_BITMAP_WORDS            (ZNPA_WOE_MAX_TOKENS_PER_PORT / 64U)

_Static_assert(ZNPA_WOE_BITMAP_WORDS == 64U,
               "FG-68: 4096-token WOE per-port bitmap MUST use 64 x uint64_t words");

struct znpa_zfp5_se_hal {
    void *ctx;
    int (*eram_write128)(void *ctx, uint16_t slot_idx, const uint32_t words4[4]);
    int (*zcam_write_root)(void *ctx, uint32_t flow_id, uint16_t slot_idx,
                           uint8_t exp_type3, uint8_t exp_gen4, uint8_t plcr_en);
    int (*zcam_clear_root)(void *ctx, uint32_t flow_id);
    int (*plcr_program_profile)(void *ctx, uint32_t flow_id,
                                const struct znpa_plcr_hw_cfg *cfg);
    void (*drain_microthreads_us)(void *ctx, uint32_t min_us, uint32_t max_us);
};

/* Caller/static-allocated Two-Level SE Pool (`> 512 B`, NEVER place on stack!) */
struct znpa_zfp5_ext_pool {
    uint16_t capacity;
    uint16_t alloc_cursor;
    uint16_t active_count;
    uint16_t pad0;
    uint32_t leaf_writes;
    uint32_t root_writes;
    uint32_t root_clears;
    uint32_t leaf_clears;
    uint32_t drain_barriers;
    uint32_t order_violations;
    uint8_t  in_use[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint8_t  last_gen4[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint8_t  gen4_seeded[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint8_t  root_live[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint8_t  plcr_armed[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint32_t owner_flow_id[ZNPA_ZFP5_MAX_EXT_SLOTS];
    uint32_t eram_words[ZNPA_ZFP5_MAX_EXT_SLOTS][4];
    struct znpa_plcr_hw_cfg plcr_shadow[ZNPA_ZFP5_MAX_EXT_SLOTS];
};

struct znpa_zfp5_encap_decision {
    uint8_t  action;      /* ZNPA_ENCAP_ACTION_HW_ENCAP or ZNPA_ENCAP_ACTION_PUNT_CPU */
    uint8_t  new_l2_off;
    uint16_t new_pkt_len;
    uint8_t  dst_port;
    uint8_t  pad0;
    uint16_t qid;
};

/* Caller/static-allocated MT7916 WOE Port Ring & Token State (`> 512 B`, NEVER place on stack!) */
struct znpa_woe_port_state {
    uint8_t  is_zx279132;
    uint8_t  port_id;     /* 0 = Band 0 (1024..3071), 1 = Band 1 (4096..8191) */
    uint16_t pad0;
    uint32_t dmad1_ctrl;
    uint16_t tx_ring_depth;
    uint16_t tx_rd;
    uint16_t tx_wr;
    uint16_t cpu_ring_depth;
    uint16_t cpu_hw_rd;
    uint16_t cpu_hw_wr;
    uint16_t cpu_dmad_ready_wr;
    uint8_t  cpu_ready_latched;
    uint8_t  pad1;
    uint16_t token_min;
    uint16_t token_max_excl;
    uint16_t token_cap;
    uint16_t free_head;
    uint16_t free_tail;
    uint16_t free_count;
    uint16_t in_flight_count;
    uint16_t deferred_free_count;
    uint32_t dup_free_filtered;
    uint16_t free_fifo[ZNPA_WOE_MAX_TOKENS_PER_PORT];
    uint64_t token_in_flight[ZNPA_WOE_BITMAP_WORDS];
    uint64_t token_pa_valid[ZNPA_WOE_BITMAP_WORDS];
    uint64_t deferred_free_bitmap[ZNPA_WOE_BITMAP_WORDS];
};

/* --- FG-67: Two-Level Paired-Gen4 SE Pool, Publish, Batch Teardown & Disarm-First Policer --- */
int znpa_zfp5_pool_init(struct znpa_zfp5_ext_pool *pool, uint16_t capacity);

int znpa_zfp5_flow_publish(struct znpa_zfp5_ext_pool *pool,
                           const struct znpa_zfp5_se_hal *hal,
                           uint32_t flow_id,
                           uint8_t type3,
                           uint32_t payload24,
                           const uint32_t extra_words3[3],
                           uint8_t plcr_en,
                           uint16_t *out_slot_idx,
                           uint8_t *out_gen4);

int znpa_zfp5_flow_teardown_batch(struct znpa_zfp5_ext_pool *pool,
                                  const struct znpa_zfp5_se_hal *hal,
                                  const uint16_t *slot_indices,
                                  size_t count);

int znpa_zfp5_flow_update_policer_disarm_first(struct znpa_zfp5_ext_pool *pool,
                                               const struct znpa_zfp5_se_hal *hal,
                                               uint16_t slot_idx,
                                               uint8_t exp_type3,
                                               const struct znpa_plcr_hw_cfg *new_cfg);

int znpa_zfp5_sim_lookup(const struct znpa_zfp5_ext_pool *pool,
                         uint16_t slot_idx,
                         uint8_t exp_type3,
                         uint8_t exp_gen4,
                         uint32_t *out_payload24);

/* --- FG-66 (`V-02`): Encapsulation `L2_off >= delta` Headroom & `pkt_len + delta <= mtu` Gate --- */
int znpa_zfp5_check_encap_bounds(uint8_t l2_off,
                                 uint16_t pkt_len14,
                                 uint8_t delta_bytes,
                                 uint16_t mtu_limit14,
                                 struct znpa_zfp5_encap_decision *out_dec);

/* --- FG-69 (`V-03`): 64-Bit `FAST_STAT` (`SDT 0x1d`, Base `0x9081`) Monotonic Delta Reader --- */
void znpa_fast_stat_hw_indices(uint32_t flow_id,
                               uint32_t *out_pkt_index,
                               uint32_t *out_byte_index);

uint64_t znpa_fast_stat_unpack_read64(const uint32_t hw_data[4]);

int znpa_fast_stat_read_delta(uint64_t hw_pkts,
                              uint64_t hw_bytes,
                              uint64_t *base_pkts,
                              uint64_t *base_bytes,
                              uint64_t *out_delta_pkts,
                              uint64_t *out_delta_bytes);

/* --- FG-68 (`V-04..05`): MT7916 WOE Dual-Chip Ring & TKPLA Token Conservation Engine --- */
int znpa_woe_port_init(struct znpa_woe_port_state *st,
                       uint8_t is_zx279132,
                       uint8_t port_id);

uint16_t znpa_woe_tx_ring_used(const struct znpa_woe_port_state *st);
int znpa_woe_tx_ring_push(struct znpa_woe_port_state *st, uint16_t *out_slot);
int znpa_woe_tx_ring_pop(struct znpa_woe_port_state *st);

int znpa_woe_cpu_dmad_submit(struct znpa_woe_port_state *st, uint16_t *out_wr_slot);
int znpa_woe_cpu_dmad_hw_consume(struct znpa_woe_port_state *st);

int znpa_woe_alloc_token(struct znpa_woe_port_state *st, uint16_t *out_token);
int znpa_woe_bind_tkpla_pa(struct znpa_woe_port_state *st, uint16_t token);
int znpa_woe_on_tx_free(struct znpa_woe_port_state *st, uint16_t token);

#endif /* ZNPA_ZFP5_H */
