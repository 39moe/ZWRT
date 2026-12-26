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

static uint16_t nnp_ft_be16_mem(uint16_t v)
{
	uint8_t b[2];
	uint16_t out;

	b[0] = (uint8_t)(v >> 8);
	b[1] = (uint8_t)(v & 0xffU);
	memcpy(&out, b, sizeof(out));
	return out;
}

static uint16_t nnp_ft_le16_mem(uint16_t v)
{
	uint8_t b[2];
	uint16_t out;

	b[0] = (uint8_t)(v & 0xffU);
	b[1] = (uint8_t)(v >> 8);
	memcpy(&out, b, sizeof(out));
	return out;
}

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

static uint16_t nnp_ft_addend16(const uint16_t *old_w, const uint16_t *new_w,
				size_t cnt)
{
	uint16_t acc = 0U;
	size_t i;

	/*
	 * FG-124 / RFC 1624 (`isel_checksum.rs`):
	 * PPU `Rfc1624ChecksumFold16` computes `new_hc = ~fold16(~orig_hc + delta)`,
	 * so `delta` MUST equal 1's-complement `sum(~old_w[i] + new_w[i])`.
	 */
	for (i = 0U; i < cnt; ++i) {
		acc = nnp_ones_comp_add16(acc, (uint16_t)(~old_w[i]));
		acc = nnp_ones_comp_add16(acc, new_w[i]);
	}
	return (acc == 0xffffU) ? 0U : acc;
}

int nnp_ft_check_offload_caps(uint64_t active_caps_mask,
			      bool is_ipv6,
			      bool has_pppoe_push)
{
	uint64_t need = is_ipv6 ? NNP_CAP_IPV6_FWD : NNP_CAP_IPV4_NAT;

	if (has_pppoe_push)
		need |= NNP_FT_CAP_PPPOE_MASK;
	if ((active_caps_mask & need) != need)
		return -EOPNOTSUPP;
	return 0;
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

uint16_t nnp_ft_zcam_crc16_rev49_poly(uint8_t zcam_tid, const uint8_t *key_rw,
				      uint8_t key_bytes, uint16_t poly)
{
	uint8_t in[49];
	uint16_t crc = 0U;
	int i, b;

	memset(in, 0, sizeof(in));
	in[0] = (uint8_t)(zcam_tid & 0x1fU);
	if (key_rw && key_bytes > 0U && key_bytes <= 48U)
		memcpy(&in[1], key_rw, key_bytes);

	for (i = 48; i >= 0; --i) {
		crc ^= (uint16_t)((uint16_t)in[i] << 8);
		for (b = 0; b < 8; ++b)
			crc = (crc & 0x8000U) ? (uint16_t)((crc << 1) ^ poly) :
						(uint16_t)(crc << 1);
	}
	return crc;
}

uint16_t nnp_ft_zcam_crc16_rev49(uint8_t zcam_tid, const uint8_t *key_rw,
				 uint8_t key_bytes)
{
	return nnp_ft_zcam_crc16_rev49_poly(zcam_tid, key_rw, key_bytes, 0x1021U);
}

uint8_t nnp_ft_zcam_hw_index8(uint8_t zcam_tid, const uint8_t *key_rw,
			      uint8_t key_bytes)
{
	return (uint8_t)(nnp_ft_zcam_crc16_rev49(zcam_tid, key_rw, key_bytes) & 0xffU);
}

void nnp_ft_zcam_4way_slots(uint8_t zcam_tid, const uint8_t *key_rw,
			    uint8_t key_bytes,
			    uint16_t out_slots[NNP_HW_ZCAM_WAYS])
{
	uint8_t a_even = (uint8_t)(nnp_ft_zcam_crc16_rev49_poly(
					zcam_tid, key_rw, key_bytes, 0x1021U) &
				   0xffU);
	uint8_t a_odd = (uint8_t)(nnp_ft_zcam_crc16_rev49_poly(
					zcam_tid, key_rw, key_bytes, 0x8005U) &
				  0xffU);

	/*
	 * Silicon ZX279133 ZCAM 4-block hardware layout (`PPS+0x50004`):
	 *   zblock 0 & 2 -> poly 0x1021 (`zcell=0`, `zaddr=a_even`)
	 *   zblock 1 & 3 -> poly 0x8005 (`zcell=0`, `zaddr=a_odd`)
	 */
	out_slots[0] = (uint16_t)a_even;
	out_slots[1] = (uint16_t)((1U << 8) | a_odd);
	out_slots[2] = (uint16_t)((2U << 8) | a_even);
	out_slots[3] = (uint16_t)((3U << 8) | a_odd);
}

int nnp_ft_build_sdt2_ipv4(const struct nnp_ft_v4_compile_in *in,
			   struct nnp_leg_sdt2_ipv4_flow_key *out_key_logical,
			   uint8_t out_key_rw16[16],
			   struct nnp_leg_sdt2_ipv4_flow_val *out_val_le)
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	struct nnp_leg_sdt2_ipv4_flow_key k;
	struct nnp_leg_sdt2_ipv4_flow_val v;
	uint16_t old_l3[3], new_l3[3], old_l4[3], new_l4[3];
	uint32_t old_ip, target_ip, w0;
	uint16_t old_port, target_port, l3_delta, l4_delta;
	const uint8_t *v_bytes;
	int err;

	if (!in || !out_key_rw16 || !out_val_le)
		return -EINVAL;
	if ((in->proto != 6U && in->proto != 17U) ||
	    in->dst_hw_port < 1U || in->dst_hw_port > 6U ||
	    (in->is_snat && in->is_dnat) ||
	    in->nh_index >= 1024U || in->vlan_op > NNP_VLAN_OP_MANGLE)
		return -EINVAL;
	if (in->in_ttl == 1U)
		return -EOPNOTSUPP;

	/*
	 * FG-124: ZX279133 PPU `LoadHeader` / `LoadL4HeadZero` + `KeyCopy` emits
	 * host-order LE32 words: w0=src_ip, w1=dst_ip, w2=(sport<<16)|dport,
	 * w3=(ingress_vid<<16)|proto. In LE memory, w2[15:0] (offset 8) is dport
	 * and w2[31:16] (offset 10) is sport.
	 */
	memset(&k, 0, sizeof(k));
	k.src_ip_be = nnp_ft_le32_mem(in->src_ip);
	k.dst_ip_be = nnp_ft_le32_mem(in->dst_ip);
	k.sport_be = nnp_ft_le16_mem(in->dport);
	k.dport_be = nnp_ft_le16_mem(in->sport);
	k.proto = in->proto;
	k.pad_k0 = 0U;
	k.ingress_vid = nnp_ft_le16_mem((uint16_t)(in->ingress_vid & 0x0fffU));

	err = nnp_leg_zcam_pack_key_rw((const uint8_t *)&k,
				   NNP_LEG_SDT2_IPV4_FLOW_KEY_BYTES,
				   NNP_LEG_SDT2_IPV4_FLOW_ROW_BYTES, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw16, rw_tmp, NNP_LEG_SDT2_IPV4_FLOW_KEY_BYTES);
	if (out_key_logical)
		*out_key_logical = k;

	old_ip = in->is_snat ? in->src_ip : (in->is_dnat ? in->dst_ip : in->src_ip);
	target_ip = (in->is_snat || in->is_dnat) ? in->nat_ip : old_ip;
	old_port = in->is_snat ? in->sport : (in->is_dnat ? in->dport : in->sport);
	target_port = (in->is_snat || in->is_dnat) ?
		      (in->nat_port ? in->nat_port : old_port) : old_port;

	old_l3[0] = (uint16_t)(0x4000U | in->proto);
	new_l3[0] = (uint16_t)(0x3f00U | in->proto);
	old_l3[1] = (uint16_t)(old_ip >> 16);
	old_l3[2] = (uint16_t)(old_ip & 0xffffU);
	new_l3[1] = (uint16_t)(target_ip >> 16);
	new_l3[2] = (uint16_t)(target_ip & 0xffffU);
	l3_delta = nnp_ft_addend16(old_l3, new_l3, 3U);

	if (in->is_snat || in->is_dnat) {
		old_l4[0] = old_l3[1];
		old_l4[1] = old_l3[2];
		old_l4[2] = old_port;
		new_l4[0] = new_l3[1];
		new_l4[1] = new_l3[2];
		new_l4[2] = target_port;
		l4_delta = nnp_ft_addend16(old_l4, new_l4, 3U);
	} else {
		l4_delta = 0U;
	}

	w0 = ((uint32_t)in->dst_hw_port & NNP_FT_W0_PORT_MASK) |
	     (in->is_dnat ? NNP_FT_W0_FLAG_A : 0U) |
	     (in->is_snat ? NNP_FT_W0_FLAG_B : 0U) |
	     (((uint32_t)in->tm_qid & 0x7U) << NNP_FT_W0_QID_SHIFT) |
	     (((uint32_t)in->vlan_op & 0x3U) << NNP_FT_W0_VLAN_OP_SHIFT) |
	     ((in->nh_index != 0U) ? NNP_FT_W0_HAS_NH : 0U) |
	     (((uint32_t)in->nh_index & 0x3ffU) << NNP_FT_W0_NH_SHIFT) |
	     (((uint32_t)in->active_gen4 & 0xfU) << NNP_FT_W0_GEN4_SHIFT) |
	     NNP_FT_W0_SW_VALID;
	w0 &= NNP_FT_W0_ZCAM_HIT_MASK;

	/*
	 * FG-124: PPU `TableLookup` loads ZCAM response rows as LE32 words and
	 * `StoreHeaderStatic` / `StoreHeaderIndexedL4` outputs big-endian wire bytes
	 * from host-order SPR values, so `nat_ip` and `nat_port` MUST be LE32/LE16.
	 */
	memset(&v, 0, sizeof(v));
	v.action_port_nh_gen31 = nnp_ft_le32_mem(w0);
	v.nat_ip_be = nnp_ft_le32_mem((in->is_snat || in->is_dnat) ? target_ip : 0U);
	v.nat_port_be = nnp_ft_le16_mem((in->is_snat || in->is_dnat) ? target_port : 0U);
	v.l3_csum_delta16 = nnp_ft_le16_mem(l3_delta);
	v.l4_csum_delta16 = nnp_ft_le16_mem(l4_delta);
	v.epoch16 = nnp_ft_le16_mem(in->epoch16);
	v.egress_vlan_tci = nnp_ft_le16_mem(in->egress_tci);
	v.pppoe_sid_be = nnp_ft_le16_mem(in->pppoe_sid);

	v_bytes = (const uint8_t *)&v;
	if ((v_bytes[3] & 0x80U) != 0U)
		return -EINVAL;
	*out_val_le = v;
	return 0;
}

