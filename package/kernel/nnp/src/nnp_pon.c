/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_leg_pon.c — Silicon-Exact ZX279133 / ZX279132 PON Uplink `metadata[4]`,
 * IDM Queue 0 OMCI / EPON OAM Descriptor Engine, Pre-Runt `BIT(15)` RX
 * Classifier, SN / RegID Normalizer & ITU-T G.987.3 / G.988 AES-CMAC / CRC32
 *
 * Strictly < 512B stack frame per function (-Wframe-larger-than=512),
 * zero floating-point, zero dynamic allocation.
 */
#include "nnp_pon.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

#if defined(__GNUC__) || defined(__clang__)
#define NNP_PON_NOINLINE __attribute__((__noinline__))
#else
#define NNP_PON_NOINLINE
#endif

static uint32_t nnp_pon_le32_mem(uint32_t v)
{
	uint8_t b[4];
	uint32_t out;

	b[0] = (uint8_t)(v & 0xffU);
	b[1] = (uint8_t)((v >> 8) & 0xffU);
	b[2] = (uint8_t)((v >> 16) & 0xffU);
	b[3] = (uint8_t)((v >> 24) & 0xffU);
	memcpy(&out, b, sizeof(out));
	return out;
}

static uint16_t nnp_pon_load_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void nnp_pon_wipe(void *ptr, size_t len)
{
	volatile uint8_t *vp = (volatile uint8_t *)ptr;
	size_t i;

	for (i = 0U; i < len; ++i)
		vp[i] = 0U;
}

int nnp_pon_resolve_hw_port(uint8_t primary_hw_port, uint8_t *out_pon_hw_port)
{
	if (!out_pon_hw_port || primary_hw_port == 0U || primary_hw_port > 6U)
		return -EINVAL;
	*out_pon_hw_port = (primary_hw_port == NNP_PON_DEFAULT_HW_PORT) ?
			   NNP_PON_ALT_HW_PORT : NNP_PON_DEFAULT_HW_PORT;
	return 0;
}

int nnp_pon_encode_itu_tx_meta4(uint8_t tcont, uint8_t qid, uint16_t gem_id,
				uint32_t *out_meta4)
{
	uint32_t qid9;

	if (!out_meta4)
		return -EINVAL;
	if (tcont >= 64U || qid >= 8U)
		return -ERANGE;

	qid9 = (((uint32_t)tcont << 3) | (uint32_t)qid) & 0x1ffU;
	*out_meta4 = NNP_PON_TX_META4_EN | (qid9 << 16) | (uint32_t)gem_id;
	return 0;
}

void nnp_pon_decode_itu_tx_meta4(uint32_t meta4, bool *out_enabled,
				 uint8_t *out_tcont, uint8_t *out_qid,
				 uint16_t *out_gem_id)
{
	uint32_t qid9 = (meta4 >> 16) & 0x1ffU;

	if (out_enabled)
		*out_enabled = (meta4 & NNP_PON_TX_META4_EN) != 0U;
	if (out_tcont)
		*out_tcont = (uint8_t)((qid9 >> 3) & 0x3fU);
	if (out_qid)
		*out_qid = (uint8_t)(qid9 & 0x7U);
	if (out_gem_id)
		*out_gem_id = (uint16_t)(meta4 & 0xffffU);
}

int nnp_pon_encode_epon_tx_meta4(uint8_t llid_idx, uint8_t qid,
				 uint16_t llid_val, uint32_t *out_meta4)
{
	uint32_t qid9;

	if (!out_meta4)
		return -EINVAL;
	if (llid_idx >= 32U || qid >= 16U)
		return -ERANGE;

	qid9 = ((uint32_t)llid_idx << 4) | (uint32_t)qid;
	if (qid9 > 0x1ffU)
		return -ERANGE;
	*out_meta4 = NNP_PON_TX_META4_EN | (qid9 << 16) | (uint32_t)llid_val;
	return 0;
}

int nnp_pon_stage_data_tx_desc(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t pon_hw_port, uint32_t pon_meta4,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7])
{
	if (pon_meta4 == NNP_PON_TX_IDLE_META4 ||
	    (pon_meta4 & NNP_PON_TX_META4_EN) == 0U)
		return -ENETDOWN;
	return nnp_idm_stage_tx_desc_csum(dma_addr, frame_len, pon_hw_port,
					  true, pon_meta4, false, 0U, 0U,
					  out_addr_le_word0,
					  out_body_words1_to_7);
}

int nnp_pon_stage_omci_q0_tx(uint64_t slot_dma_addr, uint8_t *slot_buf,
			     uint32_t slot_cap, const uint8_t *wire_in,
			     uint16_t wire_in_len, uint16_t omcc_gem_id,
			     bool add_ppu_hdr, uint16_t *out_dma_wire_len,
			     uint32_t *out_addr_le_word0,
			     uint32_t out_body_words1_to_7[7])
{
	uint32_t total_len, wire_len, len_flags, meta0, meta4;

	if (!slot_buf || !wire_in || !out_addr_le_word0 ||
	    !out_body_words1_to_7)
		return -EINVAL;
	if (slot_dma_addr == 0ULL || (slot_dma_addr >> 32) != 0ULL ||
	    (slot_dma_addr & (NNP_IDM_CACHELINE_BYTES - 1U)) != 0ULL)
		return -EFAULT;
	if (wire_in_len < NNP_PON_OMCI_MIN_WIRE ||
	    wire_in_len > NNP_PON_OMCI_MAX_WIRE)
		return -EMSGSIZE;
	if (omcc_gem_id == 0x03feU || omcc_gem_id == 0x03ffU)
		return -ENETDOWN;

	/* Validate ITU-T G.988 Device Identifier (0x0a baseline / 0x0b extended) */
	if (wire_in[3] == 0x0aU) {
		if (wire_in_len != NNP_PON_OMCI_BASE_WIRE)
			return -EBADMSG;
	} else if (wire_in[3] == 0x0bU) {
		uint16_t clen = nnp_pon_load_be16(&wire_in[8]);

		if ((uint32_t)clen + 14U != (uint32_t)wire_in_len)
			return -EBADMSG;
	} else {
		return -EPROTONOSUPPORT;
	}

	total_len = add_ppu_hdr ? ((uint32_t)wire_in_len + 16U) :
				  (uint32_t)wire_in_len;
	wire_len = (total_len < NNP_PON_OMCI_MIN_DMA_WIRE) ?
		   NNP_PON_OMCI_MIN_DMA_WIRE : total_len;
	if (wire_len > slot_cap || slot_cap < NNP_IDM_CACHELINE_BYTES)
		return -EMSGSIZE;

	if (add_ppu_hdr) {
		memset(slot_buf, 0, 16U);
		slot_buf[0] = 0x80U;
		slot_buf[1] = 0x81U;
		slot_buf[2] = (uint8_t)(omcc_gem_id >> 8);
		slot_buf[3] = (uint8_t)(omcc_gem_id & 0xffU);
		memcpy(slot_buf + 16U, wire_in, wire_in_len);
	} else {
		memcpy(slot_buf, wire_in, wire_in_len);
	}
	/* Zero-wipe tail to 64B cacheline boundary so stale ring bytes never leak */
	{
		uint32_t wipe_end = (wire_len + 63U) & ~63U;

		if (wipe_end > slot_cap)
			wipe_end = slot_cap;
		if (wipe_end > total_len)
			memset(slot_buf + total_len, 0, wipe_end - total_len);
	}

	len_flags = (wire_len << 1) |
		    (add_ppu_hdr ? NNP_IDM_TX_FLAG_HW_CSUM :
		     ((uint32_t)NNP_LEG_IDM_TX_SELECTOR << 24));
	meta0 = NNP_LEG_IDM_TX_CTRL_BASE | (add_ppu_hdr ? 0U : 1U);
	meta4 = (add_ppu_hdr ? ((uint32_t)NNP_LEG_IDM_TX_SELECTOR << 25) : 0U) |
		(NNP_PON_OMCI_Q0_QID9 << 16) | ((uint32_t)omcc_gem_id & 0xffffU);

	memset(out_body_words1_to_7, 0, 7U * sizeof(uint32_t));
	out_body_words1_to_7[0] = nnp_pon_le32_mem(len_flags);
	out_body_words1_to_7[1] = nnp_pon_le32_mem(meta0);
	out_body_words1_to_7[5] = nnp_pon_le32_mem(meta4);
	*out_addr_le_word0 = nnp_pon_le32_mem((uint32_t)(slot_dma_addr & 0xffffffffULL));
	if (out_dma_wire_len)
		*out_dma_wire_len = (uint16_t)wire_len;
	return 0;
}

