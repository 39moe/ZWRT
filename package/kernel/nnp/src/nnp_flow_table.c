/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * nnp_flow_table.c — Silicon-True NNP Hardware Flow, VLAN/PPPoE Encap,
 * 255-Entry Refcounted SDT 4 Next-Hop & Unified 256-Cell Physical ZCAM Engine
 *
 * Strictly < 512B stack frame per function (-Wframe-larger-than=512),
 * zero floating-point, shared identically between host C11 ASan/UBSan and
 * `nnp.ko`.
 */
#include "nnp_flow_table.h"

#ifdef __KERNEL__
#include <linux/string.h>
#else
#include <string.h>
#endif

static uint32_t nnp_ft_le32_mem(uint32_t v)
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

int nnp_ft_validate_sdt_binding(uint8_t sdt_no, uint8_t storage_kind,
				uint8_t key_bytes, uint8_t row_bytes)
{
	if (storage_kind == NNP_FT_STORAGE_SEDDR_BANNED)
		return -EOPNOTSUPP;
	if (storage_kind == NNP_LEG_STORAGE_SMMU0_ERAM && row_bytes > 16U)
		return -EOPNOTSUPP; /* FG-111: >128b ERAM row strictly banned */
	if (storage_kind == NNP_LEG_STORAGE_ZCAM_HASH &&
	    (1U + (uint32_t)key_bytes + (uint32_t)row_bytes) > 64U)
		return -EMSGSIZE; /* FG-107 / P1-SPEC-002: >64B physical ZCAM cell */

	switch (sdt_no) {
	case NNP_LEG_SDT2_IPV4_FLOW_SDT_NO:
		if (storage_kind != NNP_LEG_SDT2_IPV4_FLOW_STORAGE_TYPE ||
		    key_bytes != NNP_LEG_SDT2_IPV4_FLOW_KEY_BYTES ||
		    row_bytes != NNP_LEG_SDT2_IPV4_FLOW_ROW_BYTES)
			return -EOPNOTSUPP;
		return 0;
	case NNP_SDT3_IPV6_FLOW_SDT_NO:
		if (storage_kind != NNP_SDT3_IPV6_FLOW_STORAGE_TYPE ||
		    key_bytes != NNP_SDT3_IPV6_FLOW_KEY_BYTES ||
		    row_bytes != NNP_SDT3_IPV6_FLOW_ROW_BYTES)
			return -EOPNOTSUPP;
		return 0;
	case NNP_LEG_SDT4_NH_ENCAP_SDT_NO:
		if (storage_kind != NNP_LEG_SDT4_NH_ENCAP_STORAGE_TYPE ||
		    key_bytes != NNP_LEG_SDT4_NH_ENCAP_KEY_BYTES ||
		    row_bytes != NNP_LEG_SDT4_NH_ENCAP_ROW_BYTES)
			return -EOPNOTSUPP;
		return 0;
	case NNP_LEG_SDT5_PPPOE_SESS_SDT_NO:
		if (storage_kind != NNP_LEG_SDT5_PPPOE_SESS_STORAGE_TYPE ||
		    key_bytes != NNP_LEG_SDT5_PPPOE_SESS_KEY_BYTES ||
		    row_bytes != NNP_LEG_SDT5_PPPOE_SESS_ROW_BYTES)
			return -EOPNOTSUPP;
		return 0;
	default:
		return -EINVAL;
	}
}

int nnp_ft_validate_eram_region(bool is_zx279132, uint8_t row_bytes,
				uint32_t base_blk, uint32_t depth,
				uint32_t *out_blks)
{
	uint32_t rows_per_blk, blks, min_blk;
	uint64_t end_blk;

	if (depth == 0U)
		return -EINVAL;
	if (row_bytes != 4U && row_bytes != 8U && row_bytes != 16U)
		return -EOPNOTSUPP; /* FG-111: >16B ERAM banned */

	rows_per_blk = 16U / (uint32_t)row_bytes;
	blks = (depth + rows_per_blk - 1U) / rows_per_blk;
	min_blk = is_zx279132 ? NNP_HW_132_ERAM_START_BLK :
				NNP_HW_133_ERAM_START_BLK;
	end_blk = (uint64_t)base_blk + (uint64_t)blks;

	if (base_blk < min_blk || end_blk > (uint64_t)NNP_HW_ERAM_LIMIT_BLK)
		return -ERANGE;
	/* FG-W3-028: ZX279132 QMG hardware hole [12288 .. 20480) */
	if (is_zx279132 &&
	    base_blk < NNP_HW_132_QMG_HOLE_END &&
	    end_blk > (uint64_t)NNP_HW_132_QMG_HOLE_START)
		return -ERANGE;

	if (out_blks)
		*out_blks = blks;
	return 0;
}