int nnp_ft_build_sdt3_ipv6(const struct nnp_ft_v6_compile_in *in,
			   struct nnp_sdt3_ipv6_flow_key *out_key_logical,
			   uint8_t out_key_rw32[32],
			   struct nnp_sdt3_ipv6_flow_val *out_val_le)
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	struct nnp_sdt3_ipv6_flow_key k;
	struct nnp_sdt3_ipv6_flow_val v;
	uint32_t sip_fold_lo, sip_fold_hi, w0;
	uint16_t udp_fix16 = 0U;
	const uint8_t *v_bytes;
	int err;

	if (!in || !out_key_rw32 || !out_val_le)
		return -EINVAL;
	if ((in->next_hdr != 6U && in->next_hdr != 17U) ||
	    in->dst_hw_port < 1U || in->dst_hw_port > 6U ||
	    in->nh_index >= 1024U || in->vlan_op > NNP_VLAN_OP_MANGLE)
		return -EINVAL;
	if (in->in_hoplimit == 1U || !in->dec_hoplimit)
		return -EOPNOTSUPP;
	if (in->next_hdr == 17U && in->has_udp_csum) {
		err = nnp_rfc1624_apply_udp_af(true, in->orig_udp_csum,
					       in->udp_delta16, &udp_fix16);
		if (err != 0)
			return err;
	}

	sip_fold_lo = in->sip[0] ^ ((in->sip[2] << 7) | (in->sip[2] >> 25));
	sip_fold_hi = in->sip[1] ^ in->sip[3];

	/*
	 * FG-124 / P2-T2.3: ZX279133 PPU `LoadHeader` / `LoadL4HeadZero` + `KeyCopy`
	 * emits host-order LE32 words: w0=sip_fold_lo, w1=sip_fold_hi, w2..w5=dip[0..3],
	 * w6=(sport<<16)|dport, w7=(ingress_vid<<16)|(hop_flags<<8)|next_hdr.
	 */
	memset(&k, 0, sizeof(k));
	k.sip_fold64_lo = nnp_ft_le32_mem(sip_fold_lo);
	k.sip_fold64_hi = nnp_ft_le32_mem(sip_fold_hi);
	k.dip_w0 = nnp_ft_le32_mem(in->dip[0]);
	k.dip_w1 = nnp_ft_le32_mem(in->dip[1]);
	k.dip_w2 = nnp_ft_le32_mem(in->dip[2]);
	k.dip_w3 = nnp_ft_le32_mem(in->dip[3]);
	k.sport_be = nnp_ft_le16_mem(in->dport);
	k.dport_be = nnp_ft_le16_mem(in->sport);
	k.next_hdr = in->next_hdr;
	k.hop_flags = in->dec_hoplimit ? 1U : 0U;
	k.ingress_vid = nnp_ft_le16_mem((uint16_t)(in->ingress_vid & 0x0fffU));

	err = nnp_leg_zcam_pack_key_rw((const uint8_t *)&k,
				   NNP_SDT3_IPV6_FLOW_KEY_BYTES,
				   NNP_SDT3_IPV6_FLOW_ROW_BYTES, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw32, rw_tmp, NNP_SDT3_IPV6_FLOW_KEY_BYTES);
	if (out_key_logical)
		*out_key_logical = k;

	w0 = ((uint32_t)in->dst_hw_port & NNP_FT_W0_PORT_MASK) |
	     (in->dec_hoplimit ? NNP_FT_W0_FLAG_A : 0U) |
	     ((in->pppoe_sid != 0U) ? NNP_FT_W0_FLAG_B : 0U) |
	     (((uint32_t)in->tm_qid & 0x7U) << NNP_FT_W0_QID_SHIFT) |
	     (((uint32_t)in->vlan_op & 0x3U) << NNP_FT_W0_VLAN_OP_SHIFT) |
	     ((in->nh_index != 0U) ? NNP_FT_W0_HAS_NH : 0U) |
	     (((uint32_t)in->nh_index & 0x3ffU) << NNP_FT_W0_NH_SHIFT) |
	     (((uint32_t)in->active_gen4 & 0xfU) << NNP_FT_W0_GEN4_SHIFT) |
	     NNP_FT_W0_SW_VALID;
	w0 &= NNP_FT_W0_ZCAM_HIT_MASK;

	memset(&v, 0, sizeof(v));
	v.action_port_nh_gen31 = nnp_ft_le32_mem(w0);
	v.egress_vlan_tci = nnp_ft_be16_mem(in->egress_tci);
	v.pppoe_sid_be = nnp_ft_be16_mem(in->pppoe_sid);
	v.epoch16 = nnp_ft_le16_mem(in->epoch16);
	v.udp_csum_fix16 = nnp_ft_le16_mem(udp_fix16);

	v_bytes = (const uint8_t *)&v;
	if ((v_bytes[3] & 0x80U) != 0U)
		return -EINVAL;
	*out_val_le = v;
	return 0;
}

int nnp_ft_build_sdt4_nh(uint16_t nh_index,
			 const struct nnp_ft_nh_spec *spec,
			 uint32_t refcnt_shadow,
			 uint8_t out_key_rw4[4],
			 struct nnp_leg_sdt4_nh_encap_val *out_val_le)
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	struct nnp_leg_sdt4_nh_encap_key k;
	struct nnp_leg_sdt4_nh_encap_val v;
	uint32_t flags31, w7;
	uint16_t mtu;
	const uint8_t *v_bytes;
	int err;

	if (!spec || !out_key_rw4 || !out_val_le)
		return -EINVAL;
	if (nh_index == 0U || nh_index >= NNP_SDT4_NH_ENCAP_CAPACITY ||
	    spec->dst_hw_port > 6U || spec->vlan_op > NNP_VLAN_OP_MANGLE)
		return -EINVAL;
	if (spec->qinq_push &&
	    (spec->vlan_op != NNP_VLAN_OP_PUSH ||
	     (spec->inner_tci & 0x0fffU) == 0U ||
	     (spec->inner_tci & 0x0fffU) == 0x0fffU))
		return -EINVAL;
	if (spec->pppoe_push &&
	    (spec->pppoe_sid == 0x0000U || spec->pppoe_sid == 0xffffU))
		return -EINVAL;
	/* FG-W3-064: PON uplink metadata[4] is illegal on UNI ports 1..5 */
	if (spec->pon_uplink &&
	    ((spec->dst_hw_port >= 1U && spec->dst_hw_port <= 5U) ||
	     spec->pon_qid9 > 0x1ffU))
		return -EINVAL;

	k.nh_index = nnp_ft_le32_mem((uint32_t)nh_index);
	err = nnp_leg_zcam_pack_key_rw((const uint8_t *)&k,
				   NNP_LEG_SDT4_NH_ENCAP_KEY_BYTES,
				   NNP_LEG_SDT4_NH_ENCAP_ROW_BYTES, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw4, rw_tmp, NNP_LEG_SDT4_NH_ENCAP_KEY_BYTES);

	flags31 = ((uint32_t)spec->dst_hw_port & NNP_NH_F_PORT_MASK) |
		  (spec->rewrite_mac ? NNP_NH_F_REWRITE_L2_MAC : 0U) |
		  ((spec->vlan_op == NNP_VLAN_OP_PUSH) ? NNP_NH_F_VLAN_PUSH : 0U) |
		  ((spec->vlan_op == NNP_VLAN_OP_POP) ? NNP_NH_F_VLAN_POP : 0U) |
		  ((spec->vlan_op == NNP_VLAN_OP_MANGLE) ? NNP_NH_F_VLAN_MANGLE : 0U) |
		  (spec->pppoe_push ? NNP_NH_F_PPPOE_PUSH : 0U) |
		  (spec->qinq_push ? NNP_NH_F_QINQ_INNER_PUSH : 0U) |
		  (spec->pon_uplink ?
		   (NNP_NH_F_PON_UPLINK |
		    (((uint32_t)spec->pon_qid9 & 0x1ffU) << NNP_NH_F_PON_QID9_SHIFT)) :
		   0U) |
		  NNP_NH_F_SW_VALID;
	flags31 &= NNP_FT_W0_ZCAM_HIT_MASK;

	mtu = spec->mtu16 ? spec->mtu16 : (spec->pppoe_push ? 1492U : 1500U);

	/*
	 * FG-124: Pack DMAC[0..5] + SMAC[0..5] into 3 host-order LE32 words across
	 * bytes +4..+15 so PPU `TableLookup` (`LittleEndianWord`) -> 3x `StoreHeaderStatic(B4)`
	 * writes exact big-endian wire bytes to `L2+0`, `L2+4`, `L2+8`.
	 */
	memset(&v, 0, sizeof(v));
	v.encap_flags_port31 = nnp_ft_le32_mem(flags31);
	{
		uint32_t mac_w1 = ((uint32_t)spec->dmac[0] << 24) |
				  ((uint32_t)spec->dmac[1] << 16) |
				  ((uint32_t)spec->dmac[2] << 8) |
				  (uint32_t)spec->dmac[3];
		uint32_t mac_w2 = ((uint32_t)spec->dmac[4] << 24) |
				  ((uint32_t)spec->dmac[5] << 16) |
				  ((uint32_t)spec->smac[0] << 8) |
				  (uint32_t)spec->smac[1];
		uint32_t mac_w3 = ((uint32_t)spec->smac[2] << 24) |
				  ((uint32_t)spec->smac[3] << 16) |
				  ((uint32_t)spec->smac[4] << 8) |
				  (uint32_t)spec->smac[5];
		uint32_t le_w1 = nnp_ft_le32_mem(mac_w1);
		uint32_t le_w2 = nnp_ft_le32_mem(mac_w2);
		uint32_t le_w3 = nnp_ft_le32_mem(mac_w3);

		memcpy(v.dmac, &le_w1, 4U);
		memcpy(v.dmac + 4U, &le_w2, 2U);
		memcpy(v.smac, ((const uint8_t *)&le_w2) + 2U, 2U);
		memcpy(v.smac + 2U, &le_w3, 4U);
	}
	v.outer_tpid_be = nnp_ft_be16_mem(spec->outer_tpid);
	v.outer_tci_be = nnp_ft_be16_mem(spec->outer_tci);
	v.pppoe_sid_be = nnp_ft_be16_mem(spec->pppoe_sid);
	v.mtu16 = nnp_ft_le16_mem(mtu);
	v.refcnt_shadow = nnp_ft_le32_mem(refcnt_shadow);
	/*
	 * W3-G56: `reserved_w7` (`offset 28`, loaded into `r39` on `SDT 4` lookup):
	 *   bits[15:0]  = `inner_tci` (host-order 16-bit C-VLAN TCI when `qinq_push == 1`)
	 *   bits[31:16] = `pon_gem_id` (host-order 16-bit GEM Port-ID / LLID when `pon_uplink == 1`)
	 * Zero when neither QinQ nor PON uplink is active (100% backward compatible!).
	 */
	w7 = (spec->qinq_push ? (uint32_t)spec->inner_tci : 0U) |
	     (spec->pon_uplink ? ((uint32_t)spec->pon_gem_id << 16) : 0U);
	v.reserved_w7 = nnp_ft_le32_mem(w7);

	v_bytes = (const uint8_t *)&v;
	if ((v_bytes[3] & 0x80U) != 0U)
		return -EINVAL;
	*out_val_le = v;
	return 0;
}

int nnp_ft_build_sdt5_pppoe(const struct nnp_ft_pppoe_sess_spec *spec,
			    struct nnp_leg_sdt5_pppoe_sess_key *out_key_logical,
			    uint8_t out_key_rw8[8],
			    struct nnp_leg_sdt5_pppoe_sess_val *out_val_le)
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	struct nnp_leg_sdt5_pppoe_sess_key k;
	struct nnp_leg_sdt5_pppoe_sess_val v;
	uint32_t w0_mac_hi, w1_mac_lo_sid, flags31;
	uint8_t mac_or = 0U;
	uint16_t mru;
	const uint8_t *v_bytes;
	unsigned int i;
	int err;

	if (!spec || !out_key_rw8 || !out_val_le)
		return -EINVAL;
	if (spec->wan_hw_port > 6U || spec->default_lan_port > 6U ||
	    spec->inner_vid16 >= 0x0fffU || spec->chain_to_l3 > 2U)
		return -EINVAL;
	/* FG-W3-057a: Reject RFC 2516 discovery/reserved SIDs & zero/multicast peer MAC */
	if (spec->session_id == 0x0000U || spec->session_id == 0xffffU)
		return -EINVAL;
	if ((spec->peer_mac[0] & 0x01U) != 0U)
		return -EINVAL;
	for (i = 0U; i < 6U; ++i)
		mac_or |= spec->peer_mac[i];
	if (mac_or == 0U)
		return -EINVAL;

	/*
	 * FG-W3-057b: Pack full 48-bit BRAS `peer_mac[0..5]` + 16-bit `session_id`
	 * into two host-order LE32 words matching PPU `LoadHeader(L2+6)` +
	 * `(LoadHeader(L2+10)[31:16] | LoadHeader(L2+14)[15:0])` `KeyCopy`:
	 *   w0 = peer_mac[0..3]
	 *   w1 = (peer_mac[4..5] << 16) | session_id
	 */
	w0_mac_hi = ((uint32_t)spec->peer_mac[0] << 24) |
		    ((uint32_t)spec->peer_mac[1] << 16) |
		    ((uint32_t)spec->peer_mac[2] << 8) |
		    (uint32_t)spec->peer_mac[3];
	w1_mac_lo_sid = ((uint32_t)spec->peer_mac[4] << 24) |
			((uint32_t)spec->peer_mac[5] << 16) |
			(uint32_t)spec->session_id;
	{
		uint32_t le_w0 = nnp_ft_le32_mem(w0_mac_hi);
		uint32_t le_w1 = nnp_ft_le32_mem(w1_mac_lo_sid);

		memset(&k, 0, sizeof(k));
		memcpy(&k, &le_w0, 4U);
		memcpy(((uint8_t *)&k) + 4U, &le_w1, 4U);
	}
	err = nnp_leg_zcam_pack_key_rw((const uint8_t *)&k,
				   NNP_LEG_SDT5_PPPOE_SESS_KEY_BYTES,
				   NNP_LEG_SDT5_PPPOE_SESS_ROW_BYTES, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw8, rw_tmp, NNP_LEG_SDT5_PPPOE_SESS_KEY_BYTES);
	if (out_key_logical)
		*out_key_logical = k;

	flags31 = ((uint32_t)spec->wan_hw_port & NNP_PPPOE_SESS_F_WAN_PORT_MASK) |
		  (spec->has_outer_vlan ? NNP_PPPOE_SESS_F_OUTER_VLAN : 0U) |
		  (spec->has_qinq ? NNP_PPPOE_SESS_F_QINQ : 0U) |
		  (((uint32_t)spec->default_lan_port & 0x3fU) <<
		   NNP_PPPOE_SESS_F_LAN_PORT_SHIFT) |
		  ((spec->chain_to_l3 == 1U) ? NNP_PPPOE_SESS_F_CHAIN_L3 :
		   ((spec->chain_to_l3 == 2U) ? NNP_PPPOE_SESS_F_EAGER_DECAP_L3 :
		    0U)) |
		  NNP_PPPOE_SESS_F_SW_VALID;
	flags31 &= NNP_FT_W0_ZCAM_HIT_MASK;
	mru = spec->mru16 ? spec->mru16 : 1492U;

	memset(&v, 0, sizeof(v));
	v.wan_port_flags31 = nnp_ft_le32_mem(flags31);
	v.inner_vid16 = nnp_ft_le16_mem((uint16_t)(spec->inner_vid16 & 0x0fffU));
	v.mru16 = nnp_ft_le16_mem(mru);

	v_bytes = (const uint8_t *)&v;
	if ((v_bytes[3] & 0x80U) != 0U)
		return -EINVAL;
	*out_val_le = v;
	return 0;
}