int nnp_pon_stage_epon_oam_q0_tx(uint64_t slot_dma_addr, uint8_t *slot_buf,
				 uint32_t slot_cap, const uint8_t *oam_frame,
				 uint16_t frame_len, uint16_t llid_idx,
				 uint16_t *out_dma_wire_len,
				 uint32_t *out_addr_le_word0,
				 uint32_t out_body_words1_to_7[7])
{
	uint32_t padded_len, wire_len, len_flags, meta0, meta4;

	if (!slot_buf || !oam_frame || !out_addr_le_word0 ||
	    !out_body_words1_to_7)
		return -EINVAL;
	if (slot_dma_addr == 0ULL || (slot_dma_addr >> 32) != 0ULL ||
	    (slot_dma_addr & (NNP_IDM_CACHELINE_BYTES - 1U)) != 0ULL)
		return -EFAULT;
	if (llid_idx >= 8U)
		return -ERANGE;
	if (frame_len < 18U || frame_len > 1518U)
		return -EMSGSIZE;
	if (nnp_pon_load_be16(&oam_frame[12]) != NNP_PON_ETH_P_SLOW ||
	    oam_frame[14] != NNP_PON_SLOW_SUBTYPE_OAM)
		return -EPROTONOSUPPORT;

	padded_len = (frame_len < 64U) ? 64U : (uint32_t)frame_len;
	wire_len = padded_len + 4U;
	if (wire_len > slot_cap || slot_cap < NNP_IDM_CACHELINE_BYTES)
		return -EMSGSIZE;

	memcpy(slot_buf, oam_frame, frame_len);
	{
		uint32_t wipe_end = (wire_len + 63U) & ~63U;

		if (wipe_end > slot_cap)
			wipe_end = slot_cap;
		if (wipe_end > frame_len)
			memset(slot_buf + frame_len, 0, wipe_end - frame_len);
	}

	len_flags = (wire_len << 1) | ((uint32_t)NNP_LEG_IDM_TX_SELECTOR << 24);
	meta0 = NNP_PON_OMCI_Q0_META0_BARE;
	meta4 = (((((uint32_t)llid_idx & 7U) << 4) | NNP_PON_EPON_OAM_QID4) << 16) |
		((uint32_t)llid_idx & 0xffU);

	memset(out_body_words1_to_7, 0, 7U * sizeof(uint32_t));
	out_body_words1_to_7[0] = nnp_pon_le32_mem(len_flags);
	out_body_words1_to_7[1] = nnp_pon_le32_mem(meta0);
	out_body_words1_to_7[5] = nnp_pon_le32_mem(meta4);
	*out_addr_le_word0 = nnp_pon_le32_mem((uint32_t)(slot_dma_addr & 0xffffffffULL));
	if (out_dma_wire_len)
		*out_dma_wire_len = (uint16_t)wire_len;
	return 0;
}

int nnp_pon_classify_rx_ctrl(uint32_t w1, const uint8_t *rx_buf,
			     uint32_t buf_cap, bool is_epon_mode,
			     struct nnp_pon_rx_ctrl_info *out)
{
	uint16_t desc_len;
	uint32_t sync64;

	if (!out || buf_cap < NNP_IDM_CACHELINE_BYTES)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	if ((w1 & NNP_PON_IDM_RX_JUMBO_ERR) != 0U) {
		out->kind = NNP_PON_RX_CTRL_MALFORMED;
		return 0;
	}

	desc_len = (uint16_t)(w1 & 0x3fffU);
	if (desc_len == 0U || (uint32_t)desc_len > buf_cap) {
		if ((w1 & NNP_PON_IDM_RX_OMCI_FLAG) != 0U)
			out->kind = NNP_PON_RX_CTRL_MALFORMED;
		return 0;
	}

	sync64 = ((uint32_t)desc_len + (NNP_IDM_CACHELINE_BYTES - 1U)) &
		 ~(NNP_IDM_CACHELINE_BYTES - 1U);
	if (sync64 > buf_cap)
		sync64 = buf_cap;

	/*
	 * 1. Hardware OMCI flag (`w1 & BIT(15)`, stamped by the 10-slot SPA[14]
	 *    OMCI RX trampoline `ST_META meta+60, r16`):
	 *    Exempts 48-byte baseline ITU-T G.988 OMCI frames from `<60B` Ethernet
	 *    runt rejection while strictly validating `0x0a` / `0x0b` framing!
	 */
	if ((w1 & NNP_PON_IDM_RX_OMCI_FLAG) != 0U) {
		const uint8_t *p = rx_buf;
		uint16_t rem = desc_len;
		uint16_t off = 0U;

		out->sync_len64 = sync64;
		if (!rx_buf || desc_len < NNP_PON_OMCI_MIN_WIRE ||
		    desc_len > NNP_PON_OMCI_MAX_WIRE + 16U) {
			out->kind = NNP_PON_RX_CTRL_MALFORMED;
			return 0;
		}
		if (is_epon_mode) {
			if (desc_len >= 18U &&
			    nnp_pon_load_be16(&rx_buf[12]) == NNP_PON_ETH_P_SLOW &&
			    rx_buf[14] == NNP_PON_SLOW_SUBTYPE_OAM) {
				out->kind = NNP_PON_RX_CTRL_EPON_OAM;
				out->dev_id = NNP_PON_SLOW_SUBTYPE_OAM;
				out->pdu_len = desc_len;
				out->wire_len = desc_len;
				return 0;
			}
			out->kind = NNP_PON_RX_CTRL_MALFORMED;
			return 0;
		}

		/* Strip optional 16-byte `80 81 <gem_be16>` PPU OMCI header */
		if (rem >= 16U + NNP_PON_OMCI_MIN_WIRE &&
		    p[0] == 0x80U && p[1] == 0x81U &&
		    p[3] != 0x0aU && p[3] != 0x0bU) {
			out->had_ppu_hdr = 1U;
			out->gem_or_llid = nnp_pon_load_be16(&p[2]);
			off = 16U;
			p += 16U;
			rem = (uint16_t)(rem - 16U);
		}

		if (p[3] == 0x0aU) {
			if (rem < NNP_PON_OMCI_BASE_WIRE) {
				out->kind = NNP_PON_RX_CTRL_MALFORMED;
				return 0;
			}
			out->kind = NNP_PON_RX_CTRL_ITU_OMCI;
			out->dev_id = 0x0aU;
			out->payload_off = off;
			out->pdu_len = NNP_PON_OMCI_BASE_PDU;
			out->wire_len = NNP_PON_OMCI_BASE_WIRE;
			return 0;
		}
		if (p[3] == 0x0bU) {
			uint16_t clen = nnp_pon_load_be16(&p[8]);

			if (clen > (NNP_PON_OMCI_MAX_PDU - 10U) ||
			    (uint32_t)clen + 14U > (uint32_t)rem) {
				out->kind = NNP_PON_RX_CTRL_MALFORMED;
				return 0;
			}
			out->kind = NNP_PON_RX_CTRL_ITU_OMCI;
			out->dev_id = 0x0bU;
			out->payload_off = off;
			out->pdu_len = (uint16_t)(10U + clen);
			out->wire_len = (uint16_t)(14U + clen);
			return 0;
		}

		out->kind = NNP_PON_RX_CTRL_MALFORMED;
		return 0;
	}

	/*
	 * 2. IEEE 802.3ah EPON OAM (`0x8809`, subtype `0x03`) arriving as normal
	 *    Ethernet frame on `pon0` when `is_epon_mode` is active.
	 */
	if (is_epon_mode && rx_buf && desc_len >= 18U &&
	    desc_len <= NNP_PON_OMCI_MAX_PDU &&
	    nnp_pon_load_be16(&rx_buf[12]) == NNP_PON_ETH_P_SLOW &&
	    rx_buf[14] == NNP_PON_SLOW_SUBTYPE_OAM) {
		out->kind = NNP_PON_RX_CTRL_EPON_OAM;
		out->dev_id = NNP_PON_SLOW_SUBTYPE_OAM;
		out->payload_off = 0U;
		out->pdu_len = desc_len;
		out->wire_len = desc_len;
		out->sync_len64 = sync64;
	}
	return 0;
}

static int nnp_pon_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return (c - 'a') + 10;
	if (c >= 'A' && c <= 'F')
		return (c - 'A') + 10;
	return -1;
}

static bool nnp_pon_is_alnum_ascii(char c)
{
	return (c >= '0' && c <= '9') ||
	       (c >= 'A' && c <= 'Z') ||
	       (c >= 'a' && c <= 'z');
}

static char nnp_pon_toupper_hex(char c)
{
	return (c >= 'a' && c <= 'f') ? (char)(c - ('a' - 'A')) : c;
}