int nnp_ft_compile_l2_encap_actions(const struct nnp_ft_l2_action_acc *acc,
				    uint8_t dst_hw_port,
				    struct nnp_ft_nh_spec *out_nh_spec,
				    bool *out_needs_nh)
{
	struct nnp_ft_nh_spec s;
	uint8_t vop = NNP_VLAN_OP_NONE;
	uint8_t qinq = 0U;
	uint32_t l2_off, push_bytes = 0U, pop_bytes = 0U;
	bool need;

	if (!acc || !out_nh_spec || !out_needs_nh ||
	    (dst_hw_port > 6U && !(dst_hw_port >= 49U && dst_hw_port <= 51U)))
		return -EINVAL;

	/*
	 * W3-G56 (`FG-133` / `M1c`): Lift previous conservative `vlan_push_cnt > 1`
	 * ban to support double-tag QinQ (`88a8/8100` outer + `8100` inner = `8B`)
	 * combined with `8B` PPPoE session (`16B` total L2 push: `0x80 -> 0x70 >= 0x30`),
	 * while hard-rejecting triple-VLAN (`>= 3`), multi-POP/MANGLE, and any shift
	 * breaching `NNP_SILICON_MIN_L2_OFF` (`0x30`).
	 */
	if (acc->vlan_push_cnt > 2U || acc->vlan_pop_cnt > 1U ||
	    acc->vlan_mangle_cnt > 1U || acc->pppoe_push_cnt > 1U)
		return -EOPNOTSUPP;
	if (acc->vlan_mangle_cnt && (acc->vlan_push_cnt || acc->vlan_pop_cnt))
		return -EOPNOTSUPP;

	if (acc->vlan_push_cnt == 2U) {
		uint16_t in_tpid = acc->inner_vlan_proto ?
				   acc->inner_vlan_proto : 0x8100U;

		/* Inner C-VLAN MUST carry IEEE 802.1Q 0x8100 TPID and valid VID 1..4094 */
		if (in_tpid != 0x8100U)
			return -EOPNOTSUPP;
		if (acc->inner_vlan_vid == 0U || acc->inner_vlan_vid >= 0x0fffU ||
		    acc->inner_vlan_prio > 7U)
			return -EINVAL;

		if (acc->vlan_pop_cnt == 1U) {
			/* POP ingress tag + PUSH inner + PUSH outer = MANGLE + 1 PUSH -> unsupported asymmetric QinQ mangle */
			return -EOPNOTSUPP;
		}
		vop = NNP_VLAN_OP_PUSH;
		qinq = 1U;
		push_bytes += 8U;
	} else if (acc->vlan_push_cnt == 1U && acc->vlan_pop_cnt == 1U) {
		vop = NNP_VLAN_OP_MANGLE; /* POP + PUSH collapses to 0-byte-shift MANGLE */
	} else if (acc->vlan_mangle_cnt == 1U) {
		vop = NNP_VLAN_OP_MANGLE;
	} else if (acc->vlan_push_cnt == 1U) {
		vop = NNP_VLAN_OP_PUSH;
		push_bytes += 4U;
	} else if (acc->vlan_pop_cnt == 1U) {
		vop = NNP_VLAN_OP_POP;
		pop_bytes += 4U;
	}

	if (vop == NNP_VLAN_OP_PUSH || vop == NNP_VLAN_OP_MANGLE) {
		uint16_t tpid = acc->vlan_proto ? acc->vlan_proto : 0x8100U;

		if (tpid != 0x8100U && tpid != 0x88a8U)
			return -EOPNOTSUPP;
		if (acc->vlan_vid == 0U || acc->vlan_vid >= 0x0fffU ||
		    acc->vlan_prio > 7U)
			return -EINVAL;
	}

	/* RFC 2516 §4: Session ID 0x0000 (discovery) & 0xffff (reserved) are illegal */
	if (acc->pppoe_push_cnt) {
		if (acc->pppoe_sid == 0x0000U || acc->pppoe_sid == 0xffffU)
			return -EINVAL;
		/* PPPoE session framing requires valid L2 peer/local MAC rewrite */
		if (!acc->rewrite_mac)
			return -EINVAL;
		push_bytes += 8U;
	}

	/* Enforce silicon BMU L2 headroom floor (`L2_off >= 0x30`, `FG-110/133`) */
	l2_off = acc->initial_l2_off ? (uint32_t)acc->initial_l2_off :
				       NNP_SILICON_DEFAULT_L2_OFF;
	if (l2_off + pop_bytes < push_bytes + NNP_SILICON_MIN_L2_OFF)
		return -EMSGSIZE;

	memset(&s, 0, sizeof(s));
	s.dst_hw_port = dst_hw_port;
	s.rewrite_mac = acc->rewrite_mac ? 1U : 0U;
	s.vlan_op = vop;
	s.qinq_push = qinq;
	s.pppoe_push = acc->pppoe_push_cnt ? 1U : 0U;
	if (s.rewrite_mac) {
		memcpy(s.dmac, acc->dmac, 6U);
		memcpy(s.smac, acc->smac, 6U);
	}
	if (vop == NNP_VLAN_OP_PUSH || vop == NNP_VLAN_OP_MANGLE) {
		s.outer_tpid = acc->vlan_proto ? acc->vlan_proto : 0x8100U;
		s.outer_tci = (uint16_t)((((uint16_t)acc->vlan_prio & 7U) << 13) |
					 (acc->vlan_vid & 0x0fffU));
	}
	if (qinq) {
		s.inner_tci = (uint16_t)((((uint16_t)acc->inner_vlan_prio & 7U) << 13) |
					 (acc->inner_vlan_vid & 0x0fffU));
	}
	if (s.pppoe_push) {
		s.pppoe_sid = acc->pppoe_sid;
		s.mtu16 = 1492U;
	} else {
		s.mtu16 = 1500U;
	}

	need = (s.rewrite_mac != 0U) || (s.vlan_op != NNP_VLAN_OP_NONE) ||
	       (s.qinq_push != 0U) || (s.pppoe_push != 0U);
	*out_nh_spec = s;
	*out_needs_nh = need;
	return 0;
}