static bool nnp_pppoe_sess_key_equal(const struct nnp_ft_pppoe_sess_spec *a,
				     const struct nnp_ft_pppoe_sess_spec *b)
{
	return a->session_id == b->session_id &&
	       memcmp(a->peer_mac, b->peer_mac, 6U) == 0;
}

static bool nnp_nh_spec_equal(const struct nnp_ft_nh_spec *a,
			      const struct nnp_ft_nh_spec *b)
{
	if (a->dst_hw_port != b->dst_hw_port ||
	    a->rewrite_mac != b->rewrite_mac ||
	    a->vlan_op != b->vlan_op ||
	    a->qinq_push != b->qinq_push ||
	    a->pppoe_push != b->pppoe_push ||
	    a->pon_uplink != b->pon_uplink ||
	    a->outer_tpid != b->outer_tpid ||
	    a->outer_tci != b->outer_tci ||
	    (a->qinq_push && a->inner_tci != b->inner_tci) ||
	    a->pppoe_sid != b->pppoe_sid ||
	    a->mtu16 != b->mtu16 ||
	    (a->pon_uplink &&
	     (a->pon_gem_id != b->pon_gem_id || a->pon_qid9 != b->pon_qid9)))
		return false;
	if (a->rewrite_mac &&
	    (memcmp(a->dmac, b->dmac, 6U) != 0 ||
	     memcmp(a->smac, b->smac, 6U) != 0))
		return false;
	return true;
}

static bool nnp_flow_slot_is_expired(const struct nnp_ft_manager *mgr,
				     const struct nnp_flow_slot *fs)
{
	if (!fs->occupied)
		return true;
	if (!nnp_flow_paired_gen4_alive(fs->gen4, mgr->active_gen4))
		return true;
	return nnp_epoch16_is_expired(mgr->now_epoch16, fs->epoch16,
				      mgr->idle_timeout_ticks);
}

void nnp_ft_manager_init(struct nnp_ft_manager *mgr, uint16_t idle_timeout_ticks)
{
	if (!mgr)
		return;
	memset(mgr, 0, sizeof(*mgr));
	mgr->active_gen4 = 1U;
	mgr->now_epoch16 = 1U;
	mgr->idle_timeout_ticks = idle_timeout_ticks ? idle_timeout_ticks : 300U;
}

void nnp_ft_manager_bind_sdts(struct nnp_ft_manager *mgr,
			      bool has_sdt2, uint8_t sdt2_tid,
			      bool has_sdt3, uint8_t sdt3_tid,
			      bool has_sdt4, uint8_t sdt4_tid)
{
	if (!mgr)
		return;
	mgr->has_sdt2 = has_sdt2 ? 1U : 0U;
	mgr->sdt2_tid = sdt2_tid & 0x1fU;
	mgr->has_sdt3 = has_sdt3 ? 1U : 0U;
	mgr->sdt3_tid = sdt3_tid & 0x1fU;
	mgr->has_sdt4 = has_sdt4 ? 1U : 0U;
	mgr->sdt4_tid = sdt4_tid & 0x1fU;
}

void nnp_ft_manager_bind_sdt5(struct nnp_ft_manager *mgr,
			      bool has_sdt5, uint8_t sdt5_tid)
{
	if (!mgr)
		return;
	mgr->has_sdt5 = has_sdt5 ? 1U : 0U;
	mgr->sdt5_tid = sdt5_tid & 0x1fU;
}

void nnp_ft_manager_bump_aging(struct nnp_ft_manager *mgr, uint16_t epoch_step,
			       bool bump_gen4)
{
	if (!mgr)
		return;
	mgr->now_epoch16 = (uint16_t)(mgr->now_epoch16 + epoch_step);
	if (bump_gen4)
		mgr->active_gen4 = (uint8_t)((mgr->active_gen4 + 1U) & 0x0fU);
}

static int nnp_ft_hw_write_slot(struct nnp_ft_manager *mgr,
				nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx,
				uint8_t sdt_no, uint16_t hw_slot,
				const uint8_t *key_rw, const uint8_t *val_le,
				bool valid)
{
	mgr->pending_zblock = (uint8_t)((hw_slot >> 8) & 0x03U);
	mgr->pending_zcell = 0U;
	mgr->pending_zaddr = (uint8_t)(hw_slot & 0xffU);
	return hw_write(hw_ctx, sdt_no, key_rw, val_le, valid);
}

int nnp_ft_manager_release_nh(struct nnp_ft_manager *mgr, uint16_t nh_idx,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	struct nnp_leg_nh_slot *nh;
	uint8_t zero32[32];
	int ret = 0;

	if (!mgr || nh_idx == 0U || nh_idx > NNP_FT_MAX_NH_INDEX)
		return -EINVAL;
	nh = &mgr->nh_slots[nh_idx];
	if (!nh->valid || nh->refcnt == 0U)
		return -ENOENT; /* FG-W3-026: Double-release / UAF hard detection */

	nh->refcnt--;
	if (nh->refcnt > 0U)
		return 0;

	if (mgr->has_sdt4 && hw_write) {
		memset(zero32, 0, sizeof(zero32));
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx,
					   NNP_LEG_SDT4_NH_ENCAP_SDT_NO,
					   nh->hw_slot, nh->key_rw4, zero32,
					   false);
		if (ret != 0)
			mgr->zcam_hw_errors++;
		else
			mgr->zcam_hw_deletes++;
	}
	if (nh->hw_slot < NNP_HW_ZCAM64_CELLS &&
	    mgr->cells64[nh->hw_slot].kind == NNP_FT_CELL_NH_SDT4 &&
	    mgr->cells64[nh->hw_slot].slot_idx == nh_idx) {
		mgr->cells64[nh->hw_slot].kind = NNP_FT_CELL_FREE;
		mgr->cells64[nh->hw_slot].slot_idx = 0U;
	}
	memset(nh, 0, sizeof(*nh));
	if (mgr->active_nh > 0U)
		mgr->active_nh--;
	return ret;
}

int nnp_ft_manager_acquire_nh(struct nnp_ft_manager *mgr,
			      const struct nnp_ft_nh_spec *spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx,
			      uint16_t *out_nh_idx)
{
	struct nnp_leg_sdt4_nh_encap_val val_le;
	uint8_t key_rw4[4];
	uint16_t idx;
	int ret;

	if (!mgr || !spec || !out_nh_idx)
		return -EINVAL;
	/* FG-W3-034a: Never silently strip L2 MAC/VLAN/PPPoE encap when SDT 4 is absent! */
	if (!mgr->has_sdt4)
		return -EOPNOTSUPP;

	/* 1. Full-tuple deduplication across active NH slots (`FG-W3-026a`) */
	for (idx = 1U; idx <= NNP_FT_MAX_NH_INDEX; ++idx) {
		struct nnp_leg_nh_slot *nh = &mgr->nh_slots[idx];

		if (nh->valid && nnp_nh_spec_equal(&nh->spec, spec)) {
			if (nh->refcnt == 0xffffffffU)
				return -EOVERFLOW;
			nh->refcnt++;
			*out_nh_idx = idx;
			return 0;
		}
	}

	/*
	 * 2. Pick a free `nh_idx` in `1..255` and probe all 4 physical ZCAM ways
	 *    (`zblock 0..3`) for a free 64B cell (`FG-W3-027` + P2-T2.1 4-way ZCAM)!
	 */
	for (idx = 1U; idx <= NNP_FT_MAX_NH_INDEX; ++idx) {
		uint16_t cands[NNP_HW_ZCAM_WAYS];
		uint16_t chosen_slot = 0xffffU;
		uint32_t w;

		if (mgr->nh_slots[idx].valid)
			continue;
		ret = nnp_ft_build_sdt4_nh(idx, spec, 1U, key_rw4, &val_le);
		if (ret != 0)
			return ret;
		nnp_ft_zcam_4way_slots(mgr->sdt4_tid, key_rw4, 4U, cands);
		for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
			if (mgr->cells64[cands[w]].kind == NNP_FT_CELL_FREE) {
				chosen_slot = cands[w];
				break;
			}
		}
		if (chosen_slot == 0xffffU)
			continue;

		if (hw_write) {
			ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx,
						   NNP_LEG_SDT4_NH_ENCAP_SDT_NO,
						   chosen_slot, key_rw4,
						   (const uint8_t *)&val_le,
						   true);
			if (ret != 0) {
				mgr->zcam_hw_errors++;
				return ret;
			}
			mgr->zcam_hw_writes++;
		}

		mgr->nh_slots[idx].valid = 1U;
		mgr->nh_slots[idx].hw_idx8 = (uint8_t)(chosen_slot & 0xffU);
		mgr->nh_slots[idx].hw_slot = chosen_slot;
		mgr->nh_slots[idx].refcnt = 1U;
		memcpy(mgr->nh_slots[idx].key_rw4, key_rw4, 4U);
		mgr->nh_slots[idx].spec = *spec;
		mgr->cells64[chosen_slot].kind = NNP_FT_CELL_NH_SDT4;
		mgr->cells64[chosen_slot].slot_idx = idx;
		mgr->active_nh++;
		*out_nh_idx = idx;
		return 0;
	}
	return -ENOSPC;
}