int nnp_pon_parse_sn(const char *sn_in, char out_norm[20], uint8_t out_sn8[8])
{
	size_t len = 0U, i;

	if (!sn_in || !out_norm || !out_sn8)
		return -EINVAL;
	memset(out_norm, 0, 20U);
	memset(out_sn8, 0, 8U);

	while (sn_in[len] != '\0' && len < 24U)
		len++;
	if (len == 0U)
		return 0;

	if (len == 12U) {
		for (i = 0U; i < 4U; ++i) {
			if (!nnp_pon_is_alnum_ascii(sn_in[i]))
				return -EINVAL;
			out_norm[i] = sn_in[i];
			out_sn8[i] = (uint8_t)sn_in[i];
		}
		for (i = 0U; i < 4U; ++i) {
			int hi = nnp_pon_hex_nibble(sn_in[4U + i * 2U]);
			int lo = nnp_pon_hex_nibble(sn_in[5U + i * 2U]);

			if (hi < 0 || lo < 0)
				return -EINVAL;
			out_norm[4U + i * 2U] = nnp_pon_toupper_hex(sn_in[4U + i * 2U]);
			out_norm[5U + i * 2U] = nnp_pon_toupper_hex(sn_in[5U + i * 2U]);
			out_sn8[4U + i] = (uint8_t)((hi << 4) | lo);
		}
		out_norm[12] = '\0';
		return 0;
	}

	if (len == 16U) {
		bool ascii_vendor = true;

		for (i = 0U; i < 8U; ++i) {
			int hi = nnp_pon_hex_nibble(sn_in[i * 2U]);
			int lo = nnp_pon_hex_nibble(sn_in[i * 2U + 1U]);

			if (hi < 0 || lo < 0)
				return -EINVAL;
			out_sn8[i] = (uint8_t)((hi << 4) | lo);
			if (i < 4U && !nnp_pon_is_alnum_ascii((char)out_sn8[i]))
				ascii_vendor = false;
		}
		if (ascii_vendor) {
			for (i = 0U; i < 4U; ++i)
				out_norm[i] = (char)out_sn8[i];
			for (i = 0U; i < 8U; ++i)
				out_norm[4U + i] = nnp_pon_toupper_hex(sn_in[8U + i]);
			out_norm[12] = '\0';
		} else {
			for (i = 0U; i < 16U; ++i)
				out_norm[i] = nnp_pon_toupper_hex(sn_in[i]);
			out_norm[16] = '\0';
		}
		return 0;
	}
	return -EINVAL;
}

int nnp_pon_parse_regid(const char *regid_in, uint8_t out_regid36[36])
{
	const char *s = regid_in;
	size_t len = 0U, i;
	bool is_hex = false;

	if (!regid_in || !out_regid36)
		return -EINVAL;
	memset(out_regid36, 0, 36U);

	if (s[0] == 't' && s[1] == 'e' && s[2] == 'x' && s[3] == 't' && s[4] == ':') {
		s += 5;
	} else if (s[0] == 'h' && s[1] == 'e' && s[2] == 'x' && s[3] == ':') {
		s += 4;
		is_hex = true;
	} else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
		is_hex = true;
	}

	while (s[len] != '\0' && len < 80U)
		len++;
	if (len == 0U)
		return 0;

	if (!is_hex && len == 72U) {
		is_hex = true;
		for (i = 0U; i < 72U; ++i) {
			if (nnp_pon_hex_nibble(s[i]) < 0) {
				is_hex = false;
				break;
			}
		}
	}

	if (is_hex) {
		size_t pairs;

		if (len > 72U || (len & 1U) != 0U)
			return -EINVAL;
		pairs = len / 2U;
		for (i = 0U; i < pairs; ++i) {
			int hi = nnp_pon_hex_nibble(s[i * 2U]);
			int lo = nnp_pon_hex_nibble(s[i * 2U + 1U]);

			if (hi < 0 || lo < 0)
				return -EINVAL;
			out_regid36[i] = (uint8_t)((hi << 4) | lo);
		}
		return 0;
	}

	if (len > 36U)
		return -EINVAL;
	memcpy(out_regid36, s, len);
	return 0;
}

static const uint8_t nnp_pon_aes_sbox[256] = {
	0x63U, 0x7cU, 0x77U, 0x7bU, 0xf2U, 0x6bU, 0x6fU, 0xc5U,
	0x30U, 0x01U, 0x67U, 0x2bU, 0xfeU, 0xd7U, 0xabU, 0x76U,
	0xcaU, 0x82U, 0xc9U, 0x7dU, 0xfaU, 0x59U, 0x47U, 0xf0U,
	0xadU, 0xd4U, 0xa2U, 0xafU, 0x9cU, 0xa4U, 0x72U, 0xc0U,
	0xb7U, 0xfdU, 0x93U, 0x26U, 0x36U, 0x3fU, 0xf7U, 0xccU,
	0x34U, 0xa5U, 0xe5U, 0xf1U, 0x71U, 0xd8U, 0x31U, 0x15U,
	0x04U, 0xc7U, 0x23U, 0xc3U, 0x18U, 0x96U, 0x05U, 0x9aU,
	0x07U, 0x12U, 0x80U, 0xe2U, 0xebU, 0x27U, 0xb2U, 0x75U,
	0x09U, 0x83U, 0x2cU, 0x1aU, 0x1bU, 0x6eU, 0x5aU, 0xa0U,
	0x52U, 0x3bU, 0xd6U, 0xb3U, 0x29U, 0xe3U, 0x2fU, 0x84U,
	0x53U, 0xd1U, 0x00U, 0xedU, 0x20U, 0xfcU, 0xb1U, 0x5bU,
	0x6aU, 0xcbU, 0xbeU, 0x39U, 0x4aU, 0x4cU, 0x58U, 0xcfU,
	0xd0U, 0xefU, 0xaaU, 0xfbU, 0x43U, 0x4dU, 0x33U, 0x85U,
	0x45U, 0xf9U, 0x02U, 0x7fU, 0x50U, 0x3cU, 0x9fU, 0xa8U,
	0x51U, 0xa3U, 0x40U, 0x8fU, 0x92U, 0x9dU, 0x38U, 0xf5U,
	0xbcU, 0xb6U, 0xdaU, 0x21U, 0x10U, 0xffU, 0xf3U, 0xd2U,
	0xcdU, 0x0cU, 0x13U, 0xecU, 0x5fU, 0x97U, 0x44U, 0x17U,
	0xc4U, 0xa7U, 0x7eU, 0x3dU, 0x64U, 0x5dU, 0x19U, 0x73U,
	0x60U, 0x81U, 0x4fU, 0xdcU, 0x22U, 0x2aU, 0x90U, 0x88U,
	0x46U, 0xeeU, 0xb8U, 0x14U, 0xdeU, 0x5eU, 0x0bU, 0xdbU,
	0xe0U, 0x32U, 0x3aU, 0x0aU, 0x49U, 0x06U, 0x24U, 0x5cU,
	0xc2U, 0xd3U, 0xacU, 0x62U, 0x91U, 0x95U, 0xe4U, 0x79U,
	0xe7U, 0xc8U, 0x37U, 0x6dU, 0x8dU, 0xd5U, 0x4eU, 0xa9U,
	0x6cU, 0x56U, 0xf4U, 0xeaU, 0x65U, 0x7aU, 0xaeU, 0x08U,
	0xbaU, 0x78U, 0x25U, 0x2eU, 0x1cU, 0xa6U, 0xb4U, 0xc6U,
	0xe8U, 0xddU, 0x74U, 0x1fU, 0x4bU, 0xbdU, 0x8bU, 0x8aU,
	0x70U, 0x3eU, 0xb5U, 0x66U, 0x48U, 0x03U, 0xf6U, 0x0eU,
	0x61U, 0x35U, 0x57U, 0xb9U, 0x86U, 0xc1U, 0x1dU, 0x9eU,
	0xe1U, 0xf8U, 0x98U, 0x11U, 0x69U, 0xd9U, 0x8eU, 0x94U,
	0x9bU, 0x1eU, 0x87U, 0xe9U, 0xceU, 0x55U, 0x28U, 0xdfU,
	0x8cU, 0xa1U, 0x89U, 0x0dU, 0xbfU, 0xe6U, 0x42U, 0x68U,
	0x41U, 0x99U, 0x2dU, 0x0fU, 0xb0U, 0x54U, 0xbbU, 0x16U,
};

static uint8_t nnp_pon_aes_xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1bU : 0x00U));
}