int nnp_idm_validate_rx_dma_buf(uint64_t dma_addr, uint32_t buf_cap)
{
	if (dma_addr == 0ULL || (dma_addr >> 32) != 0ULL)
		return -EFAULT;
	if ((dma_addr & (NNP_IDM_CACHELINE_BYTES - 1U)) != 0ULL)
		return -EINVAL;
	if (buf_cap < NNP_IDM_CACHELINE_BYTES ||
	    (buf_cap & (NNP_IDM_CACHELINE_BYTES - 1U)) != 0U)
		return -EINVAL;
	return 0;
}

uint32_t nnp_idm_dma_sync_len64(uint16_t frame_len, uint32_t buf_cap)
{
	uint32_t aligned;

	if (frame_len < NNP_IDM_ETH_HLEN || (uint32_t)frame_len > buf_cap ||
	    buf_cap == 0U)
		return 0U;
	aligned = ((uint32_t)frame_len + (NNP_IDM_CACHELINE_BYTES - 1U)) &
		  ~(NNP_IDM_CACHELINE_BYTES - 1U);
	return (aligned > buf_cap) ? buf_cap : aligned;
}

int nnp_idm_classify_rx_desc(uint32_t w1, uint32_t m3,
			     uint8_t default_prim_port, uint32_t buf_cap,
			     struct nnp_idm_rx_info *out)
{
	uint16_t len, m3_hi, m3_lo;
	uint8_t prim, port;
	uint32_t sync64;
	bool m3_carries_low_port = true;

	if (!out || buf_cap < NNP_IDM_CACHELINE_BYTES)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	prim = (default_prim_port >= 1U && default_prim_port <= 6U) ?
	       default_prim_port : 5U;
	len = (uint16_t)(w1 & 0x3fffU);
	m3_hi = (uint16_t)((m3 >> 16) & 0xffffU);
	m3_lo = (uint16_t)(m3 & 0xffffU);

