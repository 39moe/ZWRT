/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_pon.h — Silicon-Exact ZX279133 / ZX279132 PON Uplink `metadata[4]`,
 * IDM Queue 0 OMCI / EPON OAM Descriptor Engine, Pre-Runt `BIT(15)` RX
 * Classifier, SN / RegID Normalizer & ITU-T G.987.3 / G.988 AES-CMAC / CRC32
 *
 * Shared identically across host C11 ASan/UBSan tests (`nnp/c11/tests/`),
 * `nnp-ctl`, and Slot C bare-metal `zte-npu-native.ko` (`< 512B` stack frame,
 * zero floating-point, zero dynamic allocation).
 */
#ifndef NNP_PON_H
#define NNP_PON_H

#include "nnp_flow_table.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ZTE PON optical mode codes (ABI-locked to `include/uapi/linux/zte_pon.h`) */
#define NNP_PON_MODE_EPON          0U
#define NNP_PON_MODE_10GEPON_ASYM  1U
#define NNP_PON_MODE_10GEPON_SYM   4U
#define NNP_PON_MODE_GPON          6U
#define NNP_PON_MODE_XGPON         7U
#define NNP_PON_MODE_XGSPON        8U

/* PON TX `metadata[4]` & IDM Queue 0 OMCI / OAM hardware constants (`M2`) */
#define NNP_PON_DEFAULT_HW_PORT    6U
#define NNP_PON_ALT_HW_PORT        0U
#define NNP_PON_TX_META4_EN        0x08000000U
#define NNP_PON_TX_IDLE_META4      0x080003ffU
#define NNP_PON_OMCC_DEFAULT_GEM   0x03ffU
#define NNP_PON_OMCI_Q0_META0_BARE (NNP_IDM_TX_CTRL_BASE | 0x1U)
#define NNP_PON_OMCI_Q0_QID9       7U   /* T-CONT 0 Queue 7 */
#define NNP_PON_EPON_OAM_QID4      8U   /* Dedicated OAM Queue 8 (bypasses Q0..Q7 shaper) */
#define NNP_PON_IDM_RX_OMCI_FLAG   (1U << 15)
#define NNP_PON_IDM_RX_JUMBO_ERR   (1U << 14)

#define NNP_PON_OMCI_MIN_PDU       10U
#define NNP_PON_OMCI_BASE_PDU      44U
#define NNP_PON_OMCI_BASE_WIRE     48U
#define NNP_PON_OMCI_MIN_WIRE      14U
#define NNP_PON_OMCI_MIN_DMA_WIRE  15U
#define NNP_PON_OMCI_MAX_PDU       1980U
#define NNP_PON_OMCI_MAX_WIRE      1984U
#define NNP_PON_OMCI_BUF_CAP       2048U
#define NNP_PON_ETH_P_SLOW         0x8809U
#define NNP_PON_SLOW_SUBTYPE_OAM   0x03U

/* PON RX control classification kinds (`FG-W3-060a`: runs BEFORE `<60B` Ethernet runt gate!) */
#define NNP_PON_RX_CTRL_NONE       0U
#define NNP_PON_RX_CTRL_ITU_OMCI   1U
#define NNP_PON_RX_CTRL_EPON_OAM   2U
#define NNP_PON_RX_CTRL_MALFORMED  3U

struct nnp_pon_rx_ctrl_info {
	uint8_t  kind;         /* NNP_PON_RX_CTRL_* */
	uint8_t  dev_id;       /* 0x0a baseline, 0x0b extended, 0x03 OAM */
	uint8_t  had_ppu_hdr;  /* 1 if 16B `80 81 <gem>` prefix stripped */
	uint16_t payload_off;  /* Offset of OMCI PDU / OAM Ethernet start inside RX buffer */
	uint16_t pdu_len;      /* ITU OMCI body without 4B MIC/CRC (44 for 0x0a), or full OAM frame len */
	uint16_t wire_len;     /* Total OMCI PDU + 4B MIC/CRC, or full OAM frame len */
	uint16_t gem_or_llid;  /* Extracted GEM ID (if PPU hdr present) or 0 */
	uint32_t sync_len64;   /* 64B-cacheline-aligned DMA sync byte count */
};

struct nnp_pon_itu_keys {
	uint8_t msk[16];
	uint8_t sk[16];
	uint8_t omci_ik[16];
	uint8_t ploam_ik[16];
	uint8_t kek[16];
};