NNP_PON_NOINLINE void nnp_pon_aes128_encrypt_block(const uint8_t key[16],
						   const uint8_t in[16],
						   uint8_t out[16])
{
	static const uint8_t rcon[10] = {
		0x01U, 0x02U, 0x04U, 0x08U, 0x10U,
		0x20U, 0x40U, 0x80U, 0x1bU, 0x36U,
	};
	uint8_t rk[176];
	uint8_t state[16];
	unsigned int i, r, c;

	memcpy(rk, key, 16U);
	for (i = 4U; i < 44U; ++i) {
		uint8_t t[4];

		memcpy(t, &rk[(i - 1U) * 4U], 4U);
		if ((i & 3U) == 0U) {
			uint8_t tmp = t[0];

			t[0] = (uint8_t)(nnp_pon_aes_sbox[t[1]] ^ rcon[(i / 4U) - 1U]);
			t[1] = nnp_pon_aes_sbox[t[2]];
			t[2] = nnp_pon_aes_sbox[t[3]];
			t[3] = nnp_pon_aes_sbox[tmp];
		}
		rk[i * 4U + 0U] = (uint8_t)(rk[(i - 4U) * 4U + 0U] ^ t[0]);
		rk[i * 4U + 1U] = (uint8_t)(rk[(i - 4U) * 4U + 1U] ^ t[1]);
		rk[i * 4U + 2U] = (uint8_t)(rk[(i - 4U) * 4U + 2U] ^ t[2]);
		rk[i * 4U + 3U] = (uint8_t)(rk[(i - 4U) * 4U + 3U] ^ t[3]);
	}

	for (i = 0U; i < 16U; ++i)
		state[i] = (uint8_t)(in[i] ^ rk[i]);

	for (r = 1U; r <= 10U; ++r) {
		uint8_t t;

		for (i = 0U; i < 16U; ++i)
			state[i] = nnp_pon_aes_sbox[state[i]];

		t = state[1];
		state[1] = state[5];
		state[5] = state[9];
		state[9] = state[13];
		state[13] = t;

		t = state[2];
		state[2] = state[10];
		state[10] = t;
		t = state[6];
		state[6] = state[14];
		state[14] = t;

		t = state[15];
		state[15] = state[11];
		state[11] = state[7];
		state[7] = state[3];
		state[3] = t;

		if (r < 10U) {
			for (c = 0U; c < 4U; ++c) {
				uint8_t *col = &state[c * 4U];
				uint8_t a0 = col[0], a1 = col[1];
				uint8_t a2 = col[2], a3 = col[3];
				uint8_t tm = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);

				col[0] ^= (uint8_t)(tm ^ nnp_pon_aes_xtime((uint8_t)(a0 ^ a1)));
				col[1] ^= (uint8_t)(tm ^ nnp_pon_aes_xtime((uint8_t)(a1 ^ a2)));
				col[2] ^= (uint8_t)(tm ^ nnp_pon_aes_xtime((uint8_t)(a2 ^ a3)));
				col[3] ^= (uint8_t)(tm ^ nnp_pon_aes_xtime((uint8_t)(a3 ^ a0)));
			}
		}

		for (i = 0U; i < 16U; ++i)
			state[i] ^= rk[r * 16U + i];
	}

	memcpy(out, state, 16U);
	nnp_pon_wipe(rk, sizeof(rk));
	nnp_pon_wipe(state, sizeof(state));
}

static void nnp_pon_cmac_subkey(const uint8_t in[16], uint8_t out[16])
{
	uint8_t carry = 0U;
	int i;

	for (i = 15; i >= 0; --i) {
		uint8_t next = (in[i] & 0x80U) ? 1U : 0U;

		out[i] = (uint8_t)((in[i] << 1) | carry);
		carry = next;
	}
	if ((in[0] & 0x80U) != 0U)
		out[15] ^= 0x87U;
}

static void nnp_pon_aes_cmac_prefixed(const uint8_t key[16], bool has_prefix,
				      uint8_t prefix_byte, const uint8_t *msg,
				      size_t msg_len, uint8_t out_mac[16])
{
	uint8_t zero[16];
	uint8_t l[16], k1[16], k2[16], x[16], y[16], m_last[16];
	size_t total_len = (has_prefix ? 1U : 0U) + msg_len;
	size_t n, i, j, rem;
	bool complete;

	memset(zero, 0, sizeof(zero));
	memset(x, 0, sizeof(x));
	nnp_pon_aes128_encrypt_block(key, zero, l);
	nnp_pon_cmac_subkey(l, k1);
	nnp_pon_cmac_subkey(k1, k2);

	n = (total_len + 15U) / 16U;
	if (n == 0U) {
		n = 1U;
		complete = false;
	} else {
		complete = (total_len % 16U) == 0U;
	}

	if (complete) {
		for (i = 0U; i < 16U; ++i) {
			size_t idx = (n - 1U) * 16U + i;
			uint8_t b = (has_prefix && idx == 0U) ? prefix_byte :
				    msg[idx - (has_prefix ? 1U : 0U)];

			m_last[i] = (uint8_t)(b ^ k1[i]);
		}
	} else {
		rem = total_len % 16U;
		memset(m_last, 0, sizeof(m_last));
		for (i = 0U; i < rem; ++i) {
			size_t idx = (n - 1U) * 16U + i;
			uint8_t b = (has_prefix && idx == 0U) ? prefix_byte :
				    msg[idx - (has_prefix ? 1U : 0U)];

			m_last[i] = b;
		}
		m_last[rem] = 0x80U;
		for (i = 0U; i < 16U; ++i)
			m_last[i] ^= k2[i];
	}

	for (i = 0U; i < n - 1U; ++i) {
		for (j = 0U; j < 16U; ++j) {
			size_t idx = i * 16U + j;
			uint8_t b = (has_prefix && idx == 0U) ? prefix_byte :
				    msg[idx - (has_prefix ? 1U : 0U)];

			y[j] = (uint8_t)(x[j] ^ b);
		}
		nnp_pon_aes128_encrypt_block(key, y, x);
	}
	for (j = 0U; j < 16U; ++j)
		y[j] = (uint8_t)(x[j] ^ m_last[j]);
	nnp_pon_aes128_encrypt_block(key, y, out_mac);

	nnp_pon_wipe(l, sizeof(l));
	nnp_pon_wipe(k1, sizeof(k1));
	nnp_pon_wipe(k2, sizeof(k2));
	nnp_pon_wipe(x, sizeof(x));
	nnp_pon_wipe(y, sizeof(y));
	nnp_pon_wipe(m_last, sizeof(m_last));
}

void nnp_pon_aes_cmac128(const uint8_t key[16], const uint8_t *msg,
			 size_t len, uint8_t out_mac[16])
{
	nnp_pon_aes_cmac_prefixed(key, false, 0U, msg, len, out_mac);
}

void nnp_pon_derive_keys_from_msk(const uint8_t msk[16],
				  const uint8_t sn8[8],
				  const uint8_t pon_tag8[8],
				  struct nnp_pon_itu_keys *out)
{
	static const uint8_t session_str[8] = {
		'S', 'e', 's', 's', 'i', 'o', 'n', 'K',
	};
	static const uint8_t omci_ik_str[16] = {
		'O', 'M', 'C', 'I', 'I', 'n', 't', 'e',
		'g', 'r', 'i', 't', 'y', 'K', 'e', 'y',
	};
	/*
	 * FG-W3-060b Silicon / ITU-T G.987.3 §15.2 Law:
	 * Label is 16-byte ASCII `"PLOAMIntegrtyKey"` (omits second 'i'!).
	 */
	static const uint8_t ploam_ik_str[16] = {
		'P', 'L', 'O', 'A', 'M', 'I', 'n', 't',
		'e', 'g', 'r', 't', 'y', 'K', 'e', 'y',
	};
	static const uint8_t kek_str[16] = {
		'K', 'e', 'y', 'E', 'n', 'c', 'r', 'y',
		'p', 't', 'i', 'o', 'n', 'K', 'e', 'y',
	};
	uint8_t sk_in[24];

	if (!msk || !sn8 || !pon_tag8 || !out)
		return;

	memcpy(out->msk, msk, 16U);
	memcpy(&sk_in[0], sn8, 8U);
	memcpy(&sk_in[8], pon_tag8, 8U);
	memcpy(&sk_in[16], session_str, 8U);

	nnp_pon_aes_cmac128(msk, sk_in, 24U, out->sk);
	nnp_pon_aes_cmac128(out->sk, omci_ik_str, 16U, out->omci_ik);
	nnp_pon_aes_cmac128(out->sk, ploam_ik_str, 16U, out->ploam_ik);
	nnp_pon_aes_cmac128(out->sk, kek_str, 16U, out->kek);
	nnp_pon_wipe(sk_in, sizeof(sk_in));
}

void nnp_pon_derive_keys_from_regid(const uint8_t regid36[36],
				    const uint8_t sn8[8],
				    const uint8_t pon_tag8[8],
				    struct nnp_pon_itu_keys *out)
{
	static const uint8_t def_key[16] = {
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
	};
	uint8_t msk[16];

	if (!regid36 || !sn8 || !pon_tag8 || !out)
		return;
	nnp_pon_aes_cmac128(def_key, regid36, 36U, msk);
	nnp_pon_derive_keys_from_msk(msk, sn8, pon_tag8, out);
	nnp_pon_wipe(msk, sizeof(msk));
}

void nnp_pon_calc_ploam_mic8(const uint8_t opt_ploam_ik[16],
			     const uint8_t ploam40[40], uint8_t dir,
			     uint8_t out_mic8[8])
{
	static const uint8_t def_key[16] = {
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
	};
	uint8_t mac[16];
	const uint8_t *k = opt_ploam_ik ? opt_ploam_ik : def_key;

	nnp_pon_aes_cmac_prefixed(k, true, dir, ploam40, 40U, mac);
	memcpy(out_mic8, mac, 8U);
	nnp_pon_wipe(mac, sizeof(mac));
}

void nnp_pon_calc_omci_mic4(const uint8_t omci_ik[16],
			    const uint8_t *pdu, size_t pdu_len,
			    uint8_t dir, uint8_t out_mic4[4])
{
	uint8_t mac[16];

	nnp_pon_aes_cmac_prefixed(omci_ik, true, dir, pdu, pdu_len, mac);
	memcpy(out_mic4, mac, 4U);
	nnp_pon_wipe(mac, sizeof(mac));
}

