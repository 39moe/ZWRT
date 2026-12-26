/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_core.h — libnnp Pure-C11 Zero-libm Silicon Control & Table Engine
 *
 * All legacy `libnnp` / `nnp_*` / `SE-DDR` baggage 100% purged in W3-G03.
 * Strictly < 512B stack frame per function (-Wframe-larger-than=512),
 * shared identically between host ASan tests, `nnp-ctl`, and `nnp.ko`.
 */
#ifndef NNP_CORE_H
#define NNP_CORE_H

#include "nnp_format.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Silicon SE PLCR crystal: 336000 * 1024 = 344,064,000 Hz (FG-077) */
#define NNP_PLCR_CLOCK_HZ          344064000ULL
#define NNP_LEG_PLCR_DEFAULT_DIV       62500ULL
#define NNP_PLCR_UNIT_BPS_CEIL     44041ULL

/* ZCAM physical cell geometry (FG-105 / FG-107) */
#define NNP_ZCAM_WAYS              4U
#define NNP_ZCAM_MAX_BUCKETS       1024U
#define NNP_LEG_ZCAM_MAX_CUCKOO_HOPS   8U
#define NNP_ZCAM_MAX_KEY_BYTES     44U  /* Max 4B-aligned key fitting 64B cell with 16B val + 1B tag (FG-W3-011) */
#define NNP_ZCAM_KEYBUF_MAX_BYTES  48U  /* Hardware KeyCopy buffer capacity (12 * 32b) */
#define NNP_ZCAM_TAG_OVERHEAD_B    1U   /* FG-107 mandatory 1B HW tag at cell[cell_bytes-1] */
#define NNP_ZCAM_CELL_MAX_BYTES    64U  /* FG-W3-011: 0x50008..0x50047 16*32b physical ZCAM cell ceiling! */
#define NNP_ZCAM_MISS_WORD         0xc0000000U
#define NNP_ZCAM_VAL0_RSVD_BIT31   0x80000000U /* FG-107: HW clears bit31 on HIT! */

struct nnp_plcr_hw_cfg {
	uint32_t cir_tokens_per_tick;
	uint32_t cbs_bytes;
	uint32_t pir_tokens_per_tick;
	uint32_t pbs_bytes;
	uint32_t tick_div;
};

struct nnp_zcam_slot {
	uint8_t  occupied;
	uint8_t  gen4;
	uint8_t  key_len;
	uint8_t  val_len;
	uint16_t epoch16;
	uint16_t nh_idx;
	uint32_t key_crc32;
	uint8_t  key[NNP_ZCAM_MAX_KEY_BYTES]; /* Logical key bytes */
	uint8_t  hw_key_rw[NNP_ZCAM_MAX_KEY_BYTES]; /* FG-107 RW reversed-32b words */
	uint8_t  val[32];
};

struct nnp_zcam_table {
	uint32_t num_buckets; /* Power of 2 <= NNP_ZCAM_MAX_BUCKETS */
	struct nnp_zcam_slot buckets[NNP_ZCAM_MAX_BUCKETS][NNP_ZCAM_WAYS];
};

struct nnp_zcam_plan_result {
	int      status; /* 0 = inserted, 1 = updated existing, <0 = errno (-ENOSPC/-EINVAL) */
	uint32_t bucket;
	uint8_t  way;
	uint8_t  cuckoo_hops;
	uint8_t  evicted_expired;
	uint16_t evicted_nh_idx;
};

struct nnp_leg_ipv4_flow_spec {
	uint32_t src_ip;
	uint32_t dst_ip;
	uint16_t sport;
	uint16_t dport;
	uint8_t  proto;        /* 6 = TCP, 17 = UDP */
	uint16_t ingress_vid;  /* 12-bit */
	uint32_t new_ip;
	uint16_t new_port;
	uint8_t  is_snat;
	uint8_t  is_dnat;
	uint8_t  dst_hw_port;  /* 1..6 */
	uint8_t  tm_qid;       /* 0..7 */
	uint16_t orig_l3_csum;
	uint16_t orig_l4_csum;
	uint16_t nh_encap_idx; /* 10-bit SDT 4 index */
	uint16_t flow_epoch16;
	uint8_t  active_gen4;
};