static inline bool nnp_pon_mode_is_valid(uint8_t mode)
{
	return mode == NNP_PON_MODE_EPON ||
	       mode == NNP_PON_MODE_10GEPON_ASYM ||
	       mode == NNP_PON_MODE_10GEPON_SYM ||
	       mode == NNP_PON_MODE_GPON ||
	       mode == NNP_PON_MODE_XGPON ||
	       mode == NNP_PON_MODE_XGSPON;
}

static inline bool nnp_pon_mode_is_epon(uint8_t mode)
{
	return mode == NNP_PON_MODE_EPON ||
	       mode == NNP_PON_MODE_10GEPON_ASYM ||
	       mode == NNP_PON_MODE_10GEPON_SYM;
}

static inline bool nnp_pon_mode_is_xgmac(uint8_t mode)
{
	return mode == NNP_PON_MODE_XGPON || mode == NNP_PON_MODE_XGSPON;
}

/*
 * Resolve `pon0` logical `hw_port` (`M2` / User Request §四.1):
 *   `primary_hw_port == 6 ? 0 : 6` (`6` on STAR SG350H where `primary_hw_port == 5`).
 */
int nnp_pon_resolve_hw_port(uint8_t primary_hw_port, uint8_t *out_pon_hw_port);

/*
 * Encode ITU-T GPON / XG-PON / XGS-PON uplink `metadata[4]` (`M2`, `R3->1-004` ①):
 *   `0x08000000 | ((((tcont << 3) | qid) & 0x1ff) << 16) | (gem_id & 0xffff)`
 */
int nnp_pon_encode_itu_tx_meta4(uint8_t tcont, uint8_t qid, uint16_t gem_id,
				uint32_t *out_meta4);

void nnp_pon_decode_itu_tx_meta4(uint32_t meta4, bool *out_enabled,
				 uint8_t *out_tcont, uint8_t *out_qid,
				 uint16_t *out_gem_id);

/*
 * Encode IEEE EPON / 10G-EPON uplink `metadata[4]` (`plat_132.ko:cpu_net_pon_set_desc`):
 *   `0x08000000 | ((((llid_idx << 4) | qid) & 0x1ff) << 16) | (llid_val & 0xffff)`
 */
int nnp_pon_encode_epon_tx_meta4(uint8_t llid_idx, uint8_t qid,
				 uint16_t llid_val, uint32_t *out_meta4);

/*
 * Stage CPU PON Ethernet data TX descriptor (`ADAPTER_CPU_TX` `ad[0..7]`):
 *   - `metadata[0] = 0x00400000` (`port = 0` so silicon TM routes to PON `USCH/UOPC`!)
 *   - `length_flags` NEVER sets `BIT(15)` (`FG-132`)
 *   - Rejects `pon_meta4 == NNP_PON_TX_IDLE_META4` (`-ENETDOWN`) or `<60B` (`-EMSGSIZE`)
 */
int nnp_pon_stage_data_tx_desc(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t pon_hw_port, uint32_t pon_meta4,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7]);

/*
 * Stage IDM Queue 0 (`idm+0x0080` doorbell, `idm+0x0084` done) ITU-T G.988 OMCI
 * wire frame (`wire_in` = PDU + 4B MIC/CRC, `14..1984B`) into a 64B-aligned slot
 * buffer (`slot_cap >= 2048`) and build its 32B IDM TX descriptor.
 */
int nnp_pon_stage_omci_q0_tx(uint64_t slot_dma_addr, uint8_t *slot_buf,
			     uint32_t slot_cap, const uint8_t *wire_in,
			     uint16_t wire_in_len, uint16_t omcc_gem_id,
			     bool add_ppu_hdr, uint16_t *out_dma_wire_len,
			     uint32_t *out_addr_le_word0,
			     uint32_t out_body_words1_to_7[7]);

/*
 * Stage IDM Queue 0 IEEE 802.3ah EPON Slow-Protocol OAM (`0x8809`, subtype `0x03`)
 * frame (`>=18B .. 1518B`), zero-padding to `max(len, 64) + 4B` FCS slot on dedicated
 * USCH OAM Queue 8 (`(((llid & 7) << 4) | 8) << 16 | (llid & 0xff)`).
 */
int nnp_pon_stage_epon_oam_q0_tx(uint64_t slot_dma_addr, uint8_t *slot_buf,
				 uint32_t slot_cap, const uint8_t *oam_frame,
				 uint16_t frame_len, uint16_t llid_idx,
				 uint16_t *out_dma_wire_len,
				 uint32_t *out_addr_le_word0,
				 uint32_t out_body_words1_to_7[7]);