int nnp_ft_manager_update_nh_inplace(struct nnp_ft_manager *mgr,
				     uint16_t nh_idx,
				     const struct nnp_ft_nh_spec *new_spec,
				     nnp_ft_zcam_hw_write_fn hw_write,
				     void *hw_ctx)
{
	struct nnp_leg_sdt4_nh_encap_val val_le;
	struct nnp_leg_nh_slot *nh;
	uint8_t key_rw4[4];
	uint16_t other;
	uint32_t i;
	int ret;

	if (!mgr || !new_spec || nh_idx == 0U || nh_idx > NNP_FT_MAX_NH_INDEX)
		return -EINVAL;
	if (!mgr->has_sdt4)
		return -EOPNOTSUPP;

	nh = &mgr->nh_slots[nh_idx];
	if (!nh->valid || nh->refcnt == 0U)
		return -ENOENT;

	if (nnp_nh_spec_equal(&nh->spec, new_spec))
		return 0;

	/* FG-W3-058a: Forbid mutating `nh_idx` into an already-active NH tuple */
	for (other = 1U; other <= NNP_FT_MAX_NH_INDEX; ++other) {
		if (other != nh_idx && mgr->nh_slots[other].valid &&
		    nnp_nh_spec_equal(&mgr->nh_slots[other].spec, new_spec))
			return -EEXIST;
	}

	ret = nnp_ft_build_sdt4_nh(nh_idx, new_spec, nh->refcnt,
				   key_rw4, &val_le);
	if (ret != 0)
		return ret;
	if (memcmp(key_rw4, nh->key_rw4, 4U) != 0)
		return -EILSEQ;

	/*
	 * FG-W3-058b: Commit single 64B ZCAM cell in-place FIRST (`O(1)` atomic
	 * hardware switch). On `-EIO`, zero software shadow field is mutated!
	 */
	if (hw_write) {
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx,
					   NNP_LEG_SDT4_NH_ENCAP_SDT_NO,
					   nh->hw_slot, nh->key_rw4,
					   (const uint8_t *)&val_le, true);
		if (ret != 0) {
			mgr->zcam_hw_errors++;
			return ret;
		}
		mgr->zcam_hw_writes++;
	}

	nh->spec = *new_spec;
	mgr->nh_inplace_updates++;
	for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
		struct nnp_flow_slot *fs = &mgr->flow_slots[i];

		if (fs->occupied && fs->nh_idx == nh_idx)
			fs->out_port = new_spec->dst_hw_port;
	}
	return 0;
}

int nnp_ft_manager_roam_redirect_dmac(struct nnp_ft_manager *mgr,
				      const uint8_t sta_dmac[6],
				      uint8_t new_dst_hw_port,
				      uint16_t opt_vlan_vid,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx,
				      uint32_t *out_updated_nhs)
{
	uint32_t updated = 0U, matched = 0U;
	uint8_t mac_or = 0U;
	uint16_t idx;
	unsigned int b;
	int ret;

	if (out_updated_nhs)
		*out_updated_nhs = 0U;
	if (!mgr || !sta_dmac || new_dst_hw_port > 6U)
		return -EINVAL;
	if ((sta_dmac[0] & 0x01U) != 0U)
		return -EINVAL;
	for (b = 0U; b < 6U; ++b)
		mac_or |= sta_dmac[b];
	if (mac_or == 0U)
		return -EINVAL;
	if (opt_vlan_vid != 0xffffU && opt_vlan_vid >= 0x0fffU)
		return -EINVAL;
	if (!mgr->has_sdt4)
		return -EOPNOTSUPP;

	for (idx = 1U; idx <= NNP_FT_MAX_NH_INDEX; ++idx) {
		const struct nnp_leg_nh_slot *nh = &mgr->nh_slots[idx];
		struct nnp_ft_nh_spec ns;

		if (!nh->valid || !nh->spec.rewrite_mac ||
		    nh->spec.pppoe_push || nh->spec.pon_uplink)
			continue;
		if (memcmp(nh->spec.dmac, sta_dmac, 6U) != 0)
			continue;

		matched++;
		ns = nh->spec;
		ns.dst_hw_port = new_dst_hw_port;
		if (opt_vlan_vid == 0U) {
			ns.vlan_op = NNP_VLAN_OP_NONE;
			ns.qinq_push = 0U;
			ns.outer_tpid = 0U;
			ns.outer_tci = 0U;
			ns.inner_tci = 0U;
		} else if (opt_vlan_vid != 0xffffU) {
			ns.vlan_op = NNP_VLAN_OP_PUSH;
			ns.qinq_push = 0U;
			ns.outer_tpid = 0x8100U;
			ns.outer_tci = opt_vlan_vid & 0x0fffU;
			ns.inner_tci = 0U;
		}

		ret = nnp_ft_manager_update_nh_inplace(mgr, idx, &ns,
						       hw_write, hw_ctx);
		if (ret != 0)
			return ret;
		updated++;
	}

	if (matched == 0U)
		return -ENOENT;
	if (out_updated_nhs)
		*out_updated_nhs = updated;
	return 0;
}

int nnp_ft_manager_release_pppoe_sess(struct nnp_ft_manager *mgr,
				      uint16_t sess_idx,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx)
{
	struct nnp_pppoe_sess_slot *ps;
	uint8_t zero16[16];
	int ret = 0;

	if (!mgr || sess_idx == 0U || sess_idx > NNP_FT_MAX_PPPOE_SESS_IDX)
		return -EINVAL;
	ps = &mgr->pppoe_slots[sess_idx];
	if (!ps->valid || ps->refcnt == 0U)
		return -ENOENT;

	ps->refcnt--;
	if (ps->refcnt > 0U)
		return 0;

	if (mgr->has_sdt5 && hw_write) {
		memset(zero16, 0, sizeof(zero16));
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx,
					   NNP_LEG_SDT5_PPPOE_SESS_SDT_NO,
					   ps->hw_slot, ps->key_rw8, zero16,
					   false);
		if (ret != 0)
			mgr->zcam_hw_errors++;
		else
			mgr->zcam_hw_deletes++;
	}
	if (ps->hw_slot < NNP_HW_ZCAM64_CELLS &&
	    mgr->cells64[ps->hw_slot].kind == NNP_FT_CELL_PPPOE_SDT5 &&
	    mgr->cells64[ps->hw_slot].slot_idx == sess_idx) {
		mgr->cells64[ps->hw_slot].kind = NNP_FT_CELL_FREE;
		mgr->cells64[ps->hw_slot].slot_idx = 0U;
	}
	memset(ps, 0, sizeof(*ps));
	if (mgr->active_pppoe_sess > 0U)
		mgr->active_pppoe_sess--;
	return ret;
}

int nnp_ft_manager_acquire_pppoe_sess(struct nnp_ft_manager *mgr,
				      const struct nnp_ft_pppoe_sess_spec *spec,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx, uint16_t *out_sess_idx)
{
	struct nnp_leg_sdt5_pppoe_sess_val val_le;
	uint8_t key_rw8[8];
	uint16_t cands[NNP_HW_ZCAM_WAYS];
	uint16_t chosen_slot = 0xffffU, free_idx = 0U, idx;
	uint32_t w;
	int ret;

	if (!mgr || !spec || !out_sess_idx)
		return -EINVAL;
	if (!mgr->has_sdt5)
		return -EOPNOTSUPP;

	ret = nnp_ft_build_sdt5_pppoe(spec, NULL, key_rw8, &val_le);
	if (ret != 0)
		return ret;

	for (idx = 1U; idx <= NNP_FT_MAX_PPPOE_SESS_IDX; ++idx) {
		struct nnp_pppoe_sess_slot *ps = &mgr->pppoe_slots[idx];

		if (ps->valid) {
			if (nnp_pppoe_sess_key_equal(&ps->spec, spec)) {
				/* FG-W3-073a: Forbid duplicate 8B SDT[5] ZCAM key across distinct WAN ports! */
				if (ps->spec.wan_hw_port != spec->wan_hw_port)
					return -EEXIST;
				if (ps->refcnt == 0xffffffffU)
					return -EOVERFLOW;
				ps->refcnt++;
				*out_sess_idx = idx;
				return 0;
			}
		} else if (free_idx == 0U) {
			free_idx = idx;
		}
	}
	if (free_idx == 0U)
		return -ENOSPC;

	nnp_ft_zcam_4way_slots(mgr->sdt5_tid, key_rw8, 8U, cands);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		if (mgr->cells64[cands[w]].kind == NNP_FT_CELL_FREE) {
			chosen_slot = cands[w];
			break;
		}
	}
	if (chosen_slot == 0xffffU) {
		mgr->collision_fallbacks++;
		return -ENOSPC;
	}

	if (hw_write) {
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx,
					   NNP_LEG_SDT5_PPPOE_SESS_SDT_NO,
					   chosen_slot, key_rw8,
					   (const uint8_t *)&val_le, true);
		if (ret != 0) {
			mgr->zcam_hw_errors++;
			return ret;
		}
		mgr->zcam_hw_writes++;
	}

	mgr->pppoe_slots[free_idx].valid = 1U;
	mgr->pppoe_slots[free_idx].hw_idx8 = (uint8_t)(chosen_slot & 0xffU);
	mgr->pppoe_slots[free_idx].hw_slot = chosen_slot;
	mgr->pppoe_slots[free_idx].refcnt = 1U;
	memcpy(mgr->pppoe_slots[free_idx].key_rw8, key_rw8, 8U);
	mgr->pppoe_slots[free_idx].spec = *spec;
	mgr->cells64[chosen_slot].kind = NNP_FT_CELL_PPPOE_SDT5;
	mgr->cells64[chosen_slot].slot_idx = free_idx;
	mgr->active_pppoe_sess++;
	*out_sess_idx = free_idx;
	return 0;
}

static void nnp_ft_unlink_flow_sw(struct nnp_ft_manager *mgr, uint16_t hw_slot,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	struct nnp_flow_slot *fs = &mgr->flow_slots[hw_slot];

	if (!fs->occupied)
		return;
	if (fs->nh_idx != 0U)
		(void)nnp_ft_manager_release_nh(mgr, fs->nh_idx, hw_write, hw_ctx);
	if (fs->pppoe_sess_idx != 0U)
		(void)nnp_ft_manager_release_pppoe_sess(
			mgr, fs->pppoe_sess_idx, hw_write, hw_ctx);
	if (fs->is_ipv6) {
		if (mgr->active_v6 > 0U)
			mgr->active_v6--;
		mgr->deleted_v6++;
	} else {
		if (mgr->active_v4 > 0U)
			mgr->active_v4--;
		mgr->deleted_v4++;
	}
	if (mgr->cells64[hw_slot].kind != NNP_FT_CELL_NH_SDT4 &&
	    mgr->cells64[hw_slot].kind != NNP_FT_CELL_PPPOE_SDT5) {
		mgr->cells64[hw_slot].kind = NNP_FT_CELL_FREE;
		mgr->cells64[hw_slot].slot_idx = 0U;
	}
	memset(fs, 0, sizeof(*fs));
}

static int nnp_ft_erase_flow_slot(struct nnp_ft_manager *mgr, uint16_t hw_slot,
				  bool touch_hw,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	struct nnp_flow_slot *fs = &mgr->flow_slots[hw_slot];
	uint8_t zero32[32];
	uint8_t sdt_no;
	int ret = 0;

	if (!fs->occupied)
		return -ENOENT;

	sdt_no = fs->is_ipv6 ? NNP_SDT3_IPV6_FLOW_SDT_NO :
			       NNP_LEG_SDT2_IPV4_FLOW_SDT_NO;
	if (touch_hw && hw_write) {
		memset(zero32, 0, sizeof(zero32));
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx, sdt_no,
					   hw_slot, fs->key_rw, zero32, false);
		if (ret != 0)
			mgr->zcam_hw_errors++;
		else
			mgr->zcam_hw_deletes++;
	}
	nnp_ft_unlink_flow_sw(mgr, hw_slot, touch_hw ? hw_write : NULL, hw_ctx);
	return ret;
}

static int nnp_ft_find_cookie_idx(const struct nnp_ft_manager *mgr,
				  uint64_t cookie)
{
	uint32_t i;

	for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
		if (mgr->flow_slots[i].occupied &&
		    mgr->flow_slots[i].cookie == cookie)
			return (int)i;
	}
	return -1;
}