uint32_t nnp_pon_calc_gpon_omci_crc32(const uint8_t *pdu, size_t pdu_len)
{
	uint32_t crc = 0xffffffffU;
	size_t i;
	int b;

	for (i = 0U; i < pdu_len; ++i) {
		crc ^= ((uint32_t)pdu[i] << 24);
		for (b = 0; b < 8; ++b) {
			crc = (crc & 0x80000000U) ?
			      ((crc << 1) ^ 0x04c11db7U) :
			      (crc << 1);
		}
	}
	return ~crc;
}

void nnp_pon_synthesize_omci_rx_trampoline12(uint64_t out_words[12])
{
	if (!out_words)
		return;
	out_words[0]  = 0x0701400018280523ULL; /* LD_META SPR[5]  <- meta+20 */
	out_words[1]  = 0x0707800018100523ULL; /* LD_META SPR[30] <- meta+8  */
	out_words[2]  = 0x0704000018580523ULL; /* LD_META SPR[16] <- meta+44 */
	out_words[3]  = 0x010144001e000525ULL; /* MOVI SPR[5][31:16]  <- 0x0f00 */
	out_words[4]  = 0x01078e0334000528ULL; /* MOVI SPR[30][31:26] <- 0x19 (w1 BIT(15)) */
	out_words[5]  = 0x0000000000000000ULL; /* NOP (1-cycle RAW hazard slot) */
	out_words[6]  = 0x040000280000029bULL; /* ST_META meta+20 <- SPR[5]  */
	out_words[7]  = 0x040000f00000011bULL; /* ST_META meta+8  <- SPR[30] */
	out_words[8]  = 0x0400008000000799ULL; /* ST_META meta+60 <- SPR[16] */
	out_words[9]  = 0x0018000000000000ULL; /* END_DONE */
	out_words[10] = PPU_INST_IDLE;
	out_words[11] = PPU_INST_IDLE;
}

int nnp_pon_synthesize_uni0_stub8(uint16_t uni_common_pc,
				  uint64_t out_words[8])
{
	if (!out_words || uni_common_pc == 0U || uni_common_pc >= 0x4000U)
		return -EINVAL;
	/*
	 * Must match `nnp-pkg` `ad[14..49]` contract for `uni_common_pc`:
	 * `uni_common_pc` loads `SPR[4] <- meta+52` and overwrites
	 * `SPR[4][5:0] <- SPR[3][31:26]` and `SPR[4][10:8] <- SPR[2][2:0]`.
	 * Setting `SPR[3][31:26] = 0` and `SPR[2] = 0` prevents stale thread
	 * registers (e.g. Wi-Fi vports 16/17/49/50) from corrupting `in_port=0`.
	 */
	out_words[0] = 0x0700c00018580523ULL; /* LD_META SPR[3] <- meta+44 (0x1858) */
	out_words[1] = 0x0100800000008522ULL; /* MOVI SPR[2][2:0] <- 0, clr=1 */
	out_words[2] = 0x0100f40000000525ULL; /* MOVI SPR[3][31:26] <- 0, clr=0 */
	out_words[3] = 0x0000000000000000ULL; /* NOP (1-cycle RAW hazard slot) */
	out_words[4] = 0x040000180000059bULL; /* ST_META meta+44 (0x1858) <- SPR[3] */
	out_words[5] = (0x0108ULL << 48) |
		       (((uint64_t)uni_common_pc & 0xffffULL) << 15) |
		       0x0520ULL;             /* BR uni_common_pc */
	out_words[6] = PPU_INST_IDLE;
	out_words[7] = PPU_INST_IDLE;
	return 0;
}

static bool nnp_pon_tpid_is_vlan(uint16_t tpid)
{
	return tpid == 0x8100U || tpid == 0x88a8U;
}

int nnp_pon_validate_vlan_cfg(const struct nnp_pon_vlan_cfg *cfg)
{
	if (!cfg)
		return -EINVAL;
	if (cfg->mode == NNP_PON_VLAN_MODE_PASS)
		return 0;
	if (cfg->mode != NNP_PON_VLAN_MODE_TRANSLATE &&
	    cfg->mode != NNP_PON_VLAN_MODE_PUSH_ANI)
		return -EINVAL;
	if (cfg->ani_vid == 0U || cfg->ani_vid >= 4095U)
		return -EINVAL;
	if (cfg->mode == NNP_PON_VLAN_MODE_TRANSLATE &&
	    (cfg->uni_vid == 0U || cfg->uni_vid >= 4095U))
		return -EINVAL;
	if (cfg->ani_pbit != NNP_PON_PBIT_PRESERVE && cfg->ani_pbit > 7U)
		return -EINVAL;
	return 0;
}

int nnp_pon_rewrite_vlan_frame(const struct nnp_pon_vlan_cfg *cfg,
			       bool is_tx,
			       const uint8_t *in_frame, size_t in_len,
			       uint8_t *out_frame, size_t out_cap,
			       size_t *out_len)
{
	uint16_t tpid, tci, vid, new_tci;
	int err;

	if (!cfg || !in_frame || !out_frame || !out_len || out_frame == in_frame)
		return -EINVAL;
	if (in_len < 14U)
		return -EMSGSIZE;
	err = nnp_pon_validate_vlan_cfg(cfg);
	if (err != 0)
		return err;

	if (cfg->mode == NNP_PON_VLAN_MODE_PASS) {
		if (out_cap < in_len)
			return -EMSGSIZE;
		memcpy(out_frame, in_frame, in_len);
		*out_len = in_len;
		return 0;
	}

	tpid = ((uint16_t)in_frame[12] << 8) | (uint16_t)in_frame[13];

	if (cfg->mode == NNP_PON_VLAN_MODE_TRANSLATE) {
		uint16_t expect_vid = is_tx ? cfg->uni_vid : cfg->ani_vid;
		uint16_t target_vid = is_tx ? cfg->ani_vid : cfg->uni_vid;

		if (in_len < 18U || !nnp_pon_tpid_is_vlan(tpid)) {
			if (cfg->drop_unmatched)
				return -ENOENT;
			if (out_cap < in_len)
				return -EMSGSIZE;
			memcpy(out_frame, in_frame, in_len);
			*out_len = in_len;
			return 0;
		}
		tci = ((uint16_t)in_frame[14] << 8) | (uint16_t)in_frame[15];
		vid = tci & 0x0fffU;
		if (vid != expect_vid) {
			if (cfg->drop_unmatched)
				return -ENOENT;
			if (out_cap < in_len)
				return -EMSGSIZE;
			memcpy(out_frame, in_frame, in_len);
			*out_len = in_len;
			return 0;
		}
		if (out_cap < in_len)
			return -EMSGSIZE;
		memcpy(out_frame, in_frame, in_len);
		if (is_tx && cfg->ani_pbit != NNP_PON_PBIT_PRESERVE)
			new_tci = (uint16_t)(((uint16_t)(cfg->ani_pbit & 7U) << 13) |
					     (tci & 0x1000U) |
					     (target_vid & 0x0fffU));
		else
			new_tci = (uint16_t)((tci & 0xf000U) |
					     (target_vid & 0x0fffU));
		out_frame[14] = (uint8_t)(new_tci >> 8);
		out_frame[15] = (uint8_t)(new_tci & 0xffU);
		*out_len = in_len;
		return 0;
	}

	/* NNP_PON_VLAN_MODE_PUSH_ANI */
	if (is_tx) {
		uint8_t pcp = (cfg->ani_pbit != NNP_PON_PBIT_PRESERVE) ?
			      (cfg->ani_pbit & 7U) : 0U;

		/*
		 * PUSH_ANI is an untagged-UNI -> tagged-ANI rule.  Frames that
		 * already carry a VLAN tag (e.g. PPPoE / IPTV 802.1Q subinterfaces)
		 * belong to their own PASS/TRANSLATE flow and must not be
		 * double-tagged here, otherwise the OLT drops them.
		 */
		if (nnp_pon_tpid_is_vlan(tpid)) {
			if (cfg->drop_unmatched)
				return -ENOENT;
			if (out_cap < in_len)
				return -EMSGSIZE;
			memcpy(out_frame, in_frame, in_len);
			*out_len = in_len;
			return 0;
		}

		if (out_cap < in_len + 4U)
			return -EMSGSIZE;
		new_tci = (uint16_t)(((uint16_t)pcp << 13) |
				     (cfg->ani_vid & 0x0fffU));
		memcpy(out_frame, in_frame, 12U);
		out_frame[12] = 0x81U;
		out_frame[13] = 0x00U;
		out_frame[14] = (uint8_t)(new_tci >> 8);
		out_frame[15] = (uint8_t)(new_tci & 0xffU);
		memcpy(out_frame + 16U, in_frame + 12U, in_len - 12U);
		*out_len = in_len + 4U;
		return 0;
	}

	/* RX (`ANI -> UNI`) in `PUSH_ANI`: pop outer `ani_vid` tag */
	if (in_len < 18U || !nnp_pon_tpid_is_vlan(tpid)) {
		if (cfg->drop_unmatched)
			return -ENOENT;
		if (out_cap < in_len)
			return -EMSGSIZE;
		memcpy(out_frame, in_frame, in_len);
		*out_len = in_len;
		return 0;
	}
	tci = ((uint16_t)in_frame[14] << 8) | (uint16_t)in_frame[15];
	vid = tci & 0x0fffU;
	if (vid != cfg->ani_vid) {
		if (cfg->drop_unmatched)
			return -ENOENT;
		if (out_cap < in_len)
			return -EMSGSIZE;
		memcpy(out_frame, in_frame, in_len);
		*out_len = in_len;
		return 0;
	}
	if (out_cap < in_len - 4U)
		return -EMSGSIZE;
	memcpy(out_frame, in_frame, 12U);
	memcpy(out_frame + 12U, in_frame + 16U, in_len - 16U);
	*out_len = in_len - 4U;
	return 0;
}