/*
 * Pre-Runt IDM RX Control Frame Classifier (`FG-W3-060a`):
 * MUST execute in `znpb_napi_poll` BEFORE `<60B` Ethernet runt filtering so
 * 48-byte baseline ITU-T G.988 OMCI PDUs (`w1 & BIT(15)`) are never dropped!
 */
int nnp_pon_classify_rx_ctrl(uint32_t w1, const uint8_t *rx_buf,
			     uint32_t buf_cap, bool is_epon_mode,
			     struct nnp_pon_rx_ctrl_info *out);

/*
 * Normalize 12-char (`"ZTEG12345678"`) or 16-hex (`"5A54454712345678"`) ONU SN
 * into canonical text + 8-byte binary representation, and 36B/72-hex RegID.
 */
int nnp_pon_parse_sn(const char *sn_in, char out_norm[20], uint8_t out_sn8[8]);
int nnp_pon_parse_regid(const char *regid_in, uint8_t out_regid36[36]);

/*
 * Pure-C11 `<512B`-stack AES-128, RFC 4493 AES-CMAC-128, ITU-T G.987.3 / G.9807.1
 * MSK/SK/OMCI_IK/PLOAM_IK/KEK derivation (`"PLOAMIntegrtyKey"` 16B OEM law!),
 * PLOAM 8B MIC, XG-PON OMCI 4B MIC, and GPON I.363.5 AAL5 OMCI CRC-32.
 */
void nnp_pon_aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16],
				  uint8_t out[16]);
void nnp_pon_aes_cmac128(const uint8_t key[16], const uint8_t *msg,
			 size_t len, uint8_t out_mac[16]);
void nnp_pon_derive_keys_from_msk(const uint8_t msk[16],
				  const uint8_t sn8[8],
				  const uint8_t pon_tag8[8],
				  struct nnp_pon_itu_keys *out);
void nnp_pon_derive_keys_from_regid(const uint8_t regid36[36],
				    const uint8_t sn8[8],
				    const uint8_t pon_tag8[8],
				    struct nnp_pon_itu_keys *out);
void nnp_pon_calc_ploam_mic8(const uint8_t opt_ploam_ik[16],
			     const uint8_t ploam40[40], uint8_t dir,
			     uint8_t out_mic8[8]);
#define NNP_PON_OMCI_TRAMPOLINE_SLOTS 12U
#define NNP_PON_UNI0_STUB_SLOTS       8U
#define NNP_PON_RESERVED_TOP_SLOTS    20U

/* 3-mode PON UNI<->ANI VLAN datapath fixup (`ZTE_PON_VLAN_MODE_*` ABI-locked) */
#define NNP_PON_VLAN_MODE_PASS        0U
#define NNP_PON_VLAN_MODE_TRANSLATE   1U
#define NNP_PON_VLAN_MODE_PUSH_ANI    2U
#define NNP_PON_PBIT_PRESERVE         0xffU

struct nnp_pon_vlan_cfg {
	uint8_t  mode;           /* NNP_PON_VLAN_MODE_* */
	uint8_t  ani_pbit;       /* 0..7 or NNP_PON_PBIT_PRESERVE (0xff) */
	uint8_t  drop_unmatched; /* 1 = drop unmatched VID/untagged (-ENOENT) */
	uint8_t  pad0;
	uint16_t uni_vid;        /* 1..4094 */
	uint16_t ani_vid;        /* 1..4094 */
};

/*
 * Synthesize 12-slot bare-metal PPU OMCI RX punt trampoline (`adapter_base - 12`):
 *   - Sets `meta+20[31:16] = 0x0f00` (CPU punt queue 0 + OMCI tag)
 *   - Sets `meta+8[31:26]  = 0x19` (`w1 & BIT(15)` OMCI RX flag!)
 *   - Copies `meta+44 -> meta+60` and terminates cleanly with `END_DONE` + `IDLE`.
 * Verified on both `ZX279133` and `ZX279132` (`FG-W3-061`).
 */
void nnp_pon_synthesize_omci_rx_trampoline12(uint64_t out_words[12]);

/*
 * Synthesize 8-slot `UNI[0]` ingress stub (`adapter_base - 20`) used when
 * `primary_hw_port == 6` (`pon_hw_port == 0`): sets `SPR[4][5:0] = 0` (`meta+52`)
 * and branches to `uni_common_pc` (`adapter_base + 50`).
 */