static int nnp_ft_commit_compiled_flow(
	struct nnp_ft_manager *mgr, uint64_t cookie, bool is_ipv6,
	uint8_t in_port, uint8_t out_port, bool has_pppoe,
	const uint8_t *key_rw, uint8_t key_len,
	const uint8_t *val_le, uint16_t new_nh_idx, uint16_t new_pppoe_idx,
	nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	uint8_t tid = is_ipv6 ? mgr->sdt3_tid : mgr->sdt2_tid;
	uint8_t sdt_no = is_ipv6 ? NNP_SDT3_IPV6_FLOW_SDT_NO :
				   NNP_LEG_SDT2_IPV4_FLOW_SDT_NO;
	uint16_t cands[NNP_HW_ZCAM_WAYS];
	int prev_idx = nnp_ft_find_cookie_idx(mgr, cookie);
	uint16_t target_slot = 0xffffU;
	struct nnp_ft_cell_owner *cell;
	uint32_t w;
	int ret;

	nnp_ft_zcam_4way_slots(tid, key_rw, key_len, cands);

	/*
	 * P2-T2.1 4-way ZCAM bucket placement (`zblock 0..3`):
	 *   1. In-place refresh if `prev_idx` is already one of the 4 candidate ways;
	 *   2. Else first FREE physical way among `cands[0..3]`;
	 *   3. Else first EXPIRED flow way among `cands[0..3]` (never evict live NH/PPPoE/flow);
	 *   4. Else all 4 ways occupied by live entries -> `-ENOSPC` (`FG-W3-027`).
	 */
	if (prev_idx >= 0) {
		for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
			if ((int)cands[w] == prev_idx &&
			    mgr->cells64[cands[w]].kind != NNP_FT_CELL_NH_SDT4 &&
			    mgr->cells64[cands[w]].kind != NNP_FT_CELL_PPPOE_SDT5) {
				target_slot = cands[w];
				break;
			}
		}
	}
	if (target_slot == 0xffffU) {
		for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
			if (mgr->cells64[cands[w]].kind == NNP_FT_CELL_FREE) {
				target_slot = cands[w];
				break;
			}
		}
	}
	if (target_slot == 0xffffU) {
		for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
			uint16_t s = cands[w];

			if ((mgr->cells64[s].kind == NNP_FT_CELL_FLOW_V4 ||
			     mgr->cells64[s].kind == NNP_FT_CELL_FLOW_V6) &&
			    nnp_flow_slot_is_expired(mgr, &mgr->flow_slots[s])) {
				target_slot = s;
				break;
			}
		}
	}
	if (target_slot == 0xffffU) {
		mgr->collision_fallbacks++;
		return -ENOSPC;
	}

	cell = &mgr->cells64[target_slot];

	/* Hardware write FIRST — on `-EIO`, zero existing flow or NH refcnt is corrupted! */
	if (hw_write) {
		ret = nnp_ft_hw_write_slot(mgr, hw_write, hw_ctx, sdt_no,
					   target_slot, key_rw, val_le, true);
		if (ret != 0) {
			mgr->zcam_hw_errors++;
			return ret;
		}
		mgr->zcam_hw_writes++;
	}

	/* If cookie moved from an older `prev_idx`, erase old cell cleanly */
	if (prev_idx >= 0 && prev_idx != (int)target_slot)
		(void)nnp_ft_erase_flow_slot(mgr, (uint16_t)prev_idx, true,
					     hw_write, hw_ctx);

	/* If `target_slot` held an expired flow or same-cookie previous state, release old NH & PPPoE */
	if (mgr->flow_slots[target_slot].occupied) {
		uint16_t old_nh = mgr->flow_slots[target_slot].nh_idx;
		uint16_t old_ppp = mgr->flow_slots[target_slot].pppoe_sess_idx;
		bool was_v6 = mgr->flow_slots[target_slot].is_ipv6 != 0U;

		if (old_nh != 0U)
			(void)nnp_ft_manager_release_nh(mgr, old_nh, hw_write, hw_ctx);
		if (old_ppp != 0U)
			(void)nnp_ft_manager_release_pppoe_sess(
				mgr, old_ppp, hw_write, hw_ctx);
		if (was_v6) {
			if (mgr->active_v6 > 0U)
				mgr->active_v6--;
		} else {
			if (mgr->active_v4 > 0U)
				mgr->active_v4--;
		}
	}

	memset(&mgr->flow_slots[target_slot], 0, sizeof(mgr->flow_slots[target_slot]));
	mgr->flow_slots[target_slot].cookie = cookie;
	mgr->flow_slots[target_slot].occupied = 1U;
	mgr->flow_slots[target_slot].is_ipv6 = is_ipv6 ? 1U : 0U;
	mgr->flow_slots[target_slot].gen4 = mgr->active_gen4;
	mgr->flow_slots[target_slot].key_len = key_len;
	mgr->flow_slots[target_slot].in_port = in_port;
	mgr->flow_slots[target_slot].out_port = out_port;
	mgr->flow_slots[target_slot].has_pppoe = (has_pppoe || new_pppoe_idx != 0U) ? 1U : 0U;
	mgr->flow_slots[target_slot].hw_idx8 = (uint8_t)(target_slot & 0xffU);
	mgr->flow_slots[target_slot].hw_slot = target_slot;
	mgr->flow_slots[target_slot].nh_idx = new_nh_idx;
	mgr->flow_slots[target_slot].pppoe_sess_idx = new_pppoe_idx;
	mgr->flow_slots[target_slot].epoch16 = mgr->now_epoch16;
	memcpy(mgr->flow_slots[target_slot].key_rw, key_rw, key_len);

	cell->kind = is_ipv6 ? NNP_FT_CELL_FLOW_V6 : NNP_FT_CELL_FLOW_V4;
	cell->slot_idx = target_slot;
	if (is_ipv6) {
		mgr->active_v6++;
		mgr->installed_v6++;
	} else {
		mgr->active_v4++;
		mgr->installed_v4++;
	}
	return 0;
}

static int nnp_ft_maybe_acquire_egress_pppoe(
	struct nnp_ft_manager *mgr, uint8_t in_lan_port,
	const struct nnp_ft_nh_spec *opt_nh_spec,
	nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx,
	uint16_t *out_pppoe_idx)
{
	struct nnp_ft_pppoe_sess_spec ps;

	*out_pppoe_idx = 0U;
	if (!mgr->has_sdt5 || !opt_nh_spec || !opt_nh_spec->pppoe_push ||
	    !opt_nh_spec->rewrite_mac)
		return 0;

	memset(&ps, 0, sizeof(ps));
	ps.wan_hw_port = opt_nh_spec->dst_hw_port;
	ps.default_lan_port = (in_lan_port <= 6U) ? in_lan_port : 0U;
	ps.has_outer_vlan = (opt_nh_spec->vlan_op == NNP_VLAN_OP_PUSH ||
			     opt_nh_spec->vlan_op == NNP_VLAN_OP_MANGLE) ? 1U : 0U;
	ps.has_qinq = opt_nh_spec->qinq_push ? 1U : 0U;
	ps.chain_to_l3 = (mgr->has_sdt2 || mgr->has_sdt3) ? 1U : 0U;
	memcpy(ps.peer_mac, opt_nh_spec->dmac, 6U);
	ps.session_id = opt_nh_spec->pppoe_sid;
	ps.inner_vid16 = opt_nh_spec->qinq_push ?
			 (uint16_t)(opt_nh_spec->inner_tci & 0x0fffU) :
			 (uint16_t)(opt_nh_spec->outer_tci & 0x0fffU);
	ps.mru16 = opt_nh_spec->mtu16 ? opt_nh_spec->mtu16 : 1492U;
	return nnp_ft_manager_acquire_pppoe_sess(mgr, &ps, hw_write, hw_ctx,
						 out_pppoe_idx);
}

int nnp_ft_manager_attach_ingress_pppoe(struct nnp_ft_manager *mgr,
					uint64_t cookie, uint8_t in_wan_port,
					const uint8_t *opt_peer_mac,
					uint16_t session_id,
					uint16_t inner_vid16,
					uint8_t out_lan_port,
					nnp_ft_zcam_hw_write_fn hw_write,
					void *hw_ctx)
{
	struct nnp_flow_slot *fs;
	uint16_t sess_idx = 0U;
	int fidx, ret;

	if (!mgr || in_wan_port > 6U || out_lan_port > 6U ||
	    session_id == 0x0000U || session_id == 0xffffU)
		return -EINVAL;
	if (!mgr->has_sdt5)
		return -EOPNOTSUPP;

	fidx = nnp_ft_find_cookie_idx(mgr, cookie);
	if (fidx < 0)
		return -ENOENT;
	fs = &mgr->flow_slots[fidx];

	if (opt_peer_mac) {
		struct nnp_ft_pppoe_sess_spec ps;

		memset(&ps, 0, sizeof(ps));
		ps.wan_hw_port = in_wan_port;
		ps.default_lan_port = out_lan_port;
		ps.has_outer_vlan = (inner_vid16 != 0U) ? 1U : 0U;
		ps.chain_to_l3 = (mgr->has_sdt2 || mgr->has_sdt3) ? 1U : 0U;
		memcpy(ps.peer_mac, opt_peer_mac, 6U);
		ps.session_id = session_id;
		ps.inner_vid16 = (uint16_t)(inner_vid16 & 0x0fffU);
		ps.mru16 = 1492U;
		ret = nnp_ft_manager_acquire_pppoe_sess(mgr, &ps, hw_write,
							hw_ctx, &sess_idx);
		if (ret != 0)
			return ret;
	} else {
		uint16_t idx, match_cnt = 0U;

		/*
		 * FG-W3-057c: When `FLOW_DISSECTOR_KEY_PPPOE` omits `ETH_ADDRS`,
		 * bind strictly to the active learned `(in_wan_port, session_id)`
		 * session (returning `-EAGAIN` if not yet learned or ambiguous,
		 * NEVER installing a zero/wildcard BRAS MAC spoofing hole!).
		 */
		for (idx = 1U; idx <= NNP_FT_MAX_PPPOE_SESS_IDX; ++idx) {
			struct nnp_pppoe_sess_slot *ps = &mgr->pppoe_slots[idx];

			if (ps->valid &&
			    ps->spec.wan_hw_port == in_wan_port &&
			    ps->spec.session_id == session_id) {
				sess_idx = idx;
				match_cnt++;
			}
		}
		if (match_cnt != 1U)
			return -EAGAIN;
		if (mgr->pppoe_slots[sess_idx].refcnt == 0xffffffffU)
			return -EOVERFLOW;
		mgr->pppoe_slots[sess_idx].refcnt++;
	}

	if (fs->pppoe_sess_idx != 0U)
		(void)nnp_ft_manager_release_pppoe_sess(
			mgr, fs->pppoe_sess_idx, hw_write, hw_ctx);
	fs->pppoe_sess_idx = sess_idx;
	fs->has_pppoe = 1U;
	return 0;
}

int nnp_ft_manager_install_v4(struct nnp_ft_manager *mgr, uint64_t cookie,
			      uint8_t in_port,
			      const struct nnp_ft_v4_compile_in *v4_in,
			      const struct nnp_ft_nh_spec *opt_nh_spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	struct nnp_ft_v4_compile_in local_in;
	struct nnp_leg_sdt2_ipv4_flow_val val32;
	uint8_t key_rw[16];
	uint16_t nh_idx = 0U, ppp_idx = 0U;
	int ret;

	if (!mgr || !v4_in)
		return -EINVAL;
	if (!mgr->has_sdt2)
		return -EOPNOTSUPP;

	if (opt_nh_spec) {
		ret = nnp_ft_manager_acquire_nh(mgr, opt_nh_spec,
						hw_write, hw_ctx, &nh_idx);
		if (ret != 0)
			return ret;
		ret = nnp_ft_maybe_acquire_egress_pppoe(
			mgr, in_port, opt_nh_spec, hw_write, hw_ctx, &ppp_idx);
		if (ret != 0) {
			(void)nnp_ft_manager_release_nh(mgr, nh_idx, hw_write, hw_ctx);
			return ret;
		}
	}

	local_in = *v4_in;
	local_in.nh_index = nh_idx;
	local_in.active_gen4 = mgr->active_gen4;
	local_in.epoch16 = mgr->now_epoch16;

	ret = nnp_ft_build_sdt2_ipv4(&local_in, NULL, key_rw, &val32);
	if (ret == 0) {
		ret = nnp_ft_commit_compiled_flow(
			mgr, cookie, false, in_port, local_in.dst_hw_port,
			local_in.pppoe_sid != 0U, key_rw, 16U,
			(const uint8_t *)&val32, nh_idx, ppp_idx,
			hw_write, hw_ctx);
	}
	if (ret != 0) {
		if (ppp_idx != 0U)
			(void)nnp_ft_manager_release_pppoe_sess(
				mgr, ppp_idx, hw_write, hw_ctx);
		if (nh_idx != 0U)
			(void)nnp_ft_manager_release_nh(mgr, nh_idx, hw_write, hw_ctx);
	}
	return ret;
}