struct nnp_ipv6_flow_spec {
	uint32_t sip[4];
	uint32_t dip[4];
	uint16_t sport;
	uint16_t dport;
	uint8_t  next_hdr;      /* 6 = TCP, 17 = UDP */
	uint16_t ingress_vid;
	uint16_t orig_udp_csum; /* RFC 8200: != 0 when next_hdr == 17 */
	uint8_t  dst_hw_port;
	uint8_t  tm_qid;
	uint16_t nh_encap_idx;
	uint8_t  dec_hoplimit;
	uint16_t flow_epoch16;
	uint8_t  active_gen4;
};

/* 1. RFC 1624 / RFC 768 / RFC 8200 Incremental Checksum Calculus */
uint16_t nnp_ones_comp_add16(uint16_t a, uint16_t b);
uint16_t nnp_rfc1624_delta16(const uint16_t *old_words,
			     const uint16_t *new_words,
			     size_t word_count);
uint16_t nnp_rfc1624_apply_l3(uint16_t old_check, uint16_t delta16);
int nnp_rfc1624_apply_udp_af(bool is_ipv6, uint16_t old_udp_check,
			     uint16_t delta16, uint16_t *out_check);

/* 2. Wrap-Around-Safe 16-bit Epoch & Paired 4-bit Gen Aging (FG-W3-036) */
#define NNP_EPOCH16_FUTURE_SKEW_GUARD 0xff00U
bool nnp_epoch16_is_expired(uint16_t now_epoch, uint16_t flow_epoch,
			    uint16_t max_idle_ticks);
bool nnp_flow_paired_gen4_alive(uint8_t entry_gen4, uint8_t active_gen4);

/* 3. Silicon-True ZCAM RW Key Packer & Cycle-Free 8-Hop Dry-Run Cuckoo Planner */
uint32_t nnp_hash_toeplitz32(const uint8_t *buf, size_t len);
int nnp_leg_zcam_pack_key_rw(const uint8_t *logical_key, uint8_t key_bytes,
			 uint8_t row_bytes, uint8_t out_rw_key[NNP_ZCAM_MAX_KEY_BYTES]);
int nnp_zcam_check_val_bit31_clean(const uint8_t *val_bytes, uint8_t row_bytes);
int nnp_zcam_check_val_le_bit31_clean(const uint8_t *val_le, uint8_t row_bytes);
int nnp_zcam_pack_cell(uint8_t zcam_tid, const uint8_t *logical_key,
		       uint8_t key_bytes, const uint8_t *val_le,
		       uint8_t row_bytes,
		       uint8_t out_cell[NNP_ZCAM_CELL_MAX_BYTES],
		       uint8_t *out_zcam_width, size_t *out_cell_bytes);
int nnp_zcam_table_init(struct nnp_zcam_table *tbl, uint32_t num_buckets);
struct nnp_zcam_plan_result nnp_zcam_plan_insert(
	struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	const uint8_t *val_bytes, uint8_t val_len,
	uint16_t nh_idx, uint16_t now_epoch,
	uint16_t idle_timeout, uint8_t active_gen4);
struct nnp_zcam_plan_result nnp_zcam_plan_insert_le(
	struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	const uint8_t *val_le, uint8_t val_len,
	uint16_t nh_idx, uint16_t now_epoch,
	uint16_t idle_timeout, uint8_t active_gen4);
const struct nnp_zcam_slot *nnp_zcam_table_lookup(
	const struct nnp_zcam_table *tbl,
	const uint8_t *logical_key, uint8_t key_len,
	uint16_t now_epoch, uint16_t idle_timeout, uint8_t active_gen4);