int nnp_pon_synthesize_uni0_stub8(uint16_t uni_common_pc,
				  uint64_t out_words[8]);

/*
 * Evaluate & rewrite Ethernet L2 frame for 3-mode PON VLAN (`PASS`, `TRANSLATE`,
 * `PUSH_ANI`) on TX (`is_tx = true`, UNI->ANI) or RX (`is_tx = false`, ANI->UNI).
 * Safe when `in_frame != out_frame`. Returns `0` on success, `-ENOENT` when
 * `drop_unmatched` rejects the frame, `-EMSGSIZE` / `-EINVAL` on malformed bounds.
 */
int nnp_pon_validate_vlan_cfg(const struct nnp_pon_vlan_cfg *cfg);
int nnp_pon_rewrite_vlan_frame(const struct nnp_pon_vlan_cfg *cfg,
			       bool is_tx,
			       const uint8_t *in_frame, size_t in_len,
			       uint8_t *out_frame, size_t out_cap,
			       size_t *out_len);

/*
 * ITU-T G.987.3 / G.9807.1 XG-PON / XGS-PON O1..O7 PLOAM State Machine,
 * Dual-MSK (Configured RegID vs Zero-RegID) Auto-Lock, 15-Slot UOPC T-CONT
 * Alloc-ID Table & `Key_Control` (`"3141592653589793"` pi-XOR) Crypto Engine.
 */
#define NNP_PON_MAX_UOPC_DATA_TCONTS  15U
#define NNP_PON_ONU_ID_BROADCAST_XGP  0x03ffU
#define NNP_PON_ONU_ID_BROADCAST_XGS  0x03feU

#define NNP_PON_PLOAM_DS_BURST_PROF   0x01U
#define NNP_PON_PLOAM_DS_ASSIGN_ONUID 0x03U
#define NNP_PON_PLOAM_DS_RANGING_TIME 0x04U
#define NNP_PON_PLOAM_DS_DEACTIVATE   0x05U
#define NNP_PON_PLOAM_DS_DISABLE_SN   0x06U
#define NNP_PON_PLOAM_DS_REQ_REG      0x09U
#define NNP_PON_PLOAM_DS_ASSIGN_ALLOC 0x0aU
#define NNP_PON_PLOAM_DS_KEY_CONTROL  0x0dU
#define NNP_PON_PLOAM_DS_SYS_PROFILE  0x17U

#define NNP_PON_PLOAM_US_SERIAL_NUM   0x01U
#define NNP_PON_PLOAM_US_REGISTRATION 0x02U
#define NNP_PON_PLOAM_US_KEY_REPORT   0x05U
#define NNP_PON_PLOAM_US_ACK          0x09U

/* Hardware action flags returned in `nnp_pon_ploam_out.hw_actions` */
#define NNP_PON_ACT_SEND_PLOAM        (1U << 0)
#define NNP_PON_ACT_PROG_ONUID_OMCC   (1U << 1)
#define NNP_PON_ACT_PROG_EQD          (1U << 2)
#define NNP_PON_ACT_PROG_TCONT        (1U << 3)
#define NNP_PON_ACT_PROG_UC_KEY       (1U << 4)
#define NNP_PON_ACT_RESET_TO_O1       (1U << 5)
#define NNP_PON_ACT_EMERGENCY_STOP    (1U << 6)

struct nnp_pon_ploam_fsm {
	uint8_t  pon_mode;       /* NNP_PON_MODE_XGPON / XGSPON / GPON */
	uint8_t  onu_state;      /* 1 (O1) .. 7 (O7) */
	uint8_t  keys_derived;   /* 1 when primary/alt keys derived */
	uint8_t  msk_locked;     /* 0=unlocked, 1=primary RegID, 2=alt Zero-RegID */
	uint8_t  emergency_stop; /* 1 when OLT Disable_Serial_Number active */
	uint8_t  has_nonzero_regid;
	uint16_t onu_id;         /* 0x03ff unassigned, or 0..1021 */
	uint32_t eqd;
	uint8_t  sn8[8];
	uint8_t  regid36[36];
	uint8_t  pon_tag8[8];
	struct nnp_pon_itu_keys pri_keys;
	struct nnp_pon_itu_keys alt_keys; /* Zero-RegID fallback MSK */
	uint16_t data_alloc_ids[NNP_PON_MAX_UOPC_DATA_TCONTS]; /* slots 1..15 */
	uint8_t  uc_key[4][16];
	uint8_t  uc_key_seq[4];
	uint8_t  uc_key_valid[4];
};