int nnp_ft_manager_install_v6(struct nnp_ft_manager *mgr, uint64_t cookie,
			      uint8_t in_port,
			      const struct nnp_ft_v6_compile_in *v6_in,
			      const struct nnp_ft_nh_spec *opt_nh_spec,
			      nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	struct nnp_ft_v6_compile_in local_in;
	struct nnp_sdt3_ipv6_flow_val val16;
	uint8_t key_rw[32];
	uint16_t nh_idx = 0U, ppp_idx = 0U;
	int ret;

	if (!mgr || !v6_in)
		return -EINVAL;
	if (!mgr->has_sdt3)
		return -EOPNOTSUPP;

	if (opt_nh_spec) {
		ret = nnp_ft_manager_acquire_nh(mgr, opt_nh_spec,
						hw_write, hw_ctx, &nh_idx);
		if (ret != 0)
			return ret;
		ret = nnp_ft_maybe_acquire_egress_pppoe(
			mgr, in_port, opt_nh_spec, hw_write, hw_ctx, &ppp_idx);
		if (ret != 0) {
			(void)nnp_ft_manager_release_nh(mgr, nh_idx, hw_write, hw_ctx);
			return ret;
		}
	}

	local_in = *v6_in;
	local_in.nh_index = nh_idx;
	local_in.active_gen4 = mgr->active_gen4;
	local_in.epoch16 = mgr->now_epoch16;

	ret = nnp_ft_build_sdt3_ipv6(&local_in, NULL, key_rw, &val16);
	if (ret == 0) {
		ret = nnp_ft_commit_compiled_flow(
			mgr, cookie, true, in_port, local_in.dst_hw_port,
			local_in.pppoe_sid != 0U, key_rw, 32U,
			(const uint8_t *)&val16, nh_idx, ppp_idx,
			hw_write, hw_ctx);
	}
	if (ret != 0) {
		if (ppp_idx != 0U)
			(void)nnp_ft_manager_release_pppoe_sess(
				mgr, ppp_idx, hw_write, hw_ctx);
		if (nh_idx != 0U)
			(void)nnp_ft_manager_release_nh(mgr, nh_idx, hw_write, hw_ctx);
	}
	return ret;
}

int nnp_ft_manager_destroy_cookie(struct nnp_ft_manager *mgr, uint64_t cookie,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	int idx;

	if (!mgr)
		return -EINVAL;
	idx = nnp_ft_find_cookie_idx(mgr, cookie);
	if (idx < 0)
		return 0;
	return nnp_ft_erase_flow_slot(mgr, (uint16_t)idx, true, hw_write, hw_ctx);
}

uint32_t nnp_ft_manager_flush_port(struct nnp_ft_manager *mgr, uint8_t hw_port,
				   nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	uint32_t flushed = 0U, i;

	if (!mgr || hw_port == 0U)
		return 0U;
	for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
		const struct nnp_flow_slot *fs = &mgr->flow_slots[i];

		if (fs->occupied &&
		    (fs->in_port == hw_port || fs->out_port == hw_port)) {
			(void)nnp_ft_erase_flow_slot(mgr, (uint16_t)i, true,
						     hw_write, hw_ctx);
			flushed++;
		}
	}
	if (flushed > 0U)
		mgr->port_flushes++;
	return flushed;
}

uint32_t nnp_ft_manager_sync_caps(struct nnp_ft_manager *mgr,
				  uint64_t new_active_caps_mask,
				  bool hw_already_wiped,
				  nnp_ft_zcam_hw_write_fn hw_write, void *hw_ctx)
{
	uint32_t flushed = 0U, i;

	if (!mgr)
		return 0U;

	if (hw_already_wiped) {
		for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
			if (mgr->flow_slots[i].occupied)
				flushed++;
		}
		memset(mgr->cells64, 0, sizeof(mgr->cells64));
		memset(mgr->nh_slots, 0, sizeof(mgr->nh_slots));
		memset(mgr->pppoe_slots, 0, sizeof(mgr->pppoe_slots));
		memset(mgr->flow_slots, 0, sizeof(mgr->flow_slots));
		mgr->active_v4 = 0U;
		mgr->active_v6 = 0U;
		mgr->active_nh = 0U;
		mgr->active_pppoe_sess = 0U;
	} else {
		for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
			const struct nnp_flow_slot *fs = &mgr->flow_slots[i];

			if (!fs->occupied)
				continue;
			if (nnp_ft_check_offload_caps(new_active_caps_mask,
						      fs->is_ipv6 != 0U,
						      fs->has_pppoe != 0U) != 0) {
				(void)nnp_ft_erase_flow_slot(mgr, (uint16_t)i, true,
							     hw_write, hw_ctx);
				flushed++;
			}
		}
	}

	mgr->active_gen4 = (uint8_t)((mgr->active_gen4 + 1U) & 0x0fU);
	mgr->now_epoch16 = (uint16_t)(mgr->now_epoch16 + 1U);
	mgr->cap_flushes++;
	return flushed;
}

uint32_t nnp_ft_manager_sweep_expired(struct nnp_ft_manager *mgr,
				      nnp_ft_zcam_hw_write_fn hw_write,
				      void *hw_ctx)
{
	uint32_t swept = 0U, i;

	if (!mgr)
		return 0U;
	for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
		const struct nnp_flow_slot *fs = &mgr->flow_slots[i];

		if (fs->occupied && nnp_flow_slot_is_expired(mgr, fs)) {
			(void)nnp_ft_erase_flow_slot(mgr, (uint16_t)i, true,
						     hw_write, hw_ctx);
			swept++;
		}
	}
	return swept;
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

int nnp_idm_stage_tx_desc_body(uint64_t dma_addr, uint16_t frame_len,
			       uint8_t dst_hw_port,
			       uint32_t *out_addr_le_word0,
			       uint32_t out_body_words1_to_7[7])
{
	return nnp_idm_stage_tx_desc_csum(dma_addr, frame_len, dst_hw_port,
					  false, 0x08000000U, false, 0U, 0U,
					  out_addr_le_word0,
					  out_body_words1_to_7);
}


/*
 * W3-G79 (`FG-W3-079`): `SDT 14` ZCAM Stateless ACL & `SDT 11` ERAM SQM Policy
 * C11 Compiler + 4-Way Dual-CRC16 Anti-Collision ZCAM Manager (< 512B stack).
 */
static void nnp_ft_put_le32_bytes(uint8_t dst[4], uint32_t host_val)
{
	dst[0] = (uint8_t)(host_val & 0xffU);
	dst[1] = (uint8_t)((host_val >> 8) & 0xffU);
	dst[2] = (uint8_t)((host_val >> 16) & 0xffU);
	dst[3] = (uint8_t)((host_val >> 24) & 0xffU);
}

static uint32_t nnp_ft_rotl32(uint32_t v, unsigned int sh)
{
	return (v << sh) | (v >> (32U - sh));
}

int nnp_ft_compile_sdt14_acl_key(const struct nnp_leg_acl_rule_spec *spec,
				 uint8_t out_key_rw16[16])
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	uint8_t k16[16];
	uint32_t s_lo, s_hi, d_fold, kw3;
	int err;

	if (!spec || !out_key_rw16)
		return -EINVAL;
	if (spec->kind > NNP_ACL_KIND_IPV6_SRC_WILDCARD)
		return -EINVAL;

	memset(k16, 0, sizeof(k16));
	switch (spec->kind) {
	case NNP_ACL_KIND_IPV4_EXACT:
		if (spec->src_hw_port < 1U || spec->src_hw_port > 6U ||
		    spec->proto == 0U)
			return -EINVAL;
		nnp_ft_put_le32_bytes(&k16[0], spec->v4_sip);
		nnp_ft_put_le32_bytes(&k16[4], spec->v4_dip);
		nnp_ft_put_le32_bytes(&k16[8],
				      (((uint32_t)spec->sport) << 16) |
				      (uint32_t)spec->dport);
		kw3 = (((uint32_t)spec->src_hw_port & 0x3fU) << 24) |
		      (1U << 16) | (uint32_t)spec->proto;
		nnp_ft_put_le32_bytes(&k16[12], kw3);
		break;
	case NNP_ACL_KIND_IPV4_SRC_WILDCARD:
		nnp_ft_put_le32_bytes(&k16[0], spec->v4_sip);
		break;
	case NNP_ACL_KIND_IPV6_EXACT:
		s_lo = spec->v6_sip[0] ^ nnp_ft_rotl32(spec->v6_sip[2], 7U);
		s_hi = spec->v6_sip[1] ^ spec->v6_sip[3];
		d_fold = (spec->v6_dip[0] ^ spec->v6_dip[2]) ^
			 (spec->v6_dip[1] ^ spec->v6_dip[3]);
		kw3 = (1U << 17) | (1U << 16) | (uint32_t)spec->dport;
		nnp_ft_put_le32_bytes(&k16[0], s_lo);
		nnp_ft_put_le32_bytes(&k16[4], s_hi);
		nnp_ft_put_le32_bytes(&k16[8], d_fold);
		nnp_ft_put_le32_bytes(&k16[12], kw3);
		break;
	case NNP_ACL_KIND_IPV6_SRC_WILDCARD:
		s_lo = spec->v6_sip[0] ^ nnp_ft_rotl32(spec->v6_sip[2], 7U);
		s_hi = spec->v6_sip[1] ^ spec->v6_sip[3];
		kw3 = (1U << 17);
		nnp_ft_put_le32_bytes(&k16[0], s_lo);
		nnp_ft_put_le32_bytes(&k16[4], s_hi);
		nnp_ft_put_le32_bytes(&k16[12], kw3);
		break;
	default:
		return -EINVAL;
	}

	err = nnp_leg_zcam_pack_key_rw(k16, 16U, 16U, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw16, rw_tmp, 16U);
	return 0;
}

int nnp_ft_compile_sdt14_acl_rule(const struct nnp_leg_acl_rule_spec *spec,
				  uint8_t out_key_rw16[16],
				  uint8_t out_val_le16[16])
{
	uint32_t w0, w1, punt_tag;
	int err;

	if (!spec || !out_key_rw16 || !out_val_le16)
		return -EINVAL;
	if (spec->action > NNP_ACL_ACT_FORWARD ||
	    spec->remark_dscp > 1U ||
	    spec->new_dscp6 > 63U ||
	    spec->plcr_enable > 1U ||
	    spec->plcr_meter_id > 4095U ||
	    spec->qid3 > 7U)
		return -EINVAL;
	if (spec->action == NNP_ACL_ACT_FORWARD &&
	    (spec->dst_hw_port < 1U || spec->dst_hw_port > 5U))
		return -EINVAL;

	err = nnp_ft_compile_sdt14_acl_key(spec, out_key_rw16);
	if (err != 0)
		return err;

	/*
	 * FG-107 Silicon Law: ZCAM `0x0004` returns `BIT(31) == 0` on HIT and
	 * `0xc0000000` on MISS, so `w0[31]` MUST strictly remain 0 (`& 0x7fffffffU`).
	 */
	w0 = ((1U << 30) |
	      ((uint32_t)spec->action & 0x03U) |
	      (spec->remark_dscp ? (1U << 7) : 0U) |
	      (((uint32_t)spec->new_dscp6 & 0x3fU) << 8) |
	      (spec->plcr_enable ? (1U << 15) : 0U)) & 0x7fffffffU;
	w1 = ((uint32_t)spec->dst_hw_port & 0x3fU) |
	     (((uint32_t)spec->qid3 & 0x07U) << 8) |
	     (((uint32_t)spec->plcr_meter_id & 0x0fffU) << 16);
	punt_tag = spec->acl_punt_tag32;
	if (spec->action == NNP_LEG_ACL_ACT_PUNT_CPU && punt_tag == 0U)
		punt_tag = NNP_ACL_AUDIT_TAG_BASE;

	memset(out_val_le16, 0, 16U);
	nnp_ft_put_le32_bytes(&out_val_le16[0], w0);
	nnp_ft_put_le32_bytes(&out_val_le16[4], w1);
	nnp_ft_put_le32_bytes(&out_val_le16[8], punt_tag);
	return 0;
}