uint32_t nnp_zcam_sweep_expired(struct nnp_zcam_table *tbl,
				uint16_t now_epoch, uint16_t idle_timeout,
				uint8_t active_gen4);

/* 4. 344.064 MHz Fixed-Point PLCR Rate Compiler (Zero libm, FG-W3-037) */
#define NNP_PLCR_MAX_BURST_MS      60000U
int nnp_plcr_compile_rate_kbps(uint32_t cir_kbps, uint32_t pir_kbps,
			       uint32_t burst_ms,
			       struct nnp_plcr_hw_cfg *out_cfg);

/* 5. Silicon-True Flow Tuple Compilers (ZCAM BIT(31)==0 clean + RW key!) */
int nnp_compile_ipv4_nat_flow(const struct nnp_leg_ipv4_flow_spec *spec,
			      uint8_t out_logical_key16[16],
			      uint8_t out_rw_key16[16],
			      uint8_t out_val32[32]);
int nnp_compile_ipv6_flow(const struct nnp_ipv6_flow_spec *spec,
			  uint8_t out_logical_key32[32],
			  uint8_t out_rw_key32[32],
			  uint8_t out_val16[16]);

/* 6. 0x88b5 Echo Probe Synthesizer */
int nnp_gen_88b5_probe_frame(const uint8_t dmac[6], const uint8_t smac[6],
			     uint16_t probe_id, uint32_t seq_no,
			     uint8_t out_frame[64]);


/* === W3-G64: FG-131 TM/SSCH Port Mapping & PLCR SDT 26 Control Plane === */
#define NNP_TM_UNI_HW_PORT_MIN       1U
#define NNP_TM_UNI_HW_PORT_MAX       6U
#define NNP_TM_PON_USCH_HW_PORT      6U
#define NNP_SSCH_NUM_PORTS           8U
#define NNP_SSCH_QUEUES_PER_PORT     8U
#define NNP_SSCH_UNSHAPED_FILL       0x1fffffffU
#define NNP_SSCH_UNSHAPED_MAX        0x001fffffU
#define NNP_SSCH_DEFAULT_CLK_HZ      416666666U
#define NNP_SSCH_DEFAULT_FILL_TICKS  0x00000400U
#define NNP_SSCH_DEFAULT_SPEND_BYTE  333U
#define NNP_SSCH_Q6_EF_SP_MASK       0x40U

#define NNP_PLCR_PPS_BASE_OFFSET     0x00058000U
#define NNP_PLCR_ERAM_BASE_ZX279133  40960U
#define NNP_PLCR_ERAM_BASE_ZX279132  45056U
#define NNP_PLCR_MAX_METER_ID        4095U

int nnp_tm_uni_hw_port_to_ssch(uint8_t uni_hw_port, uint8_t *out_ssch_port);
int nnp_tm_uni_queue_to_ssch_qidx(uint8_t uni_hw_port, uint8_t qid,
				  uint8_t *out_qidx);
int nnp_tm_update_ssch_mode_regs(uint8_t uni_hw_port, uint8_t sp_mask8,
				 uint32_t *inout_mode0, uint32_t *inout_mode1);
int nnp_tm_compile_ssch_shaper_kbps(uint32_t rate_kbps, uint32_t spend_byte,
				    uint32_t clk_hz, uint32_t fill_ticks,
				    uint32_t *out_fill, uint32_t *out_max_bkt);
int nnp_plcr_resolve_eram_index(bool is_zx279132, uint16_t meter_id,
				uint32_t *out_eram_idx);
int nnp_plcr_encode_eram_entry(uint32_t cir_kbps, uint32_t pir_kbps,
			       uint32_t burst_ms, uint32_t out_words[4]);

#ifdef __cplusplus
}
#endif

#endif /* NNP_CORE_H */