static void nnp_pon_recompute_dual_msk(struct nnp_pon_ploam_fsm *fsm)
{
	uint8_t zero_regid[36];
	size_t i;
	bool nz = false;

	memset(zero_regid, 0, sizeof(zero_regid));
	for (i = 0U; i < 36U; ++i) {
		if (fsm->regid36[i] != 0U) {
			nz = true;
			break;
		}
	}
	fsm->has_nonzero_regid = nz ? 1U : 0U;
	nnp_pon_derive_keys_from_regid(fsm->regid36, fsm->sn8,
				       fsm->pon_tag8, &fsm->pri_keys);
	nnp_pon_derive_keys_from_regid(zero_regid, fsm->sn8,
				       fsm->pon_tag8, &fsm->alt_keys);
	fsm->keys_derived = 1U;
	fsm->msk_locked = nz ? 0U : 1U;
}

static void nnp_pon_ploam_reset_activation(struct nnp_pon_ploam_fsm *fsm)
{
	fsm->onu_state = fsm->emergency_stop ? 7U : 1U;
	fsm->onu_id = NNP_PON_ONU_ID_BROADCAST_XGP;
	fsm->eqd = 0U;
	memset(fsm->data_alloc_ids, 0, sizeof(fsm->data_alloc_ids));
	memset(fsm->uc_key_valid, 0, sizeof(fsm->uc_key_valid));
	if (fsm->has_nonzero_regid)
		fsm->msk_locked = 0U;
}

void nnp_pon_ploam_fsm_init(struct nnp_pon_ploam_fsm *fsm, uint8_t pon_mode)
{
	static const uint8_t def_sn[8] = { 'Z', 'T', 'E', 'G', 0, 0, 0, 1 };

	if (!fsm)
		return;
	memset(fsm, 0, sizeof(*fsm));
	fsm->pon_mode = nnp_pon_mode_is_valid(pon_mode) ?
			pon_mode : NNP_PON_MODE_XGPON;
	fsm->onu_state = 1U;
	fsm->onu_id = NNP_PON_ONU_ID_BROADCAST_XGP;
	memcpy(fsm->sn8, def_sn, 8U);
	nnp_pon_recompute_dual_msk(fsm);
}

void nnp_pon_ploam_set_credentials(struct nnp_pon_ploam_fsm *fsm,
				   const uint8_t sn8[8],
				   const uint8_t regid36[36],
				   const uint8_t opt_pon_tag8[8])
{
	if (!fsm)
		return;
	if (sn8)
		memcpy(fsm->sn8, sn8, 8U);
	if (regid36)
		memcpy(fsm->regid36, regid36, 36U);
	if (opt_pon_tag8)
		memcpy(fsm->pon_tag8, opt_pon_tag8, 8U);
	nnp_pon_recompute_dual_msk(fsm);
}

bool nnp_pon_ploam_verify_or_autolock_omci(struct nnp_pon_ploam_fsm *fsm,
					   const uint8_t *omci_wire,
					   size_t wire_len)
{
	uint8_t mic[4];
	size_t pdu_len;

	if (!fsm || !omci_wire || wire_len < NNP_PON_OMCI_MIN_WIRE)
		return false;
	if (!nnp_pon_mode_is_xgmac(fsm->pon_mode))
		return true;
	if (!fsm->keys_derived)
		return false;

	pdu_len = wire_len - 4U;
	nnp_pon_calc_omci_mic4(fsm->pri_keys.omci_ik, omci_wire, pdu_len,
			       0x01U, mic);
	if (memcmp(mic, omci_wire + pdu_len, 4U) == 0) {
		if (fsm->msk_locked == 0U)
			fsm->msk_locked = 1U;
		return true;
	}
	if (fsm->msk_locked == 0U && fsm->has_nonzero_regid) {
		nnp_pon_calc_omci_mic4(fsm->alt_keys.omci_ik, omci_wire,
				       pdu_len, 0x01U, mic);
		if (memcmp(mic, omci_wire + pdu_len, 4U) == 0) {
			fsm->pri_keys = fsm->alt_keys;
			fsm->msk_locked = 2U;
			return true;
		}
	}
	return false;
}

static bool nnp_pon_verify_ds_ploam_mic(struct nnp_pon_ploam_fsm *fsm,
					const uint8_t ds48[48],
					bool use_derived_ik)
{
	uint8_t mic[8];

	if (!use_derived_ik || !fsm->keys_derived) {
		nnp_pon_calc_ploam_mic8(NULL, ds48, 0x01U, mic);
		return memcmp(mic, ds48 + 40U, 8U) == 0;
	}

	nnp_pon_calc_ploam_mic8(fsm->pri_keys.ploam_ik, ds48, 0x01U, mic);
	if (memcmp(mic, ds48 + 40U, 8U) == 0) {
		if (fsm->msk_locked == 0U)
			fsm->msk_locked = 1U;
		return true;
	}
	if (fsm->msk_locked == 0U && fsm->has_nonzero_regid) {
		nnp_pon_calc_ploam_mic8(fsm->alt_keys.ploam_ik, ds48,
					0x01U, mic);
		if (memcmp(mic, ds48 + 40U, 8U) == 0) {
			fsm->pri_keys = fsm->alt_keys;
			fsm->msk_locked = 2U;
			return true;
		}
	}
	/* Some OLTs sign unicast O4/early-O5 PLOAMs with default 0x55 key prior to Registration */
	nnp_pon_calc_ploam_mic8(NULL, ds48, 0x01U, mic);
	return memcmp(mic, ds48 + 40U, 8U) == 0;
}

static void nnp_pon_sign_us_ploam(const struct nnp_pon_ploam_fsm *fsm,
				  uint8_t us48[48])
{
	const uint8_t *ik = NULL;

	if (us48[2] != NNP_PON_PLOAM_US_SERIAL_NUM &&
	    us48[2] != NNP_PON_PLOAM_US_REGISTRATION &&
	    fsm->keys_derived)
		ik = fsm->pri_keys.ploam_ik;
	nnp_pon_calc_ploam_mic8(ik, us48, 0x02U, us48 + 40U);
}

static void nnp_pon_build_us_ack(const struct nnp_pon_ploam_fsm *fsm,
				 uint8_t seq_no, uint8_t out_us48[48])
{
	memset(out_us48, 0, 48U);
	out_us48[0] = (uint8_t)((fsm->onu_id >> 8) & 0x03U);
	out_us48[1] = (uint8_t)(fsm->onu_id & 0xffU);
	out_us48[2] = NNP_PON_PLOAM_US_ACK;
	out_us48[3] = seq_no;
	nnp_pon_sign_us_ploam(fsm, out_us48);
}

int nnp_pon_ploam_process_ds48(struct nnp_pon_ploam_fsm *fsm,
			       const uint8_t ds48[48],
			       const uint8_t opt_rand16[16],
			       struct nnp_pon_ploam_out *out)
{
	/* ITU-T G.987.3 §13.3.3.1 16B ASCII pi confirmation constant */
	static const uint8_t pi_pad[16] = {
		'3', '1', '4', '1', '5', '9', '2', '6',
		'5', '3', '5', '8', '9', '7', '9', '3',
	};
	uint16_t msg_onu;
	uint8_t msg_id, seq_no;

	if (!fsm || !ds48 || !out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	msg_onu = (uint16_t)((((uint16_t)ds48[0] << 8) | ds48[1]) & 0x03ffU);
	msg_id = ds48[2];
	seq_no = ds48[3];

	if (fsm->emergency_stop && msg_id != NNP_PON_PLOAM_DS_DISABLE_SN)
		return 0;

	switch (msg_id) {
	case NNP_PON_PLOAM_DS_SYS_PROFILE:
		/*
		 * 0x17 is not a G.987.3 downstream PLOAM message type; the
		 * legacy npu-pon driver ignored it.  Treating its payload as
		 * a PON tag corrupts the derived MSK/IK and breaks O5
		 * registration, so ignore unknown message types.
		 */
		return 0;

	case NNP_PON_PLOAM_DS_BURST_PROF:
		if (msg_onu != NNP_PON_ONU_ID_BROADCAST_XGP &&
		    msg_onu != NNP_PON_ONU_ID_BROADCAST_XGS &&
		    msg_onu != fsm->onu_id)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48,
						 msg_onu == fsm->onu_id &&
						 fsm->onu_state == 5U))
			return -EBADMSG;
		if (fsm->onu_state < 3U) {
			fsm->onu_state = 3U;
		} else if (fsm->onu_state == 5U && msg_onu == fsm->onu_id) {
			nnp_pon_build_us_ack(fsm, seq_no, out->tx_ploam48);
			out->hw_actions |= NNP_PON_ACT_SEND_PLOAM;
		}
		return 0;