void nnp_acl_mgr_init(struct nnp_acl_zcam_mgr *mgr, uint8_t zcam_tid)
{
	if (!mgr)
		return;
	memset(mgr, 0, sizeof(*mgr));
	mgr->zcam_tid = (uint8_t)(zcam_tid & 0x1fU);
	mgr->sdt_ready = 1U;
}

int nnp_acl_mgr_upsert(struct nnp_acl_zcam_mgr *mgr,
		       const struct nnp_leg_acl_rule_spec *spec,
		       nnp_acl_zcam_slot_write_fn hw_write, void *hw_ctx,
		       uint8_t *out_zblock, uint8_t *out_zaddr)
{
	uint16_t ways[NNP_HW_ZCAM_WAYS];
	uint8_t key_rw16[16], val_le16[16];
	int free_way = -1;
	unsigned int w;
	uint16_t chosen;
	uint8_t zb, za;
	int err;

	if (!mgr || !mgr->sdt_ready || !spec)
		return -EINVAL;
	err = nnp_ft_compile_sdt14_acl_rule(spec, key_rw16, val_le16);
	if (err != 0)
		return err;

	nnp_ft_zcam_4way_slots(mgr->zcam_tid, key_rw16, 16U, ways);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		struct nnp_acl_zcam_slot *sl = &mgr->slots[ways[w]];

		if (sl->valid) {
			if (memcmp(sl->key_rw16, key_rw16, 16U) == 0) {
				zb = (uint8_t)(ways[w] >> 8);
				za = (uint8_t)(ways[w] & 0xffU);
				if (hw_write) {
					err = hw_write(hw_ctx, NNP_SDT14_ACL_NO,
						       zb, za, key_rw16,
						       val_le16, true);
					if (err != 0)
						return err;
				}
				sl->kind = spec->kind;
				sl->action = spec->action;
				memcpy(sl->val_le16, val_le16, 16U);
				mgr->in_place_updates++;
				if (out_zblock)
					*out_zblock = zb;
				if (out_zaddr)
					*out_zaddr = za;
				return 0;
			}
		} else if (free_way < 0) {
			free_way = (int)w;
		}
	}

	if (free_way < 0) {
		mgr->collisions++;
		return -ENOSPC;
	}

	chosen = ways[(unsigned int)free_way];
	zb = (uint8_t)(chosen >> 8);
	za = (uint8_t)(chosen & 0xffU);
	if (hw_write) {
		err = hw_write(hw_ctx, NNP_SDT14_ACL_NO, zb, za,
			       key_rw16, val_le16, true);
		if (err != 0)
			return err;
	}
	mgr->slots[chosen].valid = 1U;
	mgr->slots[chosen].kind = spec->kind;
	mgr->slots[chosen].action = spec->action;
	memcpy(mgr->slots[chosen].key_rw16, key_rw16, 16U);
	memcpy(mgr->slots[chosen].val_le16, val_le16, 16U);
	mgr->active_rules++;
	if (out_zblock)
		*out_zblock = zb;
	if (out_zaddr)
		*out_zaddr = za;
	return 0;
}

int nnp_acl_mgr_delete(struct nnp_acl_zcam_mgr *mgr,
		       const struct nnp_leg_acl_rule_spec *key_spec,
		       nnp_acl_zcam_slot_write_fn hw_write, void *hw_ctx)
{
	uint16_t ways[NNP_HW_ZCAM_WAYS];
	uint8_t key_rw16[16], zero16[16];
	unsigned int w;
	int err;

	if (!mgr || !mgr->sdt_ready || !key_spec)
		return -EINVAL;
	err = nnp_ft_compile_sdt14_acl_key(key_spec, key_rw16);
	if (err != 0)
		return err;

	memset(zero16, 0, sizeof(zero16));
	nnp_ft_zcam_4way_slots(mgr->zcam_tid, key_rw16, 16U, ways);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		struct nnp_acl_zcam_slot *sl = &mgr->slots[ways[w]];

		if (sl->valid && memcmp(sl->key_rw16, key_rw16, 16U) == 0) {
			uint8_t zb = (uint8_t)(ways[w] >> 8);
			uint8_t za = (uint8_t)(ways[w] & 0xffU);

			if (hw_write) {
				err = hw_write(hw_ctx, NNP_SDT14_ACL_NO,
					       zb, za, key_rw16, zero16, false);
				if (err != 0)
					return err;
			}
			memset(sl, 0, sizeof(*sl));
			if (mgr->active_rules > 0U)
				mgr->active_rules--;
			return 0;
		}
	}
	return -ENOENT;
}

uint32_t nnp_acl_mgr_flush_all(struct nnp_acl_zcam_mgr *mgr,
			       nnp_acl_zcam_slot_write_fn hw_write,
			       void *hw_ctx)
{
	uint8_t zero16[16];
	uint32_t flushed = 0U;
	uint32_t idx;

	if (!mgr)
		return 0U;
	memset(zero16, 0, sizeof(zero16));
	for (idx = 0U; idx < NNP_ACL_ZCAM_SLOTS; ++idx) {
		struct nnp_acl_zcam_slot *sl = &mgr->slots[idx];

		if (!sl->valid)
			continue;
		if (hw_write)
			(void)hw_write(hw_ctx, NNP_SDT14_ACL_NO,
				       (uint8_t)(idx >> 8),
				       (uint8_t)(idx & 0xffU),
				       sl->key_rw16, zero16, false);
		memset(sl, 0, sizeof(*sl));
		flushed++;
	}
	mgr->active_rules = 0U;
	return flushed;
}

int nnp_ft_compile_sdt11_sqm_policy(const struct nnp_sqm_policy_spec *spec,
				    uint8_t out_row16[16])
{
	uint32_t w0, w1, w2, w3;

	if (!spec || !out_row16)
		return -EINVAL;
	if (spec->dscp6 >= NNP_SDT11_SQM_DEPTH || spec->valid > 1U)
		return -EINVAL;

	memset(out_row16, 0, 16U);
	if (!spec->valid)
		return 0;

	if (spec->pon_uplink > 1U || spec->remark_dscp > 1U ||
	    spec->new_dscp6 >= NNP_SDT11_SQM_DEPTH ||
	    spec->chain_next_anchor > 1U || spec->plcr_enable > 1U ||
	    spec->plcr_meter_id > 4095U || spec->alt_is_pon > 1U)
		return -EINVAL;

	if (!spec->chain_next_anchor && spec->dst_hw_port == 0U)
		return -EINVAL;
	if (spec->dst_hw_port > 6U || spec->alt_wan_hw_port > 6U)
		return -EINVAL;

	/* FG-W3-079c: Enforce strict UNI (1..5, qid 0..7) vs PON (port 6, qid 0..319, gem!=0) */
	if (spec->pon_uplink) {
		if (spec->dst_hw_port != 6U || spec->qid9 >= 320U ||
		    spec->pon_gem_id == 0U)
			return -EINVAL;
	} else {
		if (spec->dst_hw_port == 6U || spec->qid9 > 7U)
			return -EINVAL;
	}

	if (spec->alt_is_pon) {
		if (spec->alt_wan_hw_port != 6U || spec->alt_pon_qid9 >= 320U ||
		    spec->pon_gem_id == 0U)
			return -EINVAL;
	} else {
		if (spec->alt_wan_hw_port == 6U || spec->alt_pon_qid9 > 7U)
			return -EINVAL;
	}

	/* FG-W3-076a / FG-W3-079c: Fallback port cannot equal primary port */
	if (spec->dst_hw_port != 0U && spec->alt_wan_hw_port != 0U &&
	    spec->alt_wan_hw_port == spec->dst_hw_port)
		return -EINVAL;

	w0 = 0x80000000U |
	     ((uint32_t)spec->dst_hw_port & 0x3fU) |
	     (spec->pon_uplink ? (1U << 6) : 0U) |
	     (spec->remark_dscp ? (1U << 7) : 0U) |
	     (((uint32_t)spec->new_dscp6 & 0x3fU) << 8) |
	     (spec->chain_next_anchor ? (1U << 14) : 0U) |
	     (spec->plcr_enable ? (1U << 15) : 0U);
	w1 = ((uint32_t)spec->qid9 & 0x01ffU) |
	     (((uint32_t)spec->plcr_meter_id & 0x0fffU) << 16);
	w2 = (uint32_t)spec->pon_gem_id |
	     (((uint32_t)spec->alt_wan_hw_port & 0x3fU) << 16) |
	     (spec->alt_is_pon ? (1U << 22) : 0U);
	w3 = (uint32_t)spec->alt_pon_qid9 & 0x01ffU;

	nnp_ft_put_le32_bytes(&out_row16[0], w0);
	nnp_ft_put_le32_bytes(&out_row16[4], w1);
	nnp_ft_put_le32_bytes(&out_row16[8], w2);
	nnp_ft_put_le32_bytes(&out_row16[12], w3);
	return 0;
}

int nnp_ft_compile_sdt12_woe_sta_key(const uint8_t sta_dmac[6],
				     uint16_t bss_vid12,
				     uint8_t out_key_rw8[8])
{
	uint8_t rw_tmp[NNP_ZCAM_MAX_KEY_BYTES];
	uint8_t k8[8];
	uint32_t kw0, kw1;
	uint8_t mac_or = 0U;
	unsigned int i;
	int err;

	if (!sta_dmac || !out_key_rw8)
		return -EINVAL;
	/* FG-W3-090a: Reject multicast/broadcast & all-zero STA MAC and reserved VID 0xfff */
	if ((sta_dmac[0] & 0x01U) != 0U || bss_vid12 >= 0x0fffU)
		return -EINVAL;
	for (i = 0U; i < 6U; ++i)
		mac_or |= sta_dmac[i];
	if (mac_or == 0U)
		return -EINVAL;

	kw0 = ((uint32_t)sta_dmac[0] << 24) |
	      ((uint32_t)sta_dmac[1] << 16) |
	      ((uint32_t)sta_dmac[2] << 8) |
	      (uint32_t)sta_dmac[3];
	kw1 = ((uint32_t)sta_dmac[4] << 24) |
	      ((uint32_t)sta_dmac[5] << 16) |
	      ((uint32_t)bss_vid12 & 0x0fffU);
	nnp_ft_put_le32_bytes(&k8[0], kw0);
	nnp_ft_put_le32_bytes(&k8[4], kw1);

	err = nnp_leg_zcam_pack_key_rw(k8, 8U, 16U, rw_tmp);
	if (err != 0)
		return err;
	memcpy(out_key_rw8, rw_tmp, 8U);
	return 0;
}

int nnp_ft_compile_sdt12_woe_sta_rule(const struct nnp_leg_woe_sta_spec *spec,
				      uint8_t out_key_rw8[8],
				      uint8_t out_val_le16[16])
{
	uint32_t w0, w1;
	int err;

	if (!spec || !out_key_rw8 || !out_val_le16)
		return -EINVAL;
	/*
	 * FG-W3-090a: Enforce WOE virtual port in 7..63 (never 0 or wired/PON 1..6),
	 * MT7916 WTBL WCID in 1..543 (< 544, 0 reserved BMC), and WMM TID 0..7.
	 */
	if (spec->woe_vport < NNP_LEG_WOE_MIN_VPORT ||
	    spec->woe_vport > NNP_LEG_WOE_MAX_VPORT)
		return -EINVAL;
	if (spec->wcid12 == 0U || spec->wcid12 > NNP_LEG_WOE_MAX_WCID)
		return -EINVAL;
	if (spec->sta_authorized_8021x > 1U || spec->use_dscp_wmm_tid > 1U ||
	    spec->default_tid3 > 7U || spec->plcr_enable > 1U ||
	    spec->plcr_meter_id12 > 4095U)
		return -EINVAL;

	err = nnp_ft_compile_sdt12_woe_sta_key(spec->sta_dmac, spec->bss_vid12,
					       out_key_rw8);
	if (err != 0)
		return err;

	w0 = ((1U << 30) |
	      ((uint32_t)spec->woe_vport & 0x3fU) |
	      (spec->sta_authorized_8021x ? (1U << 6) : 0U) |
	      (spec->use_dscp_wmm_tid ? (1U << 7) : 0U) |
	      (((uint32_t)spec->default_tid3 & 0x07U) << 8) |
	      (spec->plcr_enable ? (1U << 11) : 0U) |
	      (((uint32_t)spec->wcid12 & 0x0fffU) << 12)) & 0x7fffffffU;
	w1 = (uint32_t)spec->ba_active_tids_mask8 |
	     ((uint32_t)spec->bss_idx8 << 8) |
	     (((uint32_t)spec->plcr_meter_id12 & 0x0fffU) << 16);

	memset(out_val_le16, 0, 16U);
	nnp_ft_put_le32_bytes(&out_val_le16[0], w0);
	nnp_ft_put_le32_bytes(&out_val_le16[4], w1);
	return 0;
}

