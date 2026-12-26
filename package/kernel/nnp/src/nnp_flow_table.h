/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_flow_table.h — Silicon-True NNP Hardware Flow, VLAN/PPPoE Encap,
 * 255-Entry Refcounted SDT 4 Next-Hop & Unified 256-Cell Physical ZCAM Engine
 *
 * Shared identically between host C11 ASan/UBSan tests (`nnp/c11/tests/`) and
 * Slot C bare-metal driver (`nnp.ko`).
 *
 * Covers W3-G23 .. W3-G30 silicon contracts:
 *   - FG-W3-023: `nnp_leg_hw_abi.h` SDT 2/4 exact ABI lock, active caps gate, 0 256b ERAM (`FG-111`)
 *   - FG-W3-024: `SDT 3` IPv6 `32B->16B` (`49B<=64B`), `sip_fold64`, HopLimit<=1, RFC 8200 UDP
 *   - FG-W3-025: VLAN `PUSH/POP/MANGLE` + `PPPoE PUSH` headroom (`L2_off>=0x30`), TPID & RFC 2516 SID gate
 *   - FG-W3-026: Full-tuple 16-bit refcounted `SDT 4` Next-Hop table (`1..255`, zero leak / zero UAF)
 *   - FG-W3-027: Exact `PPS+0x50004` `crc16_rev49(zcam_tid || key_rw) & 0xff` physical 64B cell
 *     ownership & non-overwriting atomic commit/rollback across `SDT 2 / SDT 3 / SDT 4`
 *   - FG-W3-028: Dual-chip `SMMU0_ERAM` physical block & `ZX279132` QMG hole `[12288..20480)` hard gate
 *   - FG-W3-029/030: Port link-down / speed-change flow flush & base/`.nnp` capability-change flush
 */
#ifndef NNP_FLOW_TABLE_H
#define NNP_FLOW_TABLE_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/stddef.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

#include "nnp_hw_abi.h"
#include "nnp_core.h"