	case NNP_PON_PLOAM_DS_ASSIGN_ONUID: {
		uint16_t new_id;

		if (fsm->onu_state != 3U)
			return 0;
		if (msg_onu != NNP_PON_ONU_ID_BROADCAST_XGP &&
		    msg_onu != NNP_PON_ONU_ID_BROADCAST_XGS)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, false))
			return -EBADMSG;
		if (memcmp(ds48 + 6U, fsm->sn8, 8U) != 0)
			return 0;
		new_id = (uint16_t)((((uint16_t)ds48[4] << 8) | ds48[5]) &
				    0x03ffU);
		if (new_id >= NNP_PON_ONU_ID_BROADCAST_XGS)
			return -EINVAL;
		fsm->onu_id = new_id;
		fsm->onu_state = 4U;
		out->hw_actions |= NNP_PON_ACT_PROG_ONUID_OMCC |
				   NNP_PON_ACT_PROG_TCONT;
		out->tcont_slot = 0U;
		out->tcont_enable = 1U;
		out->tcont_alloc_id = new_id;
		return 0;
	}

	case NNP_PON_PLOAM_DS_RANGING_TIME:
		if (msg_onu != fsm->onu_id)
			return 0;
		if (fsm->onu_state != 5U &&
		    !(fsm->onu_state == 4U && (ds48[4] & 0x01U)))
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, true))
			return -EBADMSG;
		fsm->eqd = ((uint32_t)ds48[5] << 24) |
			   ((uint32_t)ds48[6] << 16) |
			   ((uint32_t)ds48[7] << 8) |
			   (uint32_t)ds48[8];
		fsm->onu_state = 5U;
		nnp_pon_build_us_ack(fsm, seq_no, out->tx_ploam48);
		out->hw_actions |= NNP_PON_ACT_PROG_EQD |
				   NNP_PON_ACT_SEND_PLOAM;
		return 0;

	case NNP_PON_PLOAM_DS_REQ_REG:
		if (fsm->onu_state != 5U || msg_onu != fsm->onu_id)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, true))
			return -EBADMSG;
		memset(out->tx_ploam48, 0, 48U);
		out->tx_ploam48[0] = (uint8_t)((fsm->onu_id >> 8) & 0x03U);
		out->tx_ploam48[1] = (uint8_t)(fsm->onu_id & 0xffU);
		out->tx_ploam48[2] = NNP_PON_PLOAM_US_REGISTRATION;
		out->tx_ploam48[3] = seq_no;
		memcpy(out->tx_ploam48 + 4U,
		       (fsm->msk_locked == 2U) ? out->tx_ploam48 + 4U :
						 fsm->regid36,
		       (fsm->msk_locked == 2U) ? 0U : 36U);
		nnp_pon_sign_us_ploam(fsm, out->tx_ploam48);
		out->hw_actions |= NNP_PON_ACT_SEND_PLOAM;
		return 0;

	case NNP_PON_PLOAM_DS_ASSIGN_ALLOC: {
		uint16_t alloc_id;
		uint8_t flag, slot, free_slot = 0U, match_slot = 0U;

		if (fsm->onu_state != 5U || msg_onu != fsm->onu_id)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, true))
			return -EBADMSG;
		alloc_id = (uint16_t)((((uint16_t)ds48[4] << 8) | ds48[5]) &
				      0x3fffU);
		flag = ds48[6];
		if (alloc_id < 256U)
			return -EINVAL;

		for (slot = 1U; slot <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++slot) {
			uint16_t cur = fsm->data_alloc_ids[slot - 1U];

			if (cur == alloc_id) {
				match_slot = slot;
				break;
			}
			if (free_slot == 0U && cur == 0U)
				free_slot = slot;
		}
		if (flag == 0U || flag == 1U) {
			uint8_t use_slot = match_slot ? match_slot : free_slot;

			if (use_slot == 0U)
				return -ENOSPC;
			fsm->data_alloc_ids[use_slot - 1U] = alloc_id;
			out->hw_actions |= NNP_PON_ACT_PROG_TCONT;
			out->tcont_slot = use_slot;
			out->tcont_enable = 1U;
			out->tcont_alloc_id = alloc_id;
		} else if (flag == 0xffU) {
			if (match_slot != 0U) {
				fsm->data_alloc_ids[match_slot - 1U] = 0U;
				out->hw_actions |= NNP_PON_ACT_PROG_TCONT;
				out->tcont_slot = match_slot;
				out->tcont_enable = 0U;
				out->tcont_alloc_id = 0U;
			}
		} else {
			return -EINVAL;
		}
		nnp_pon_build_us_ack(fsm, seq_no, out->tx_ploam48);
		out->hw_actions |= NNP_PON_ACT_SEND_PLOAM;
		return 0;
	}

	case NNP_PON_PLOAM_DS_KEY_CONTROL: {
		uint8_t ctrl_flag = ds48[5];
		uint8_t key_idx = ds48[6] & 0x03U;
		uint8_t name_in[32];
		size_t k;

		if (fsm->onu_state != 5U || msg_onu != fsm->onu_id)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, true))
			return -EBADMSG;
		if (key_idx == 0U)
			key_idx = 1U;

		memset(out->tx_ploam48, 0, 48U);
		out->tx_ploam48[0] = (uint8_t)((fsm->onu_id >> 8) & 0x03U);
		out->tx_ploam48[1] = (uint8_t)(fsm->onu_id & 0xffU);
		out->tx_ploam48[2] = NNP_PON_PLOAM_US_KEY_REPORT;
		out->tx_ploam48[3] = seq_no;
		out->tx_ploam48[5] = key_idx;

		if (ctrl_flag == 0U) {
			if (!fsm->uc_key_valid[key_idx] ||
			    fsm->uc_key_seq[key_idx] != seq_no) {
				if (opt_rand16) {
					memcpy(fsm->uc_key[key_idx],
					       opt_rand16, 16U);
				} else {
					for (k = 0U; k < 16U; ++k)
						fsm->uc_key[key_idx][k] =
							(uint8_t)(0xa5U ^ seq_no ^ (uint8_t)k);
				}
				fsm->uc_key_seq[key_idx] = seq_no;
				fsm->uc_key_valid[key_idx] = 1U;
			}
			out->tx_ploam48[4] = 0U; /* New key */
			nnp_pon_aes128_encrypt_block(fsm->pri_keys.kek,
						     fsm->uc_key[key_idx],
						     out->tx_ploam48 + 8U);
		} else if (ctrl_flag == 1U) {
			/*
			 * ITU-T G.987.3 §13.3.3.1 key confirmation: the
			 * Key_Report payload for an existing key is
			 * AES-CMAC(KEK, UC_key || "3141592653589793").
			 * A previously unseen key index is generated first.
			 */
			if (!fsm->uc_key_valid[key_idx]) {
				if (opt_rand16) {
					memcpy(fsm->uc_key[key_idx],
					       opt_rand16, 16U);
				} else {
					for (k = 0U; k < 16U; ++k)
						fsm->uc_key[key_idx][k] =
							(uint8_t)(0xa5U ^ seq_no ^ (uint8_t)k);
				}
				fsm->uc_key_seq[key_idx] = seq_no;
				fsm->uc_key_valid[key_idx] = 1U;
			}
			memcpy(&name_in[0], fsm->uc_key[key_idx], 16U);
			memcpy(&name_in[16], pi_pad, 16U);
			out->tx_ploam48[4] = 1U; /* Confirm existing key */
			nnp_pon_aes_cmac128(fsm->pri_keys.kek, name_in, 32U,
					    out->tx_ploam48 + 8U);
			memset(name_in, 0, sizeof(name_in));
		} else {
			return -EINVAL;
		}
		nnp_pon_sign_us_ploam(fsm, out->tx_ploam48);
		out->uc_key_idx = key_idx;
		memcpy(out->uc_key16, fsm->uc_key[key_idx], 16U);
		out->hw_actions |= NNP_PON_ACT_PROG_UC_KEY |
				   NNP_PON_ACT_SEND_PLOAM;
		return 0;
	}

	case NNP_PON_PLOAM_DS_DEACTIVATE:
		if (msg_onu != fsm->onu_id &&
		    msg_onu != NNP_PON_ONU_ID_BROADCAST_XGP)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48,
						 msg_onu == fsm->onu_id))
			return -EBADMSG;
		nnp_pon_ploam_reset_activation(fsm);
		out->hw_actions |= NNP_PON_ACT_RESET_TO_O1;
		return 0;

	case NNP_PON_PLOAM_DS_DISABLE_SN:
		if (msg_onu != NNP_PON_ONU_ID_BROADCAST_XGP)
			return 0;
		if (!nnp_pon_verify_ds_ploam_mic(fsm, ds48, false))
			return -EBADMSG;
		if (ds48[4] == 0x0fU ||
		    (ds48[4] == 0xffU &&
		     memcmp(ds48 + 5U, fsm->sn8, 8U) == 0)) {
			fsm->emergency_stop = 1U;
			nnp_pon_ploam_reset_activation(fsm);
			out->hw_actions |= NNP_PON_ACT_EMERGENCY_STOP |
					   NNP_PON_ACT_RESET_TO_O1;
		} else if (fsm->emergency_stop &&
			   (ds48[4] == 0xf0U ||
			    (ds48[4] == 0x00U &&
			     memcmp(ds48 + 5U, fsm->sn8, 8U) == 0))) {
			fsm->emergency_stop = 0U;
			nnp_pon_ploam_reset_activation(fsm);
			out->hw_actions |= NNP_PON_ACT_RESET_TO_O1;
		}
		return 0;

	default:
		return 0;
	}
}