	/*
	 * W3-G81 (`FG-W3-081a`): Strict disjoint `metadata[3]` (`Slot48IdmMeta3`)
	 * classification so `0x46414B45` ('E' & 0x3f == 5) and `0x4143xxxx`
	 * (`rule_id & 0x3f` or `rule_id == 0x4003`) NEVER hijack `src_hw_port`
	 * or falsely alias `is_wiretap_mirror`!
	 */
	if (m3 == NNP_IDM_MCAST_CTRL_TAG32 || m3 == NNP_IDM_MCAST_DATA_TAG32) {
		out->is_mcast_punt = 1U;
		out->skb_mark = m3;
		m3_carries_low_port = false;
	} else if (m3 == NNP_IDM_FTTR_ROAM_TAG32) {
		out->is_fttr_roam_punt = 1U;
		out->skb_mark = m3;
		m3_carries_low_port = false;
	} else if (m3 == NNP_IDM_BRIDGE_HP_TAG32) {
		out->is_bridge_hairpin = 1U;
		out->skb_mark = m3;
		m3_carries_low_port = false;
	} else if (m3 == NNP_IDM_FAKEIP_TAG32) {
		out->is_fakeip_tun = 1U;
		out->skb_mark = NNP_IDM_FAKEIP_TAG32;
		m3_carries_low_port = false;
	} else if (m3_hi == NNP_IDM_ACL_TAG_HI16) {
		out->is_acl_audit = 1U;
		out->acl_rule_id16 = m3_lo;
		out->skb_mark = m3;
		m3_carries_low_port = false;
	} else if (m3_hi == NNP_IDM_WOE_TAG_HI16) {
		/*
		 * W3-G90 (`FG-W3-090b`): Must precede `m3_lo == 0x4003` so
		 * `(tid=4, wcid=3)` -> `0x574F4003` never aliases Wiretap or
		 * hijacks `src_hw_port` when `wcid & 0x3f` is in `1..6`!
		 */
		out->is_woe_ba_warmup = 1U;
		out->woe_tid3 = (uint8_t)((m3_lo >> 12) & 0x07U);
		out->woe_wcid12 = (uint16_t)(m3_lo & 0x0fffU);
		out->skb_mark = m3;
		m3_carries_low_port = false;
	} else if (m3 == (uint32_t)NNP_IDM_WIRETAP_TAG16) {
		out->is_wiretap_mirror = 1U;
		m3_carries_low_port = false;
	} else if (m3_hi == NNP_IDM_WIRETAP_TAG16) {
		out->is_wiretap_mirror = 1U;
		m3_carries_low_port = true;
	} else if (m3_lo == NNP_IDM_WIRETAP_TAG16) {
		out->is_wiretap_mirror = 1U;
		m3_carries_low_port = false;
	}

	port = (uint8_t)((w1 >> 16) & 0x3fU);
	if (port == 0U && m3_carries_low_port && (m3 & 0x3fU) != 0U)
		port = (uint8_t)(m3 & 0x3fU);
	if ((port < 1U || port > 6U) && !(port >= 16U && port <= 47U) &&
	    !(port >= 49U && port <= 51U))
		port = prim;

	sync64 = nnp_idm_dma_sync_len64(len, buf_cap);
	out->frame_len = len;
	out->sync_len64 = sync64;
	out->src_hw_port = port;
	out->valid_frame = (sync64 != 0U) ? 1U : 0U;
	return 0;
}

static uint16_t nnp_idm_load_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