struct nnp_pon_ploam_out {
	uint32_t hw_actions;     /* Bitmask of NNP_PON_ACT_* */
	uint8_t  tx_ploam48[48]; /* Signed upstream 48B PLOAM when SEND_PLOAM set */
	uint8_t  tcont_slot;     /* 0..15 when PROG_TCONT set */
	uint8_t  tcont_enable;   /* 1=enable, 0=deassign */
	uint16_t tcont_alloc_id;
	uint8_t  uc_key_idx;     /* 1..3 when PROG_UC_KEY set */
	uint8_t  uc_key16[16];
};

void nnp_pon_ploam_fsm_init(struct nnp_pon_ploam_fsm *fsm, uint8_t pon_mode);
void nnp_pon_ploam_set_credentials(struct nnp_pon_ploam_fsm *fsm,
				   const uint8_t sn8[8],
				   const uint8_t regid36[36],
				   const uint8_t opt_pon_tag8[8]);
bool nnp_pon_ploam_verify_or_autolock_omci(struct nnp_pon_ploam_fsm *fsm,
					   const uint8_t *omci_wire,
					   size_t wire_len);
int nnp_pon_ploam_process_ds48(struct nnp_pon_ploam_fsm *fsm,
			       const uint8_t ds48[48],
			       const uint8_t opt_rand16[16],
			       struct nnp_pon_ploam_out *out);

/*
 * ITU-T G.988 OMCI Wire Framer / Unframer & §9.13.11 ME 332 Deferred `OMCI_IK`
 * Rollover Engine (`ZTE_PON_IK_IMMEDIATE / AFTER_NEXT_TX / AFTER_TWO_TX`, `W3-G63`).
 */
#define NNP_PON_IK_IMMEDIATE          0U
#define NNP_PON_IK_AFTER_NEXT_TX      1U
#define NNP_PON_IK_AFTER_TWO_TX       2U

struct nnp_pon_omci_sec_ctx {
	uint8_t pon_mode;
	uint8_t keys_valid;
	uint8_t has_prev_ik;
	uint8_t defer_tx_rem; /* >0: count of upcoming TX PDUs still using active_ik */
	uint8_t active_omci_ik[16];
	uint8_t prev_omci_ik[16];
	uint8_t pending_omci_ik[16];
};

void nnp_pon_omci_sec_init(struct nnp_pon_omci_sec_ctx *sec, uint8_t pon_mode);
int nnp_pon_omci_sec_install_ik(struct nnp_pon_omci_sec_ctx *sec,
				const uint8_t new_omci_ik[16],
				uint8_t ik_mode);

/*
 * Validate userspace OMCI PDU (`0x0a` -> 44B, `0x0b` -> `10 + be16(pdu[8..9]) <= 1980`),
 * normalize GPON `0x0a` AAL5 trailer (`00 00 00 28`), append 4B XG-PON MIC (`dir=0x02`)
 * or GPON CRC-32 (`pdu_len + 4` wire bytes), and advance ME 332 deferred `OMCI_IK`!
 */
int nnp_pon_omci_seal_tx_pdu(struct nnp_pon_omci_sec_ctx *sec,
			     const uint8_t *pdu_in, size_t pdu_len,
			     uint8_t *out_wire, size_t out_cap,
			     size_t *out_wire_len);

/*
 * Verify 4B XG-PON MIC (`dir=0x01`, accepting `active`, `pending`, or `prev` IK
 * across ME 332 rollover, plus Dual-MSK fallback via `opt_fsm`) or GPON CRC-32,
 * and strip the 4B trailer to yield the clean `44..1980B` userspace OMCI PDU.
 */
int nnp_pon_omci_open_rx_wire(struct nnp_pon_omci_sec_ctx *sec,
			      struct nnp_pon_ploam_fsm *opt_fsm,
			      const uint8_t *wire_in, size_t wire_len,
			      bool enforce_trailer,
			      uint8_t *out_pdu, size_t out_cap,
			      size_t *out_pdu_len, bool *out_mic_ok);

void nnp_pon_calc_omci_mic4(const uint8_t omci_ik[16],
			    const uint8_t *pdu, size_t pdu_len,
			    uint8_t dir, uint8_t out_mic4[4]);
uint32_t nnp_pon_calc_gpon_omci_crc32(const uint8_t *pdu, size_t pdu_len);

#ifdef __cplusplus
}
#endif

#endif /* NNP_PON_H */