void nnp_pon_omci_sec_init(struct nnp_pon_omci_sec_ctx *sec, uint8_t pon_mode)
{
	static const uint8_t def_ik[16] = {
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
		0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U, 0x55U,
	};

	if (!sec)
		return;
	memset(sec, 0, sizeof(*sec));
	sec->pon_mode = pon_mode;
	memcpy(sec->active_omci_ik, def_ik, 16U);
}

int nnp_pon_omci_sec_install_ik(struct nnp_pon_omci_sec_ctx *sec,
				const uint8_t new_omci_ik[16],
				uint8_t ik_mode)
{
	if (!sec || !new_omci_ik || ik_mode > NNP_PON_IK_AFTER_TWO_TX)
		return -EINVAL;

	if (!sec->keys_valid || ik_mode == NNP_PON_IK_IMMEDIATE) {
		if (sec->keys_valid) {
			memcpy(sec->prev_omci_ik, sec->active_omci_ik, 16U);
			sec->has_prev_ik = 1U;
		}
		memcpy(sec->active_omci_ik, new_omci_ik, 16U);
		sec->keys_valid = 1U;
		sec->defer_tx_rem = 0U;
		return 0;
	}

	/*
	 * ITU-T G.988 §9.13.11 ME 332 Set Response Law (`FG-W3-063a`):
	 * Keep `active_omci_ik` untouched for the next 1 (or 2) upstream OMCI TX
	 * PDU(s) so the ME 332 Set Response is signed with the OLD `OMCI_IK`,
	 * then atomically promote `pending_omci_ik -> active_omci_ik`!
	 */
	memcpy(sec->pending_omci_ik, new_omci_ik, 16U);
	sec->defer_tx_rem = ik_mode;
	return 0;
}

int nnp_pon_omci_seal_tx_pdu(struct nnp_pon_omci_sec_ctx *sec,
			     const uint8_t *pdu_in, size_t pdu_len,
			     uint8_t *out_wire, size_t out_cap,
			     size_t *out_wire_len)
{
	uint8_t dev_id;

	if (!sec || !pdu_in || !out_wire || !out_wire_len)
		return -EINVAL;
	if (pdu_len < NNP_PON_OMCI_MIN_PDU || pdu_len > NNP_PON_OMCI_MAX_PDU)
		return -EINVAL;
	if (out_cap < pdu_len + 4U)
		return -EMSGSIZE;

	dev_id = pdu_in[3];
	if (dev_id == 0x0aU) {
		if (pdu_len != NNP_PON_OMCI_BASE_PDU)
			return -EINVAL;
	} else if (dev_id == 0x0bU) {
		uint16_t clen = (uint16_t)(((uint16_t)pdu_in[8] << 8) |
					   pdu_in[9]);

		if (pdu_len != 10U + (size_t)clen)
			return -EINVAL;
	} else {
		return -EINVAL;
	}

	memcpy(out_wire, pdu_in, pdu_len);

	if (sec->pon_mode == NNP_PON_MODE_GPON) {
		uint32_t crc;

		/* GPON I.363.5 AAL5 baseline 0x0a trailer bytes 40..43 = 0x00000028 */
		if (dev_id == 0x0aU &&
		    out_wire[40] == 0U && out_wire[41] == 0U &&
		    out_wire[42] == 0U && out_wire[43] == 0U) {
			out_wire[42] = 0x00U;
			out_wire[43] = 0x28U;
		}
		crc = nnp_pon_calc_gpon_omci_crc32(out_wire, pdu_len);
		out_wire[pdu_len + 0U] = (uint8_t)((crc >> 24) & 0xffU);
		out_wire[pdu_len + 1U] = (uint8_t)((crc >> 16) & 0xffU);
		out_wire[pdu_len + 2U] = (uint8_t)((crc >> 8) & 0xffU);
		out_wire[pdu_len + 3U] = (uint8_t)(crc & 0xffU);
	} else {
		nnp_pon_calc_omci_mic4(sec->active_omci_ik, out_wire, pdu_len,
				       0x02U, out_wire + pdu_len);
		if (sec->defer_tx_rem > 0U) {
			sec->defer_tx_rem--;
			if (sec->defer_tx_rem == 0U) {
				memcpy(sec->prev_omci_ik,
				       sec->active_omci_ik, 16U);
				sec->has_prev_ik = 1U;
				memcpy(sec->active_omci_ik,
				       sec->pending_omci_ik, 16U);
			}
		}
	}

	*out_wire_len = pdu_len + 4U;
	return 0;
}

int nnp_pon_omci_open_rx_wire(struct nnp_pon_omci_sec_ctx *sec,
			      struct nnp_pon_ploam_fsm *opt_fsm,
			      const uint8_t *wire_in, size_t wire_len,
			      bool enforce_trailer,
			      uint8_t *out_pdu, size_t out_cap,
			      size_t *out_pdu_len, bool *out_mic_ok)
{
	size_t pdu_len;
	uint8_t dev_id;
	bool ok = false;

	if (!sec || !wire_in || !out_pdu || !out_pdu_len)
		return -EINVAL;
	if (wire_len < NNP_PON_OMCI_MIN_WIRE || wire_len > NNP_PON_OMCI_MAX_WIRE)
		return -EINVAL;

	pdu_len = wire_len - 4U;
	dev_id = wire_in[3];
	if (dev_id == 0x0aU) {
		if (pdu_len != NNP_PON_OMCI_BASE_PDU)
			return -EINVAL;
	} else if (dev_id == 0x0bU) {
		uint16_t clen = (uint16_t)(((uint16_t)wire_in[8] << 8) |
					   wire_in[9]);

		if (pdu_len != 10U + (size_t)clen)
			return -EINVAL;
	} else {
		return -EINVAL;
	}
	if (out_cap < pdu_len)
		return -EMSGSIZE;

	if (sec->pon_mode == NNP_PON_MODE_GPON) {
		uint32_t exp_crc = nnp_pon_calc_gpon_omci_crc32(wire_in, pdu_len);
		uint32_t rx_crc = ((uint32_t)wire_in[pdu_len + 0U] << 24) |
				  ((uint32_t)wire_in[pdu_len + 1U] << 16) |
				  ((uint32_t)wire_in[pdu_len + 2U] << 8) |
				  (uint32_t)wire_in[pdu_len + 3U];
		ok = (exp_crc == rx_crc);
	} else {
		uint8_t mic[4];

		nnp_pon_calc_omci_mic4(sec->active_omci_ik, wire_in, pdu_len,
				       0x01U, mic);
		if (memcmp(mic, wire_in + pdu_len, 4U) == 0) {
			ok = true;
		} else if (sec->defer_tx_rem > 0U) {
			nnp_pon_calc_omci_mic4(sec->pending_omci_ik, wire_in,
					       pdu_len, 0x01U, mic);
			if (memcmp(mic, wire_in + pdu_len, 4U) == 0) {
				memcpy(sec->prev_omci_ik,
				       sec->active_omci_ik, 16U);
				sec->has_prev_ik = 1U;
				memcpy(sec->active_omci_ik,
				       sec->pending_omci_ik, 16U);
				sec->defer_tx_rem = 0U;
				ok = true;
			}
		}
		if (!ok && sec->has_prev_ik) {
			nnp_pon_calc_omci_mic4(sec->prev_omci_ik, wire_in,
					       pdu_len, 0x01U, mic);
			if (memcmp(mic, wire_in + pdu_len, 4U) == 0)
				ok = true;
		}
		if (!ok && opt_fsm &&
		    nnp_pon_ploam_verify_or_autolock_omci(opt_fsm, wire_in,
							  wire_len)) {
			memcpy(sec->active_omci_ik,
			       opt_fsm->pri_keys.omci_ik, 16U);
			sec->keys_valid = 1U;
			ok = true;
		}
	}

	if (out_mic_ok)
		*out_mic_ok = ok;
	if (!ok && enforce_trailer)
		return -EBADMSG;

	memcpy(out_pdu, wire_in, pdu_len);
	*out_pdu_len = pdu_len;
	return 0;
}