bool nnp_idm_check_tx_hw_csum(const struct nnp_idm_tx_csum_in *in)
{
	const uint8_t *ip, *tcp;
	uint16_t inner_etype, tot_len, frag_off;
	uint8_t ver, ihl, doff;

	if (!in || !in->frame_data)
		return false;
	if (in->is_zx279132 || in->is_pon_tx || in->has_encapsulation ||
	    in->is_sctp_csum)
		return false;
	/*
	 * FG-132 Silicon Law: IDM TX HW CSUM (`length_flags |= BIT(15)`) sums
	 * over the entire `skb_len` and only supports IPv4 TCP. Any `< 60B`
	 * frame (e.g. 54B/58B SSH TCP ACK) or pre-padded frame (`skb_len - l3 != tot_len`)
	 * MUST fall back to software `skb_checksum_help` before `skb_put_padto`!
	 */
	if (in->skb_len < NNP_IDM_ETH_ZLEN || in->skb_len > NNP_IDM_MAX_TX_BYTES)
		return false;
	if (in->eth_proto_host != 0x0800U &&
	    in->eth_proto_host != 0x8100U &&
	    in->eth_proto_host != 0x88a8U)
		return false;
	if (in->l3_off < NNP_IDM_ETH_HLEN || in->l3_off > 63U ||
	    in->l4_off > 63U || in->l4_off <= in->l3_off)
		return false;
	if (in->csum_start != in->l4_off ||
	    in->csum_offset != NNP_IDM_TCP_CSUM_OFFSET)
		return false;
	if ((uint32_t)in->l4_off + 20U > in->skb_len)
		return false;

	/* Verify inner EtherType right before IPv4 header is 0x0800 (blocks PPPoE 0x0021!) */
	inner_etype = nnp_idm_load_be16(in->frame_data + in->l3_off - 2U);
	if (inner_etype != 0x0800U)
		return false;

	ip = in->frame_data + in->l3_off;
	ver = (uint8_t)(ip[0] >> 4);
	ihl = (uint8_t)(ip[0] & 0x0fU);
	if (ver != 4U || ihl < 5U)
		return false;
	if (in->l4_off != (uint16_t)(in->l3_off + (uint16_t)ihl * 4U))
		return false;

	frag_off = nnp_idm_load_be16(ip + 6U);
	if ((frag_off & 0x3fffU) != 0U)
		return false;

	tot_len = nnp_idm_load_be16(ip + 2U);
	if (tot_len < (uint16_t)((uint16_t)ihl * 4U + 20U))
		return false;
	if (in->skb_len - (uint32_t)in->l3_off != (uint32_t)tot_len)
		return false;
	if (ip[9] != 6U) /* Strictly IPPROTO_TCP (UDP rejected by FG-132!) */
		return false;

	tcp = in->frame_data + in->l4_off;
	doff = (uint8_t)(tcp[12] >> 4);
	if (doff < 5U ||
	    (uint32_t)in->l4_off + (uint32_t)doff * 4U > in->skb_len)
		return false;
	return true;
}

bool nnp_idm_check_rx_l4_csum(const uint8_t *frame_data, uint32_t frame_len)
{
	uint32_t offset = NNP_IDM_ETH_HLEN, payload_len;
	uint16_t proto;
	uint8_t ip_proto;

	if (!frame_data || frame_len < NNP_IDM_ETH_HLEN)
		return false;

	proto = nnp_idm_load_be16(frame_data + 12U);
	if (proto == 0x8100U || proto == 0x88a8U) {
		if (frame_len < 18U)
			return false;
		proto = nnp_idm_load_be16(frame_data + 16U);
		offset += 4U;
	}

	if (proto == 0x0800U) {
		const uint8_t *ip;
		uint16_t tot_len, frag_off;

		if (frame_len < offset + 20U)
			return false;
		ip = frame_data + offset;
		if ((ip[0] >> 4) != 4U || (ip[0] & 0x0fU) != 5U)
			return false;
		frag_off = nnp_idm_load_be16(ip + 6U);
		if ((frag_off & 0x3fffU) != 0U)
			return false;
		tot_len = nnp_idm_load_be16(ip + 2U);
		if (tot_len < 20U || (uint32_t)tot_len > frame_len - offset)
			return false;
		payload_len = (uint32_t)tot_len - 20U;
		ip_proto = ip[9];
		offset += 20U;
	} else if (proto == 0x86ddU) {
		const uint8_t *ip6;

		if (frame_len < offset + 40U)
			return false;
		ip6 = frame_data + offset;
		if ((ip6[0] >> 4) != 6U)
			return false;
		payload_len = (uint32_t)nnp_idm_load_be16(ip6 + 4U);
		ip_proto = ip6[6];
		offset += 40U;
		if (payload_len > frame_len - offset)
			return false;
	} else {
		return false;
	}

	if (ip_proto == 6U) {
		uint8_t doff;

		if (payload_len < 20U || frame_len < offset + 20U)
			return false;
		doff = (uint8_t)(frame_data[offset + 12U] >> 4);
		return doff >= 5U && (uint32_t)doff * 4U <= payload_len;
	}
	if (ip_proto == 17U) {
		uint16_t uh_len, uh_check;

		if (payload_len < 8U || frame_len < offset + 8U)
			return false;
		uh_len = nnp_idm_load_be16(frame_data + offset + 4U);
		uh_check = nnp_idm_load_be16(frame_data + offset + 6U);
		return uh_check != 0U && (uint32_t)uh_len == payload_len;
	}
	return false;
}