void nnp_woe_mgr_init(struct nnp_woe_zcam_mgr *mgr, uint8_t zcam_tid)
{
	if (!mgr)
		return;
	memset(mgr, 0, sizeof(*mgr));
	mgr->zcam_tid = (uint8_t)(zcam_tid & 0x1fU);
	mgr->sdt_ready = 1U;
}

static int nnp_woe_cuckoo_relocate(struct nnp_woe_zcam_mgr *mgr,
				   const uint16_t root_ways[NNP_HW_ZCAM_WAYS],
				   nnp_woe_zcam_slot_write_fn hw_write,
				   void *hw_ctx, uint16_t *out_freed_slot)
{
	uint16_t q_slot[32];
	int8_t q_parent[32];
	uint16_t alt_ways[NNP_HW_ZCAM_WAYS];
	unsigned int head = 0U, tail = 0U, w, k;

	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		bool dup = false;

		for (k = 0U; k < tail; ++k) {
			if (q_slot[k] == root_ways[w]) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			q_slot[tail] = root_ways[w];
			q_parent[tail] = -1;
			tail++;
		}
	}

	while (head < tail) {
		uint16_t cur_slot = q_slot[head];
		const struct nnp_woe_zcam_slot *cur = &mgr->slots[cur_slot];
		int cur_idx = (int)head;

		head++;
		nnp_ft_zcam_4way_slots(mgr->zcam_tid, cur->key_rw8, 8U,
				       alt_ways);
		for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
			uint16_t cand = alt_ways[w];
			bool seen = false;

			for (k = 0U; k < tail; ++k) {
				if (q_slot[k] == cand) {
					seen = true;
					break;
				}
			}
			if (seen)
				continue;

			if (!mgr->slots[cand].valid) {
				/*
				 * FG-W3-090c: Make-Before-Break backward Cuckoo
				 * displacement: write each displaced STA to its
				 * new free ZCAM bank BEFORE overwriting its old
				 * bank so 32 in-flight microthreads see 0 miss!
				 */
				uint16_t dst_slot = cand;
				int p = cur_idx;

				while (p >= 0) {
					uint16_t src_slot = q_slot[(unsigned int)p];
					struct nnp_woe_zcam_slot *src =
						&mgr->slots[src_slot];

					if (hw_write) {
						int err = hw_write(
							hw_ctx,
							NNP_SDT12_WOE_STA_NO,
							(uint8_t)(dst_slot >> 8),
							(uint8_t)(dst_slot & 0xffU),
							src->key_rw8,
							src->val_le16, true);
						if (err != 0)
							return err;
					}
					mgr->slots[dst_slot] = *src;
					mgr->cuckoo_moves++;
					dst_slot = src_slot;
					p = (int)q_parent[(unsigned int)p];
				}
				*out_freed_slot = dst_slot;
				return 0;
			}

			if (tail < 32U) {
				q_slot[tail] = cand;
				q_parent[tail] = (int8_t)cur_idx;
				tail++;
			}
		}
	}
	return -ENOSPC;
}

int nnp_woe_mgr_upsert(struct nnp_woe_zcam_mgr *mgr,
		       const struct nnp_leg_woe_sta_spec *spec,
		       nnp_woe_zcam_slot_write_fn hw_write, void *hw_ctx,
		       uint8_t *out_zblock, uint8_t *out_zaddr)
{
	uint16_t ways[NNP_HW_ZCAM_WAYS];
	uint8_t key_rw8[8], val_le16[16];
	uint16_t chosen = 0xffffU;
	uint8_t load_even, load_odd, zb, za;
	unsigned int w;
	int err;

	if (!mgr || !mgr->sdt_ready || !spec)
		return -EINVAL;
	err = nnp_ft_compile_sdt12_woe_sta_rule(spec, key_rw8, val_le16);
	if (err != 0)
		return err;

	nnp_ft_zcam_4way_slots(mgr->zcam_tid, key_rw8, 8U, ways);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		struct nnp_woe_zcam_slot *sl = &mgr->slots[ways[w]];

		if (sl->valid && memcmp(sl->key_rw8, key_rw8, 8U) == 0) {
			zb = (uint8_t)(ways[w] >> 8);
			za = (uint8_t)(ways[w] & 0xffU);
			if (hw_write) {
				err = hw_write(hw_ctx, NNP_SDT12_WOE_STA_NO,
					       zb, za, key_rw8, val_le16, true);
				if (err != 0)
					return err;
			}
			sl->woe_vport = spec->woe_vport;
			sl->wcid12 = spec->wcid12;
			sl->bss_vid12 = spec->bss_vid12;
			sl->ba_active_tids_mask8 = spec->ba_active_tids_mask8;
			sl->sta_authorized_8021x = spec->sta_authorized_8021x;
			memcpy(sl->val_le16, val_le16, 16U);
			mgr->in_place_updates++;
			if (out_zblock)
				*out_zblock = zb;
			if (out_zaddr)
				*out_zaddr = za;
			return 0;
		}
	}

	/* Power-of-Two-Choices (d=2) Least-Loaded Bank selection ({0,2} vs {1,3}) */
	load_even = (uint8_t)(mgr->slots[ways[0]].valid + mgr->slots[ways[2]].valid);
	load_odd = (uint8_t)(mgr->slots[ways[1]].valid + mgr->slots[ways[3]].valid);
	if (load_even <= load_odd && load_even < 2U) {
		chosen = !mgr->slots[ways[0]].valid ? ways[0] : ways[2];
	} else if (load_odd < 2U) {
		chosen = !mgr->slots[ways[1]].valid ? ways[1] : ways[3];
	} else if (load_even < 2U) {
		chosen = !mgr->slots[ways[0]].valid ? ways[0] : ways[2];
	} else {
		err = nnp_woe_cuckoo_relocate(mgr, ways, hw_write, hw_ctx,
					      &chosen);
		if (err != 0) {
			mgr->collisions++;
			return err;
		}
	}

	zb = (uint8_t)(chosen >> 8);
	za = (uint8_t)(chosen & 0xffU);
	if (hw_write) {
		err = hw_write(hw_ctx, NNP_SDT12_WOE_STA_NO, zb, za,
			       key_rw8, val_le16, true);
		if (err != 0)
			return err;
	}
	mgr->slots[chosen].valid = 1U;
	mgr->slots[chosen].woe_vport = spec->woe_vport;
	mgr->slots[chosen].wcid12 = spec->wcid12;
	mgr->slots[chosen].bss_vid12 = spec->bss_vid12;
	mgr->slots[chosen].ba_active_tids_mask8 = spec->ba_active_tids_mask8;
	mgr->slots[chosen].sta_authorized_8021x = spec->sta_authorized_8021x;
	memcpy(mgr->slots[chosen].key_rw8, key_rw8, 8U);
	memcpy(mgr->slots[chosen].val_le16, val_le16, 16U);
	mgr->active_stas++;
	if (out_zblock)
		*out_zblock = zb;
	if (out_zaddr)
		*out_zaddr = za;
	return 0;
}

int nnp_woe_mgr_update_ba_mask(struct nnp_woe_zcam_mgr *mgr,
			       const uint8_t sta_dmac[6], uint16_t bss_vid12,
			       uint8_t new_ba_mask8,
			       nnp_woe_zcam_slot_write_fn hw_write,
			       void *hw_ctx)
{
	uint16_t ways[NNP_HW_ZCAM_WAYS];
	uint8_t key_rw8[8], new_val16[16];
	unsigned int w;
	int err;

	if (!mgr || !mgr->sdt_ready)
		return -EINVAL;
	err = nnp_ft_compile_sdt12_woe_sta_key(sta_dmac, bss_vid12, key_rw8);
	if (err != 0)
		return err;

	nnp_ft_zcam_4way_slots(mgr->zcam_tid, key_rw8, 8U, ways);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		struct nnp_woe_zcam_slot *sl = &mgr->slots[ways[w]];

		if (sl->valid && memcmp(sl->key_rw8, key_rw8, 8U) == 0) {
			uint8_t zb = (uint8_t)(ways[w] >> 8);
			uint8_t za = (uint8_t)(ways[w] & 0xffU);

			memcpy(new_val16, sl->val_le16, 16U);
			new_val16[4] = new_ba_mask8; /* w1[7:0] in LE32 */
			if (hw_write) {
				err = hw_write(hw_ctx, NNP_SDT12_WOE_STA_NO,
					       zb, za, key_rw8, new_val16, true);
				if (err != 0)
					return err;
			}
			sl->val_le16[4] = new_ba_mask8;
			sl->ba_active_tids_mask8 = new_ba_mask8;
			mgr->ba_mask_updates++;
			mgr->in_place_updates++;
			return 0;
		}
	}
	return -ENOENT;
}

int nnp_woe_mgr_delete(struct nnp_woe_zcam_mgr *mgr,
		       const uint8_t sta_dmac[6], uint16_t bss_vid12,
		       nnp_woe_zcam_slot_write_fn hw_write, void *hw_ctx)
{
	uint16_t ways[NNP_HW_ZCAM_WAYS];
	uint8_t key_rw8[8], zero16[16];
	unsigned int w;
	int err;

	if (!mgr || !mgr->sdt_ready)
		return -EINVAL;
	err = nnp_ft_compile_sdt12_woe_sta_key(sta_dmac, bss_vid12, key_rw8);
	if (err != 0)
		return err;

	memset(zero16, 0, sizeof(zero16));
	nnp_ft_zcam_4way_slots(mgr->zcam_tid, key_rw8, 8U, ways);
	for (w = 0U; w < NNP_HW_ZCAM_WAYS; ++w) {
		struct nnp_woe_zcam_slot *sl = &mgr->slots[ways[w]];

		if (sl->valid && memcmp(sl->key_rw8, key_rw8, 8U) == 0) {
			uint8_t zb = (uint8_t)(ways[w] >> 8);
			uint8_t za = (uint8_t)(ways[w] & 0xffU);

			if (hw_write) {
				err = hw_write(hw_ctx, NNP_SDT12_WOE_STA_NO,
					       zb, za, key_rw8, zero16, false);
				if (err != 0)
					return err;
			}
			memset(sl, 0, sizeof(*sl));
			if (mgr->active_stas > 0U)
				mgr->active_stas--;
			return 0;
		}
	}
	return -ENOENT;
}

uint32_t nnp_woe_mgr_flush_all(struct nnp_woe_zcam_mgr *mgr,
			       nnp_woe_zcam_slot_write_fn hw_write,
			       void *hw_ctx)
{
	uint8_t zero16[16];
	uint32_t flushed = 0U;
	uint32_t idx;

	if (!mgr)
		return 0U;
	memset(zero16, 0, sizeof(zero16));
	for (idx = 0U; idx < NNP_WOE_ZCAM_SLOTS; ++idx) {
		struct nnp_woe_zcam_slot *sl = &mgr->slots[idx];

		if (!sl->valid)
			continue;
		if (hw_write)
			(void)hw_write(hw_ctx, NNP_SDT12_WOE_STA_NO,
				       (uint8_t)(idx >> 8),
				       (uint8_t)(idx & 0xffU),
				       sl->key_rw8, zero16, false);
		memset(sl, 0, sizeof(*sl));
		flushed++;
	}
	mgr->active_stas = 0U;
	return flushed;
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