#ifdef __cplusplus
extern "C" {
#endif

NNP_LEG_STATIC_ASSERT(NNP_LEG_SDT2_IPV4_FLOW_STORAGE_TYPE == NNP_LEG_STORAGE_ZCAM_HASH,
		  "SDT 2 must be ZCAM_HASH");
NNP_LEG_STATIC_ASSERT(1U + NNP_LEG_SDT2_IPV4_FLOW_KEY_BYTES + NNP_LEG_SDT2_IPV4_FLOW_ROW_BYTES <= 64U,
		  "SDT 2 violates 64B ZCAM cell law");
NNP_LEG_STATIC_ASSERT(NNP_SDT3_IPV6_FLOW_STORAGE_TYPE == NNP_LEG_STORAGE_ZCAM_HASH,
		  "SDT 3 must be ZCAM_HASH");
NNP_LEG_STATIC_ASSERT(1U + NNP_SDT3_IPV6_FLOW_KEY_BYTES + NNP_SDT3_IPV6_FLOW_ROW_BYTES <= 64U,
		  "SDT 3 violates 64B ZCAM cell law");
NNP_LEG_STATIC_ASSERT(NNP_LEG_SDT4_NH_ENCAP_STORAGE_TYPE == NNP_LEG_STORAGE_ZCAM_HASH,
		  "SDT 4 must be ZCAM_HASH (32B ERAM banned by FG-111)");
NNP_LEG_STATIC_ASSERT(1U + NNP_LEG_SDT4_NH_ENCAP_KEY_BYTES + NNP_LEG_SDT4_NH_ENCAP_ROW_BYTES <= 64U,
		  "SDT 4 violates 64B ZCAM cell law");
NNP_LEG_STATIC_ASSERT(NNP_LEG_SDT5_PPPOE_SESS_STORAGE_TYPE == NNP_LEG_STORAGE_ZCAM_HASH,
		  "SDT 5 must be ZCAM_HASH");
NNP_LEG_STATIC_ASSERT(1U + NNP_LEG_SDT5_PPPOE_SESS_KEY_BYTES + NNP_LEG_SDT5_PPPOE_SESS_ROW_BYTES <= 64U,
		  "SDT 5 violates 64B ZCAM cell law");

/* `action_port_nh_gen31` LE32 bitfield layout (SDT 2 & SDT 3 word 0, BIT(31)==0) */
#define NNP_FT_W0_PORT_MASK        0x0000003fU
#define NNP_FT_W0_FLAG_A           (1U << 6)
#define NNP_FT_W0_FLAG_B           (1U << 7)
#define NNP_FT_W0_QID_SHIFT        8U
#define NNP_FT_W0_VLAN_OP_SHIFT    11U
#define NNP_FT_W0_HAS_NH           (1U << 13)
#define NNP_FT_W0_NH_SHIFT         14U
#define NNP_FT_W0_GEN4_SHIFT       24U
#define NNP_FT_W0_SW_VALID         (1U << 30)
#define NNP_FT_W0_ZCAM_HIT_MASK    0x7fffffffU

#define NNP_VLAN_OP_NONE           0U
#define NNP_VLAN_OP_PUSH           1U
#define NNP_VLAN_OP_POP            2U
#define NNP_VLAN_OP_MANGLE         3U

/* SDT 4 `encap_flags_port31` LE32 bitfield (BIT(31)==0 mandatory on ZCAM!) */
#define NNP_NH_F_PORT_MASK         0x0000003fU
#define NNP_NH_F_REWRITE_L2_MAC    (1U << 6)
#define NNP_NH_F_VLAN_PUSH         (1U << 7)
#define NNP_NH_F_VLAN_POP          (1U << 8)
#define NNP_NH_F_VLAN_MANGLE       (1U << 9)
#define NNP_NH_F_PPPOE_PUSH        (1U << 10)
#define NNP_NH_F_QINQ_INNER_PUSH   (1U << 11)
#define NNP_NH_F_PON_UPLINK        (1U << 12)
#define NNP_NH_F_PON_QID9_SHIFT    13U
#define NNP_NH_F_PON_QID9_MASK     (0x1ffU << NNP_NH_F_PON_QID9_SHIFT)
#define NNP_NH_F_SW_VALID          (1U << 30)

/* SDT 5 `wan_port_flags31` LE32 bitfield (`BIT(31)==0` mandatory on ZCAM!) */
#define NNP_PPPOE_SESS_F_WAN_PORT_MASK   0x0000003fU
#define NNP_PPPOE_SESS_F_OUTER_VLAN      (1U << 6)
#define NNP_PPPOE_SESS_F_QINQ            (1U << 7)
#define NNP_PPPOE_SESS_F_LAN_PORT_SHIFT  8U
#define NNP_PPPOE_SESS_F_LAN_PORT_MASK   (0x3fU << NNP_PPPOE_SESS_F_LAN_PORT_SHIFT)
#define NNP_PPPOE_SESS_F_CHAIN_L3        (1U << 14)
#define NNP_PPPOE_SESS_F_EAGER_DECAP_L3  (1U << 15)
#define NNP_PPPOE_SESS_F_SW_VALID        (1U << 30)

/* Inter-anchor `Slot56Scratch` PPPoE session verification tokens (`W3-G67` / `FG-W3-067b`) */
#define NNP_PPPOE_SCRATCH56_DECAP_8B     0x50500100U
#define NNP_PPPOE_SCRATCH56_DECAP_12B    0x50500200U
#define NNP_PPPOE_SCRATCH56_DECAP_16B    0x50500300U
#define NNP_PPPOE_SCRATCH56_SPOOF_MISS   0x5050deadU

/* Silicon BMU L2 headroom bounds (`FG-110` & `FG-133`: default `0x80`, floor `0x30`) */
#define NNP_SILICON_DEFAULT_L2_OFF 0x80U
#define NNP_SILICON_MIN_L2_OFF     0x30U
#define NNP_MAX_QINQ_PPPOE_PUSH_B  16U

#ifdef NNP_BASE_MINIMAL_CAPS
#define NNP_FT_BASE_MINIMAL_MASK   NNP_BASE_MINIMAL_CAPS
#elif defined(NNP_CAP_BASE_MINIMAL)
#define NNP_FT_BASE_MINIMAL_MASK   NNP_CAP_BASE_MINIMAL
#else
#define NNP_FT_BASE_MINIMAL_MASK   0x1ULL
#endif

#ifdef NNP_CAP_PPPOE
#define NNP_FT_CAP_PPPOE_MASK      NNP_CAP_PPPOE
#else
#define NNP_FT_CAP_PPPOE_MASK      (1ULL << 2)
#endif

#define NNP_FT_STORAGE_SEDDR_BANNED 2U

/*
 * Physical ZCAM 64B 4-way bank geometry (`PPS+0x50004` `zblock 0..3` x `zaddr 0..255`):
 *   - zblock 0 & 2: CRC-16-CCITT (poly 0x1021) reverse-49B & 0xff
 *   - zblock 1 & 3: CRC-16-IBM   (poly 0x8005) reverse-49B & 0xff
 *   - slot_id = ((uint16_t)zblock << 8) | zaddr  (range 0..1023)
 */
#define NNP_HW_ZCAM_WAYS           4U
#define NNP_HW_ZCAM_BUCKETS        256U
#define NNP_HW_ZCAM64_CELLS        (NNP_HW_ZCAM_WAYS * NNP_HW_ZCAM_BUCKETS)
#define NNP_FT_MAX_NH_INDEX        255U
#define NNP_FT_MAX_PPPOE_SESS_IDX  127U
#define NNP_FT_CELL_FREE           0U
#define NNP_FT_CELL_FLOW_V4        1U
#define NNP_FT_CELL_FLOW_V6        2U
#define NNP_FT_CELL_NH_SDT4        3U
#define NNP_FT_CELL_PPPOE_SDT5     4U

/* Dual-chip SMMU0 ERAM physical 16B-block boundaries (`FG-105/111` & `FG-W3-028`) */
#define NNP_HW_133_ERAM_START_BLK  12288U
#define NNP_HW_132_ERAM_START_BLK  4096U
#define NNP_HW_132_QMG_HOLE_START  12288U
#define NNP_HW_132_QMG_HOLE_END    20480U
#define NNP_HW_ERAM_LIMIT_BLK      32768U

struct nnp_ft_v4_compile_in {
	uint32_t src_ip;       /* Host order */
	uint32_t dst_ip;       /* Host order */
	uint16_t sport;        /* Host order */
	uint16_t dport;        /* Host order */
	uint8_t  proto;        /* 6 = TCP, 17 = UDP */
	uint8_t  in_ttl;       /* 0 = unspecified, 1 = reject punt (-EOPNOTSUPP) */
	uint16_t ingress_vid;  /* 12-bit */
	uint32_t nat_ip;       /* Host order */
	uint16_t nat_port;     /* Host order */
	uint8_t  is_snat;
	uint8_t  is_dnat;
	uint8_t  dst_hw_port;  /* 0 or 6 for PON, 1..5 for Ethernet */
	uint8_t  tm_qid;       /* 0..7 */
	uint8_t  vlan_op;      /* NNP_VLAN_OP_* */
	uint8_t  active_gen4;  /* 0..15 */
	uint16_t nh_index;     /* 0..255 */
	uint16_t egress_tci;   /* Host order 16-bit TCI */
	uint16_t pppoe_sid;    /* Host order PPPoE session ID */
	uint16_t epoch16;
};

struct nnp_ft_v6_compile_in {
	uint32_t sip[4];       /* Host order 4x32-bit words */
	uint32_t dip[4];       /* Host order 4x32-bit words */
	uint16_t sport;        /* Host order */
	uint16_t dport;        /* Host order */
	uint8_t  next_hdr;     /* 6 = TCP, 17 = UDP */
	uint8_t  in_hoplimit;  /* 0 = unspecified, 1 = reject punt (-EOPNOTSUPP) */
	uint8_t  dec_hoplimit; /* 1 = decrement HopLimit by 1 */
	uint8_t  has_udp_csum; /* 1 = validate orig_udp_csum via RFC 8200 */
	uint16_t orig_udp_csum;/* Host order wire checksum (0x0000 illegal in IPv6!) */
	uint16_t udp_delta16;  /* RFC 1624 L4 delta */
	uint16_t ingress_vid;  /* 12-bit */
	uint8_t  dst_hw_port;  /* 0 or 6 for PON, 1..5 for Ethernet */
	uint8_t  tm_qid;       /* 0..7 */
	uint8_t  vlan_op;      /* NNP_VLAN_OP_* */
	uint8_t  active_gen4;  /* 0..15 */
	uint16_t nh_index;     /* 0..255 */
	uint16_t egress_tci;   /* Host order */
	uint16_t pppoe_sid;    /* Host order */
	uint16_t epoch16;
};

struct nnp_ft_nh_spec {
	uint8_t  dst_hw_port;
	uint8_t  rewrite_mac;
	uint8_t  vlan_op;      /* NNP_VLAN_OP_* */
	uint8_t  pppoe_push;
	uint8_t  qinq_push;    /* W3-G56 (`FG-133`): 1 = push inner 0x8100 C-VLAN + outer S-VLAN */
	uint8_t  pon_uplink;   /* PON uplink GEM/T-CONT metadata enabled */
	uint8_t  dmac[6];
	uint8_t  smac[6];
	uint16_t outer_tpid;   /* Host order (0x8100 or 0x88a8 when PUSH/MANGLE) */
	uint16_t outer_tci;    /* Host order ((prio<<13) | vid12) */
	uint16_t inner_tci;    /* Host order inner 0x8100 C-VLAN TCI when qinq_push==1 */
	uint16_t pppoe_sid;    /* Host order (0x0001..0xfffe when pppoe_push) */
	uint16_t mtu16;        /* Default 1500 (1492 when pppoe_push) */
	uint16_t pon_gem_id;   /* Host order GEM Port-ID / LLID when pon_uplink==1 */
	uint16_t pon_qid9;     /* 9-bit ((tcont<<3)|qid) or ((llid<<4)|qid) */
};

/* Raw L2 action accumulator for TC_SETUP_FT action list normalization (W3-G25 / W3-G56) */
struct nnp_ft_l2_action_acc {
	uint8_t  vlan_push_cnt;
	uint8_t  vlan_pop_cnt;
	uint8_t  vlan_mangle_cnt;
	uint8_t  pppoe_push_cnt;
	uint8_t  rewrite_mac;
	uint8_t  initial_l2_off;/* 0 = silicon default 0x80; else explicit ingress L2 offset */
	uint8_t  dmac[6];
	uint8_t  smac[6];
	uint16_t vlan_proto;   /* Outer VLAN EtherType (0x8100 / 0x88a8) */
	uint16_t vlan_vid;     /* Outer 12-bit VID */
	uint8_t  vlan_prio;    /* Outer 3-bit PCP */
	uint16_t inner_vlan_proto; /* Inner C-VLAN EtherType (must be 0x8100 when vlan_push_cnt==2) */
	uint16_t inner_vlan_vid;   /* Inner 12-bit C-VLAN VID (1..4094 when vlan_push_cnt==2) */
	uint8_t  inner_vlan_prio;  /* Inner 3-bit PCP */
	uint16_t pppoe_sid;    /* Host order */
};

struct nnp_ft_pppoe_sess_spec {
	uint8_t  wan_hw_port;       /* 0..6 (6 on SG350H pon0, 5 on eth WAN) */
	uint8_t  default_lan_port;  /* 0..6 fallback LAN port */
	uint8_t  has_outer_vlan;    /* 1 = outer 802.1Q/802.1ad stripped */
	uint8_t  has_qinq;          /* 1 = QinQ double tag stripped */
	uint8_t  chain_to_l3;       /* 0=standalone fwd, 1=untouched-punt L3 relay, 2=eager-decap L3 relay */
	uint8_t  peer_mac[6];       /* Full 48-bit BRAS peer MAC (non-zero unicast!) */
	uint16_t session_id;        /* Host order 0x0001..0xfffe */
	uint16_t inner_vid16;       /* Host order 0..4094 */
	uint16_t mru16;             /* Default 1492 */
};

/* Hardware ZCAM write/erase callback injected by kernel MMIO or host ASan mock */
typedef int (*nnp_ft_zcam_hw_write_fn)(void *hw_ctx, uint8_t sdt_no,
				       const uint8_t *key_rw,
				       const uint8_t *val_le,
				       bool valid);

struct nnp_leg_nh_slot {
	uint8_t  valid;
	uint8_t  hw_idx8;
	uint16_t hw_slot;
	uint32_t refcnt;
	uint8_t  key_rw4[4];
	struct nnp_ft_nh_spec spec;
};

struct nnp_pppoe_sess_slot {
	uint8_t  valid;
	uint8_t  hw_idx8;
	uint16_t hw_slot;
	uint32_t refcnt;
	uint8_t  key_rw8[8];
	struct nnp_ft_pppoe_sess_spec spec;
};

struct nnp_flow_slot {
	uint64_t cookie;
	uint8_t  occupied;
	uint8_t  is_ipv6;
	uint8_t  gen4;
	uint8_t  key_len;
	uint8_t  in_port;
	uint8_t  out_port;
	uint8_t  has_pppoe;
	uint8_t  hw_idx8;
	uint16_t hw_slot;
	uint16_t nh_idx;
	uint16_t pppoe_sess_idx;
	uint16_t epoch16;
	uint8_t  key_rw[NNP_SDT3_IPV6_FLOW_KEY_BYTES];
};

struct nnp_ft_cell_owner {
	uint8_t  kind;     /* NNP_FT_CELL_* */
	uint16_t slot_idx; /* Flow index 0..1023, NH index 1..255, or PPPoE sess 1..127 */
};

/*
 * Unified Host + Kernel Hardware Flow, Next-Hop & PPPoE Session State Machine:
 * Tracks exact 4-way (4 blocks x 256 addrs = 1024-cell) physical ZCAM ownership
 * (`PPS+0x50004` `zblock=0..3, zcell=0, zaddr=0..255`) across `SDT 2` (IPv4),
 * `SDT 3` (IPv6), `SDT 4` (Next-Hop), and `SDT 5` (PPPoE Session) so zero active
 * entry is ever overwritten!
 */
struct nnp_ft_manager {
	uint8_t  sdt2_tid;
	uint8_t  sdt3_tid;
	uint8_t  sdt4_tid;
	uint8_t  sdt5_tid;
	uint8_t  has_sdt2;
	uint8_t  has_sdt3;
	uint8_t  has_sdt4;
	uint8_t  has_sdt5;
	uint8_t  active_gen4;
	uint8_t  pending_zblock;
	uint8_t  pending_zcell;
	uint8_t  pending_zaddr;
	uint16_t now_epoch16;
	uint16_t idle_timeout_ticks;
	uint32_t active_v4;
	uint32_t active_v6;
	uint32_t active_nh;
	uint32_t active_pppoe_sess;
	uint32_t installed_v4;
	uint32_t installed_v6;
	uint32_t deleted_v4;
	uint32_t deleted_v6;
	uint32_t zcam_hw_writes;
	uint32_t zcam_hw_deletes;
	uint32_t zcam_hw_errors;
	uint32_t collision_fallbacks;
	uint32_t port_flushes;
	uint32_t cap_flushes;
	uint32_t nh_inplace_updates;
	struct nnp_ft_cell_owner cells64[NNP_HW_ZCAM64_CELLS];
	struct nnp_leg_nh_slot nh_slots[NNP_FT_MAX_NH_INDEX + 1U];
	struct nnp_pppoe_sess_slot pppoe_slots[NNP_FT_MAX_PPPOE_SESS_IDX + 1U];
	struct nnp_flow_slot flow_slots[NNP_HW_ZCAM64_CELLS];
};

int nnp_ft_check_offload_caps(uint64_t active_caps_mask,
			      bool is_ipv6,
			      bool has_pppoe_push);

int nnp_ft_validate_sdt_binding(uint8_t sdt_no, uint8_t storage_kind,
				uint8_t key_bytes, uint8_t row_bytes);

/* FG-W3-028: Dual-chip SMMU0 ERAM physical range & QMG hole secondary kernel gate */
int nnp_ft_validate_eram_region(bool is_zx279132, uint8_t row_bytes,
				uint32_t base_blk, uint32_t depth,
				uint32_t *out_blks);

/* FG-W3-025: Normalize & silicon-check L2 MAC/VLAN/PPPoE action combination */
int nnp_ft_compile_l2_encap_actions(const struct nnp_ft_l2_action_acc *acc,
				    uint8_t dst_hw_port,
				    struct nnp_ft_nh_spec *out_nh_spec,
				    bool *out_needs_nh);

/* FG-W3-027 / P2-T2.1: Exact silicon `PPS+0x50004` 4-way CRC-16 reverse-49B bucket slots */
uint16_t nnp_ft_zcam_crc16_rev49_poly(uint8_t zcam_tid, const uint8_t *key_rw,
				      uint8_t key_bytes, uint16_t poly);
uint16_t nnp_ft_zcam_crc16_rev49(uint8_t zcam_tid, const uint8_t *key_rw,
				 uint8_t key_bytes);
uint8_t nnp_ft_zcam_hw_index8(uint8_t zcam_tid, const uint8_t *key_rw,
			      uint8_t key_bytes);
void nnp_ft_zcam_4way_slots(uint8_t zcam_tid, const uint8_t *key_rw,
			    uint8_t key_bytes,
			    uint16_t out_slots[NNP_HW_ZCAM_WAYS]);

int nnp_ft_build_sdt2_ipv4(const struct nnp_ft_v4_compile_in *in,
			   struct nnp_leg_sdt2_ipv4_flow_key *out_key_logical,
			   uint8_t out_key_rw16[16],
			   struct nnp_leg_sdt2_ipv4_flow_val *out_val_le);

int nnp_ft_build_sdt3_ipv6(const struct nnp_ft_v6_compile_in *in,
			   struct nnp_sdt3_ipv6_flow_key *out_key_logical,
			   uint8_t out_key_rw32[32],
			   struct nnp_sdt3_ipv6_flow_val *out_val_le);

int nnp_ft_build_sdt4_nh(uint16_t nh_index,
			 const struct nnp_ft_nh_spec *spec,
			 uint32_t refcnt_shadow,
			 uint8_t out_key_rw4[4],
			 struct nnp_leg_sdt4_nh_encap_val *out_val_le);

int nnp_ft_build_sdt5_pppoe(const struct nnp_ft_pppoe_sess_spec *spec,
			    struct nnp_leg_sdt5_pppoe_sess_key *out_key_logical,
			    uint8_t out_key_rw8[8],
			    struct nnp_leg_sdt5_pppoe_sess_val *out_val_le);

/* Unified Lifecycle & Refcounted Flow/NH/PPPoE Manager APIs (W3-G26..G30, W3-G57) */
void nnp_ft_manager_init(struct nnp_ft_manager *mgr, uint16_t idle_timeout_ticks);
void nnp_ft_manager_bind_sdts(struct nnp_ft_manager *mgr,
			      bool has_sdt2, uint8_t sdt2_tid,
			      bool has_sdt3, uint8_t sdt3_tid,
			      bool has_sdt4, uint8_t sdt4_tid);
void nnp_ft_manager_bind_sdt5(struct nnp_ft_manager *mgr,
			      bool has_sdt5, uint8_t sdt5_tid);
void nnp_ft_manager_bump_aging(struct nnp_ft_manager *mgr, uint16_t epoch_step,
			       bool bump_gen4);

int nnp_ft_manager_acquire_nh(struct nnp_ft_manager *mgr,
			      const struct nnp_ft_nh_spec *spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx,
			      uint16_t *out_nh_idx);
int nnp_ft_manager_release_nh(struct nnp_ft_manager *mgr, uint16_t nh_idx,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

/*
 * W3-G58 (`FG-W3-058` — M12 ZFP4 O(1) Zero-Drop Roam Redir):
 * Atomic single-cell `SDT[4]` Next-Hop hot-update & STA DMAC redirect APIs.
 * `opt_vlan_vid`: `0xffff` = preserve VLAN op/TCI; `0` = strip to untagged;
 * `1..4094` = set single 802.1Q `0x8100` `VLAN_PUSH` VID.
 */
int nnp_ft_manager_update_nh_inplace(struct nnp_ft_manager *mgr,
				     uint16_t nh_idx,
				     const struct nnp_ft_nh_spec *new_spec,
				     nnp_ft_zcam_hw_write_fn hw_write,
				     void *hw_ctx);
int nnp_ft_manager_roam_redirect_dmac(struct nnp_ft_manager *mgr,
				      const uint8_t sta_dmac[6],
				      uint8_t new_dst_hw_port,
				      uint16_t opt_vlan_vid,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx,
				      uint32_t *out_updated_nhs);

int nnp_ft_manager_acquire_pppoe_sess(struct nnp_ft_manager *mgr,
				      const struct nnp_ft_pppoe_sess_spec *spec,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx, uint16_t *out_sess_idx);
int nnp_ft_manager_release_pppoe_sess(struct nnp_ft_manager *mgr,
				      uint16_t sess_idx,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx);
int nnp_ft_manager_attach_ingress_pppoe(struct nnp_ft_manager *mgr,
					uint64_t cookie, uint8_t in_wan_port,
					const uint8_t *opt_peer_mac,
					uint16_t session_id,
					uint16_t inner_vid16,
					uint8_t out_lan_port,
					nnp_ft_zcam_hw_write_fn hw_write,
					void *hw_ctx);

int nnp_ft_manager_install_v4(struct nnp_ft_manager *mgr, uint64_t cookie,
			      uint8_t in_port,
			      const struct nnp_ft_v4_compile_in *v4_in,
			      const struct nnp_ft_nh_spec *opt_nh_spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

int nnp_ft_manager_install_v6(struct nnp_ft_manager *mgr, uint64_t cookie,
			      uint8_t in_port,
			      const struct nnp_ft_v6_compile_in *v6_in,
			      const struct nnp_ft_nh_spec *opt_nh_spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

int nnp_ft_manager_destroy_cookie(struct nnp_ft_manager *mgr, uint64_t cookie,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

/* W3-G29: Automatic flush of all flows whose `in_port` or `out_port` matches `hw_port` */
uint32_t nnp_ft_manager_flush_port(struct nnp_ft_manager *mgr, uint8_t hw_port,
				   nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

/* W3-G30: Synchronized flow/NH flush on base hot-swap or `.nnp` capability drop */
uint32_t nnp_ft_manager_sync_caps(struct nnp_ft_manager *mgr,
				  uint64_t new_active_caps_mask,
				  bool hw_already_wiped,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx);

/* W3-G36: Active wrap-around-safe sweep preventing 16-bit epoch zombie resurrection */
uint32_t nnp_ft_manager_sweep_expired(struct nnp_ft_manager *mgr,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx);

/*
 * W3-G31 (`FG-W3-031`): IDM 64B Cacheline DMA Alignment, ARMv8 Two-Phase TX BD
 * Publication & `metadata[3]` (`meta+48` / `0x4003` Wiretap) Demux Primitives.
 */
#define NNP_IDM_CACHELINE_BYTES    64U
#define NNP_IDM_ETH_HLEN           14U
#define NNP_IDM_ETH_ZLEN           60U
#define NNP_IDM_MAX_TX_BYTES       9216U
#define NNP_LEG_IDM_TX_CTRL_BASE       0x00400000U
#define NNP_LEG_IDM_TX_SELECTOR        0x0fU
#define NNP_IDM_WIRETAP_TAG16      0x4003U
#define NNP_IDM_FAKEIP_TAG32       0x46414B45U
#define NNP_IDM_ACL_TAG_HI16       0x4143U
#define NNP_IDM_WOE_TAG_HI16       0x574FU
#define NNP_IDM_MCAST_CTRL_TAG32   0x4D43544CU /* "MCTL" */
#define NNP_IDM_MCAST_DATA_TAG32   0x4D434454U /* "MCDT" */
#define NNP_IDM_FTTR_ROAM_TAG32    0x46545231U /* "FTR1" */
#define NNP_IDM_BRIDGE_HP_TAG32    0x42524850U /* "BRHP" */
#define NNP_IDM_TX_FLAG_HW_CSUM    (1U << 15)
#define NNP_IDM_TCP_CSUM_OFFSET    16U

struct nnp_idm_rx_info {
	uint16_t frame_len;
	uint32_t sync_len64;
	uint8_t  src_hw_port;
	uint8_t  valid_frame;
	uint8_t  is_wiretap_mirror;
	uint8_t  is_fakeip_tun;
	uint8_t  is_acl_audit;
	uint8_t  is_woe_ba_warmup;
	uint8_t  woe_tid3;
	uint16_t woe_wcid12;
	uint16_t acl_rule_id16;
	uint8_t  is_mcast_punt;
	uint8_t  is_fttr_roam_punt;
	uint8_t  is_bridge_hairpin;
	uint32_t skb_mark;
};

/* CP-DRV-01: Pure-C11 Tunnel / IFF_NOARP / XFRM / POINTOPOINT Netdev Offload Filter */
bool nnp_ft_is_tunnel_or_noarp_netdev(uint16_t arphrd_type, uint32_t dev_flags,
				      uint32_t priv_flags_no_xmit,
				      const char *rtnl_kind);

/*
 * W3-G59 (`FG-132` & `FG-W3-059`): Silicon-Exact IDM TX/RX Hardware Checksum
 * Gate & Descriptor Stager (IPv4-TCP-only TX gated by `skb_len >= 60` &
 * `skb_len - l3_off == iph->tot_len`; unfragmented IPv4/IPv6 TCP/UDP RX).
 */
struct nnp_idm_tx_csum_in {
	const uint8_t *frame_data;
	uint32_t       skb_len;
	uint16_t       eth_proto_host;    /* Host order (0x0800 / 0x8100 / 0x88a8) */
	uint16_t       l3_off;            /* skb_network_offset(skb), <= 63 */
	uint16_t       l4_off;            /* skb_transport_offset(skb), <= 63 */
	uint16_t       csum_start;        /* skb_checksum_start_offset(skb) */
	uint16_t       csum_offset;       /* skb->csum_offset (must be 16 for TCP) */
	uint8_t        is_zx279132;       /* 1 = ZX279132 (software CSUM fallback) */
	uint8_t        is_pon_tx;         /* 1 = PON TX (never set BIT(15)!) */
	uint8_t        has_encapsulation; /* skb->encapsulation */
	uint8_t        is_sctp_csum;      /* skb_csum_is_sctp(skb) */
};

int nnp_idm_validate_rx_dma_buf(uint64_t dma_addr, uint32_t buf_cap);
uint32_t nnp_idm_dma_sync_len64(uint16_t frame_len, uint32_t buf_cap);
int nnp_idm_classify_rx_desc(uint32_t w1, uint32_t m3,
			     uint8_t default_prim_port, uint32_t buf_cap,
			     struct nnp_idm_rx_info *out);
bool nnp_idm_check_tx_hw_csum(const struct nnp_idm_tx_csum_in *in);
bool nnp_idm_check_rx_l4_csum(const uint8_t *frame_data, uint32_t frame_len);
int nnp_idm_stage_tx_desc_csum(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t dst_hw_port, bool is_pon_tx,
			       uint32_t pon_meta4, bool hw_csum,
			       uint8_t l3_off, uint8_t l4_off,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7]);
int nnp_idm_stage_tx_desc_body(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t dst_hw_port,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7]);


/*
 * W3-G79 (`FG-W3-079`): Stage-3 ZFP4 `SDT 14` (`ZCAM 16B -> 16B`, 4-way x 256)
 * Stateless Hierarchical ACL & `SDT 11` (`SMMU0 ERAM 64 x 16B`) Dynamic DSCP SQM
 * Policy C11 Rule Compiler & 4-Way Dual-CRC16 Anti-Collision Table Manager.
 */
#define NNP_SDT11_SQM_POLICY_NO    11U
#define NNP_SDT11_SQM_DEPTH        64U
#define NNP_SDT14_ACL_NO           14U
#define NNP_ACL_ZCAM_SLOTS         1024U
#define NNP_ACL_AUDIT_TAG_BASE     0x41434c00U

enum nnp_acl_action {
	NNP_ACL_ACT_DROP      = 0U,
	NNP_ACL_ACT_PASS_NEXT = 1U,
	NNP_LEG_ACL_ACT_PUNT_CPU  = 2U,
	NNP_ACL_ACT_FORWARD   = 3U,
};

enum nnp_acl_rule_kind {
	NNP_ACL_KIND_IPV4_EXACT        = 0U,
	NNP_ACL_KIND_IPV4_SRC_WILDCARD = 1U,
	NNP_ACL_KIND_IPV6_EXACT        = 2U,
	NNP_ACL_KIND_IPV6_SRC_WILDCARD = 3U,
};

struct nnp_leg_acl_rule_spec {
	uint8_t  kind;           /* enum nnp_acl_rule_kind (0..3) */
	uint8_t  action;         /* enum nnp_acl_action (0..3) */
	uint8_t  remark_dscp;    /* 0 or 1 */
	uint8_t  new_dscp6;      /* 0..63 */
	uint8_t  plcr_enable;    /* 0 or 1 */
	uint16_t plcr_meter_id;  /* 0..4095 */
	uint8_t  dst_hw_port;    /* 1..6 when action == NNP_ACL_ACT_FORWARD */
	uint8_t  qid3;           /* 0..7 */
	uint32_t acl_punt_tag32; /* 0x41434cXX when action == NNP_LEG_ACL_ACT_PUNT_CPU */
	/* Match tuple fields (host byte order, matching SDT[2]/SDT[3] ABI) */
	uint32_t v4_sip;
	uint32_t v4_dip;
	uint32_t v6_sip[4];
	uint32_t v6_dip[4];
	uint16_t sport;
	uint16_t dport;
	uint8_t  proto;
	uint8_t  src_hw_port;    /* 1..6 when kind == NNP_ACL_KIND_IPV4_EXACT */
};

struct nnp_acl_zcam_slot {
	uint8_t valid;
	uint8_t kind;
	uint8_t action;
	uint8_t pad0;
	uint8_t key_rw16[16];
	uint8_t val_le16[16];
};

struct nnp_acl_zcam_mgr {
	uint8_t  zcam_tid;
	uint8_t  sdt_ready;
	uint16_t active_rules;
	uint32_t collisions;
	uint32_t in_place_updates;
	struct nnp_acl_zcam_slot slots[NNP_ACL_ZCAM_SLOTS];
};

typedef int (*nnp_acl_zcam_slot_write_fn)(void *hw_ctx, uint8_t sdt_no,
					  uint8_t zblock, uint8_t zaddr,
					  const uint8_t key_rw16[16],
					  const uint8_t val_le16[16],
					  bool valid);

struct nnp_sqm_policy_spec {
	uint8_t  dscp6;             /* 0..63 lookup index */
	uint8_t  valid;             /* 1 = program active row, 0 = clear row */
	uint8_t  dst_hw_port;       /* 0 (chain-only) or 1..6 */
	uint8_t  pon_uplink;        /* 1 iff dst_hw_port == 6 */
	uint8_t  remark_dscp;       /* 0 or 1 */
	uint8_t  new_dscp6;         /* 0..63 */
	uint8_t  chain_next_anchor; /* 1 = PassToNextAnchor */
	uint8_t  plcr_enable;       /* 1 = SDT 26 trTCM meter */
	uint16_t qid9;              /* 0..7 UNI SSCH or 0..319 PON USCH */
	uint16_t plcr_meter_id;     /* 0..4095 */
	uint16_t pon_gem_id;        /* non-zero GEM-Port/LLID when pon_uplink/alt_is_pon */
	uint8_t  alt_wan_hw_port;   /* 0 (none) or 1..6 != dst_hw_port */
	uint8_t  alt_is_pon;        /* 1 iff alt_wan_hw_port == 6 */
	uint16_t alt_pon_qid9;      /* 0..7 UNI or 0..319 PON */
};

int nnp_ft_compile_sdt14_acl_key(const struct nnp_leg_acl_rule_spec *spec,
				 uint8_t out_key_rw16[16]);
int nnp_ft_compile_sdt14_acl_rule(const struct nnp_leg_acl_rule_spec *spec,
				  uint8_t out_key_rw16[16],
				  uint8_t out_val_le16[16]);
void nnp_acl_mgr_init(struct nnp_acl_zcam_mgr *mgr, uint8_t zcam_tid);
int nnp_acl_mgr_upsert(struct nnp_acl_zcam_mgr *mgr,
		       const struct nnp_leg_acl_rule_spec *spec,
		       nnp_acl_zcam_slot_write_fn hw_write, void *hw_ctx,
		       uint8_t *out_zblock, uint8_t *out_zaddr);
int nnp_acl_mgr_delete(struct nnp_acl_zcam_mgr *mgr,
		       const struct nnp_leg_acl_rule_spec *key_spec,
		       nnp_acl_zcam_slot_write_fn hw_write, void *hw_ctx);
uint32_t nnp_acl_mgr_flush_all(struct nnp_acl_zcam_mgr *mgr,
			       nnp_acl_zcam_slot_write_fn hw_write,
			       void *hw_ctx);
int nnp_ft_compile_sdt11_sqm_policy(const struct nnp_sqm_policy_spec *spec,
				    uint8_t out_row16[16]);

/*
 * W3-G90 (`FG-W3-090a/b`): Stage-4 ZFP4 `SDT 12` (`ZCAM 8B -> 16B`, 4-way x 256)
 * MT7916 0-CPU Wi-Fi Offload Engine (WOE) STA Table Compiler, Issue #190 Per-TID
 * TX A-MPDU BA Operational Bitmap In-Place Updater & 4-Way Dual-CRC16 Manager.
 */
#define NNP_SDT12_WOE_STA_NO       12U
#define NNP_WOE_ZCAM_SLOTS         1024U
#define NNP_LEG_WOE_MIN_VPORT          7U
#define NNP_LEG_WOE_MAX_VPORT          63U
#define NNP_WOE_BAND0_VPORT        49U
#define NNP_WOE_BAND1_VPORT        50U
#define NNP_LEG_WOE_MAX_WCID           543U

struct nnp_leg_woe_sta_spec {
	uint8_t  sta_dmac[6];          /* Unicast non-zero STA MAC */
	uint16_t bss_vid12;            /* 0 (untagged) or 1..4094 (e.g. VID 81) */
	uint8_t  woe_vport;            /* 7..63 (49 = 2.4GHz Band0, 50 = 5GHz Band1) */
	uint8_t  sta_authorized_8021x; /* 0 = bypass to hostapd, 1 = 802.1X authorized */
	uint8_t  use_dscp_wmm_tid;     /* 1 = map IPv4/IPv6 DSCP -> WMM TID 0..7 */
	uint8_t  default_tid3;         /* 0..7 fallback TID for non-IP or fixed-TID STA */
	uint8_t  plcr_enable;          /* 0 or 1 (SDT 26 per-STA airtime meter) */
	uint16_t wcid12;               /* 1..543 (MT7916 WTBL range < 544) */
	uint8_t  ba_active_tids_mask8; /* Issue #190 operational TX A-MPDU BA bitmap */
	uint8_t  bss_idx8;             /* 0..255 virtual BSS index */
	uint16_t plcr_meter_id12;      /* 0..4095 */
};

struct nnp_woe_zcam_slot {
	uint8_t  valid;
	uint8_t  woe_vport;
	uint16_t wcid12;
	uint16_t bss_vid12;
	uint8_t  ba_active_tids_mask8;
	uint8_t  sta_authorized_8021x;
	uint8_t  key_rw8[8];
	uint8_t  val_le16[16];
};

struct nnp_woe_zcam_mgr {
	uint8_t  zcam_tid;
	uint8_t  sdt_ready;
	uint16_t active_stas;
	uint32_t collisions;
	uint32_t in_place_updates;
	uint32_t ba_mask_updates;
	uint32_t cuckoo_moves;
	struct nnp_woe_zcam_slot slots[NNP_WOE_ZCAM_SLOTS];
};

typedef int (*nnp_woe_zcam_slot_write_fn)(void *hw_ctx, uint8_t sdt_no,
					  uint8_t zblock, uint8_t zaddr,
					  const uint8_t key_rw8[8],
					  const uint8_t val_le16[16],
					  bool valid);

int nnp_ft_compile_sdt12_woe_sta_key(const uint8_t sta_dmac[6],
				     uint16_t bss_vid12,
				     uint8_t out_key_rw8[8]);
int nnp_ft_compile_sdt12_woe_sta_rule(const struct nnp_leg_woe_sta_spec *spec,
				      uint8_t out_key_rw8[8],
				      uint8_t out_val_le16[16]);
void nnp_woe_mgr_init(struct nnp_woe_zcam_mgr *mgr, uint8_t zcam_tid);
int nnp_woe_mgr_upsert(struct nnp_woe_zcam_mgr *mgr,
		       const struct nnp_leg_woe_sta_spec *spec,
		       nnp_woe_zcam_slot_write_fn hw_write, void *hw_ctx,
		       uint8_t *out_zblock, uint8_t *out_zaddr);
int nnp_woe_mgr_update_ba_mask(struct nnp_woe_zcam_mgr *mgr,
			       const uint8_t sta_dmac[6], uint16_t bss_vid12,
			       uint8_t new_ba_mask8,
			       nnp_woe_zcam_slot_write_fn hw_write,
			       void *hw_ctx);
int nnp_woe_mgr_delete(struct nnp_woe_zcam_mgr *mgr,
		       const uint8_t sta_dmac[6], uint16_t bss_vid12,
		       nnp_woe_zcam_slot_write_fn hw_write, void *hw_ctx);
uint32_t nnp_woe_mgr_flush_all(struct nnp_woe_zcam_mgr *mgr,
			       nnp_woe_zcam_slot_write_fn hw_write,
			       void *hw_ctx);

#ifdef __cplusplus
}
#endif

#endif /* NNP_FLOW_TABLE_H */