int nnp_idm_stage_tx_desc_csum(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t dst_hw_port, bool is_pon_tx,
			       uint32_t pon_meta4, bool hw_csum,
			       uint8_t l3_off, uint8_t l4_off,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7])
{
	uint32_t len_flags, meta0;

	if (!out_addr_le_word0 || !out_body_words1_to_7)
		return -EINVAL;
	if (dma_addr == 0ULL || (dma_addr >> 32) != 0ULL)
		return -EFAULT;
	if (frame_len < NNP_IDM_ETH_ZLEN || frame_len > NNP_IDM_MAX_TX_BYTES)
		return -EMSGSIZE;
	if (is_pon_tx) {
		if (dst_hw_port != 0U && dst_hw_port != 6U)
			return -EINVAL;
		if (hw_csum)
			return -EINVAL;
	} else if (dst_hw_port < 1U || dst_hw_port > 6U) {
		return -EINVAL;
	}
	if (hw_csum && (l3_off < NNP_IDM_ETH_HLEN || l3_off > 63U ||
			l4_off <= l3_off || l4_off > 63U))
		return -EINVAL;

	len_flags = ((uint32_t)frame_len << 1) |
		    ((uint32_t)NNP_LEG_IDM_TX_SELECTOR << 24) |
		    (hw_csum ? NNP_IDM_TX_FLAG_HW_CSUM : 0U);
	/*
	 * FG-136 Silicon Law: PON TX uses out_port=0 (`meta0 = 0x00400000`) while
	 * `ADAPTER_CPU_TX` maps `meta+108` (`meta4`: `qid9` + `gem_id`) into
	 * `meta[0x1810][15:7]` and `meta[0x1858][15:0]`.
	 */
	meta0 = NNP_LEG_IDM_TX_CTRL_BASE |
		(is_pon_tx ? 0U : (((uint32_t)dst_hw_port & 0x3fU) << 16));
	if (hw_csum) {
		meta0 |= ((uint32_t)l3_off * 2U) & 0x7fU;
		meta0 |= (((uint32_t)l4_off * 2U) & 0x7fU) << 8;
	}

	memset(out_body_words1_to_7, 0, 7U * sizeof(uint32_t));
	out_body_words1_to_7[0] = nnp_ft_le32_mem(len_flags);
	out_body_words1_to_7[1] = nnp_ft_le32_mem(meta0);
	out_body_words1_to_7[5] = nnp_ft_le32_mem(
		is_pon_tx ? pon_meta4 : 0x08000000U);
	*out_addr_le_word0 = nnp_ft_le32_mem((uint32_t)(dma_addr & 0xffffffffULL));
	return 0;
}

static bool nnp_str_eq_ascii(const char *a, const char *b)
{
	size_t i = 0U;

	if (!a || !b)
		return false;
	while (a[i] != '\0' && b[i] != '\0') {
		if (a[i] != b[i])
			return false;
		i++;
	}
	return a[i] == b[i];
}

bool nnp_ft_is_tunnel_or_noarp_netdev(uint16_t arphrd_type, uint32_t dev_flags,
				      uint32_t priv_flags_no_xmit,
				      const char *rtnl_kind)
{
	static const char * const tunnel_kinds[] = {
		"tun", "tap", "wireguard", "xfrm", "ipip", "sit",
		"gre", "gretap", "erspan", "ip6tnl", "ip6gre", "ip6gretap",
		"vti", "vti6", "l2tp", "geneve", "gtp", "vrf"
	};
	size_t i;

	/* ARPHRD_ETHER == 1; IFF_LOOPBACK=0x8, IFF_POINTOPOINT=0x10, IFF_NOARP=0x80 */
	if (arphrd_type != 1U)
		return true;
	if ((dev_flags & (0x8U | 0x10U | 0x80U)) != 0U)
		return true;
	if (priv_flags_no_xmit != 0U)
		return true;
	if (rtnl_kind && rtnl_kind[0] != '\0') {
		for (i = 0U; i < sizeof(tunnel_kinds) / sizeof(tunnel_kinds[0]); ++i) {
			if (nnp_str_eq_ascii(rtnl_kind, tunnel_kinds[i]))
				return true;
		}
	}
	return false;
}
