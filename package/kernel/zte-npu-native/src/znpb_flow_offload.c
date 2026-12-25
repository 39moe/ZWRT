// SPDX-License-Identifier: GPL-2.0-only
/*
 * Native NPU Opt-In Linux 7.3.8 `TC_SETUP_FT` Hardware ZCAM Flow Offload (`znpb_flow_offload.c`)
 *
 * Stage C (`W3-G23 .. W3-G30`) Production Kernel Integration onto `nnp_flow_table`:
 *   - Exact `nnp_hw_abi.h` `SDT 2 / SDT 3 / SDT 4` structures (`1+key+row <= 64B`, `BIT(31)==0`, 0 256b ERAM);
 *   - Active `(builtin_caps_mask | active_mod_caps_mask)` capability gate (`IPV4_NAT`, `IPV6_FWD`, `PPPOE`);
 *   - `FLOW_ACTION_VLAN_PUSH / POP / MANGLE` & `FLOW_ACTION_PPPOE_PUSH` mapped into `SDT 4` (`FG-W3-025`);
 *   - Full-tuple 255-entry refcounted `SDT 4` Next-Hop table with zero-leak / zero-UAF rollback (`FG-W3-026`);
 *   - Unified 256-cell physical ZCAM (`PPS+0x50004` `crc16_rev49 & 0xff`) collision guard (`FG-W3-027`);
 *   - Automatic port link-down / speed-change flow flush (`FG-W3-029`) & base/`.nnp` caps-sync flush (`FG-W3-030`).
 */
#include <linux/delay.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jiffies.h>
#include <linux/seq_file.h>
#include <net/flow_offload.h>
#include <net/rtnetlink.h>
#include "znpb_drv.h"
#include "znpb_pon.h"
#include "nnp_flow_table.h"

struct znpb_ft_state {
	struct list_head block_cb_list;
	u32 rejected_fallback;
	u32 stats_queries;
	u64 last_me_out_sop;
	u64 last_cpu_rx_pkts;
	unsigned long last_hw_active_jiffies;
	bool stats_primed;
	struct nnp_ft_manager mgr;
};

struct znpb_ft_cb_ctx {
	struct znpb_priv *priv;
	u8 in_hw_port;
};

static const struct znpb_parsed_sdt *znpb_ft_find_sdt(const struct znpb_priv *priv,
						      u8 sdt_no)
{
	u32 i;

	for (i = 0U; i < priv->custom_sdt_count; ++i) {
		if (priv->custom_sdts[i].sdt_no == sdt_no)
			return &priv->custom_sdts[i];
	}
	return NULL;
}

static void znpb_ft_refresh_sdt_bindings_locked(struct znpb_priv *priv)
{
	const struct znpb_parsed_sdt *s2 = znpb_ft_find_sdt(priv, 2U);
	const struct znpb_parsed_sdt *s3 = znpb_ft_find_sdt(priv, 3U);
	const struct znpb_parsed_sdt *s4 = znpb_ft_find_sdt(priv, 4U);
	const struct znpb_parsed_sdt *s5 = znpb_ft_find_sdt(priv, 5U);
	bool ok2 = s2 && nnp_ft_validate_sdt_binding(2U, s2->storage_kind,
						     s2->key_bytes, s2->row_bytes) == 0;
	bool ok3 = s3 && nnp_ft_validate_sdt_binding(3U, s3->storage_kind,
						     s3->key_bytes, s3->row_bytes) == 0;
	bool ok4 = s4 && nnp_ft_validate_sdt_binding(4U, s4->storage_kind,
						     s4->key_bytes, s4->row_bytes) == 0;
	bool ok5 = s5 && nnp_ft_validate_sdt_binding(5U, s5->storage_kind,
						     s5->key_bytes, s5->row_bytes) == 0;

	nnp_ft_manager_bind_sdts(&priv->ft_state->mgr,
				 ok2, ok2 ? s2->zcam_tid : 0U,
				 ok3, ok3 ? s3->zcam_tid : 0U,
				 ok4, ok4 ? s4->zcam_tid : 0U);
	nnp_ft_manager_bind_sdt5(&priv->ft_state->mgr,
				 ok5, ok5 ? s5->zcam_tid : 0U);
}

static int znpb_ft_hw_zcam_cb(void *hw_ctx, uint8_t sdt_no,
			      const uint8_t *key_rw, const uint8_t *val_le,
			      bool valid)
{
	struct znpb_priv *priv = hw_ctx;
	const struct znpb_parsed_sdt *sdt = znpb_ft_find_sdt(priv, sdt_no);
	struct znpb_parsed_sdt fallback;
	int ret;

	if (!sdt && !valid && priv->ft_state) {
		const struct nnp_ft_manager *mg = &priv->ft_state->mgr;

		memset(&fallback, 0, sizeof(fallback));
		fallback.sdt_no = sdt_no;
		fallback.storage_kind = ZNPB_STORAGE_ZCAM_HASH;
		fallback.zcam_width = 3U;
		if (sdt_no == 2U && mg->has_sdt2) {
			fallback.zcam_tid = mg->sdt2_tid;
			fallback.key_bytes = NNP_SDT2_IPV4_FLOW_KEY_BYTES;
			fallback.row_bytes = NNP_SDT2_IPV4_FLOW_ROW_BYTES;
			sdt = &fallback;
		} else if (sdt_no == 3U && mg->has_sdt3) {
			fallback.zcam_tid = mg->sdt3_tid;
			fallback.key_bytes = NNP_SDT3_IPV6_FLOW_KEY_BYTES;
			fallback.row_bytes = NNP_SDT3_IPV6_FLOW_ROW_BYTES;
			sdt = &fallback;
		} else if (sdt_no == 4U && mg->has_sdt4) {
			fallback.zcam_tid = mg->sdt4_tid;
			fallback.key_bytes = NNP_SDT4_NH_ENCAP_KEY_BYTES;
			fallback.row_bytes = NNP_SDT4_NH_ENCAP_ROW_BYTES;
			sdt = &fallback;
		} else if (sdt_no == 5U && mg->has_sdt5) {
			fallback.zcam_tid = mg->sdt5_tid;
			fallback.key_bytes = NNP_SDT5_PPPOE_SESS_KEY_BYTES;
			fallback.row_bytes = NNP_SDT5_PPPOE_SESS_ROW_BYTES;
			sdt = &fallback;
		}
	}
	if (!sdt)
		return -ENOENT;
	mutex_lock(&priv->np_ind_lock);
	if (priv->ft_state) {
		const struct nnp_ft_manager *mg = &priv->ft_state->mgr;

		ret = znpb_zcam_write_entry_slot(priv, sdt, mg->pending_zblock,
						 mg->pending_zcell,
						 mg->pending_zaddr, key_rw,
						 val_le, valid);
	} else {
		ret = znpb_zcam_write_entry(priv, sdt, key_rw, val_le, valid);
	}
	mutex_unlock(&priv->np_ind_lock);
	if (!valid && !ret)
		udelay(2);
	return ret;
}

static int znpb_match_single_netdev_hw_port(const struct znpb_priv *priv,
					    const struct net_device *dev,
					    u8 *out_hw_port)
{
	u32 i;

	if (dev == READ_ONCE(priv->primary_ndev)) {
		*out_hw_port = priv->primary_hw_port ?
			       priv->primary_hw_port : ZNPB_DEFAULT_PRIMARY_HW_PORT;
		return 0;
	}
	if (priv->has_pon_port && dev == READ_ONCE(priv->pon_ndev)) {
		*out_hw_port = priv->pon_hw_port;
		return 0;
	}
	for (i = 0U; i < priv->ge_port_count; ++i) {
		if (priv->ge_ports[i].active && priv->ge_ports[i].ndev == dev) {
			*out_hw_port = priv->ge_ports[i].hw_port;
			return 0;
		}
	}
	return -EOPNOTSUPP;
}

static bool znpb_is_tunnel_or_noarp_dev(const struct net_device *dev)
{
	const char *kind;

	if (!dev)
		return true;
	kind = dev->rtnl_link_ops ? dev->rtnl_link_ops->kind : NULL;
	return nnp_ft_is_tunnel_or_noarp_netdev(dev->type, dev->flags, 0U,
						kind);
}

struct znpb_lower_walk_ctx {
	const struct znpb_priv *priv;
	u8 hw_port;
	bool found;
	bool aborted_tunnel;
};

static int znpb_lower_dev_walk_cb(struct net_device *lower_dev,
				  struct netdev_nested_priv *nested)
{
	struct znpb_lower_walk_ctx *ctx = nested->data;

	if (znpb_is_tunnel_or_noarp_dev(lower_dev)) {
		ctx->aborted_tunnel = true;
		return 1;
	}
	if (!znpb_match_single_netdev_hw_port(ctx->priv, lower_dev,
					      &ctx->hw_port)) {
		ctx->found = true;
		return 1;
	}
	return 0;
}

static int znpb_resolve_out_hw_port(const struct znpb_priv *priv,
				    const struct net_device *out_dev,
				    u8 *out_hw_port)
{
	struct znpb_lower_walk_ctx wctx;
	struct netdev_nested_priv nested;

	if (!priv || !out_dev || !out_hw_port ||
	    znpb_is_tunnel_or_noarp_dev(out_dev))
		return -EOPNOTSUPP;
	if (!znpb_match_single_netdev_hw_port(priv, out_dev, out_hw_port))
		return 0;

	wctx.priv = priv;
	wctx.hw_port = 0U;
	wctx.found = false;
	wctx.aborted_tunnel = false;
	nested.flags = 0;
	nested.data = &wctx;
	rcu_read_lock();
	netdev_walk_all_lower_dev_rcu((struct net_device *)out_dev,
				      znpb_lower_dev_walk_cb, &nested);
	rcu_read_unlock();
	if (wctx.found && !wctx.aborted_tunnel) {
		*out_hw_port = wctx.hw_port;
		return 0;
	}
	return -EOPNOTSUPP;
}

struct znpb_ft_parsed_acts {
	u8 ip_proto;
	u8 in_port;
	u8 out_port;
	u8 in_ttl;
	u8 dec_hoplimit;
	u8 in_smac[ETH_ALEN];
	u16 sport;
	u16 dport;
	u16 vid;
	u16 cvid;
	u16 in_pppoe_sid;
	u16 new_port;
	u32 new_ip;
	bool is_snat;
	bool is_dnat;
	bool has_in_pppoe;
	bool has_in_smac;
	struct nnp_ft_l2_action_acc l2;
};

static int znpb_ft_cls_replace(struct znpb_priv *priv, u8 in_hw_port,
			       struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	const struct flow_action_entry *act;
	struct znpb_ft_parsed_acts pa;
	struct nnp_ft_nh_spec nh_spec;
	u32 eth_w[3] = { 0U, 0U, 0U };
	u16 addr_type = 0U;
	u64 active_caps;
	bool has_redirect = false, needs_nh = false, is_ipv6;
	int i, ret;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC) ||
	    !flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return -EOPNOTSUPP;

	memset(&pa, 0, sizeof(pa));
	pa.in_port = in_hw_port;
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control ctrl;

		flow_rule_match_control(rule, &ctrl);
		addr_type = ctrl.key->addr_type;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_VLAN)) {
		struct flow_match_vlan vlan;

		flow_rule_match_vlan(rule, &vlan);
		pa.vid = vlan.key->vlan_id & 0x0fffU;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CVLAN)) {
		struct flow_match_vlan cvlan;

		flow_rule_match_cvlan(rule, &cvlan);
		pa.cvid = cvlan.key->vlan_id & 0x0fffU;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
		struct flow_match_eth_addrs ethm;

		flow_rule_match_eth_addrs(rule, &ethm);
		if (!is_zero_ether_addr(ethm.mask->src) &&
		    is_valid_ether_addr(ethm.key->src)) {
			ether_addr_copy(pa.in_smac, ethm.key->src);
			pa.has_in_smac = true;
		}
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PPPOE)) {
		struct flow_match_pppoe ppp;

		flow_rule_match_pppoe(rule, &ppp);
		pa.in_pppoe_sid = ntohs(ppp.key->session_id);
		if (pa.in_pppoe_sid == 0x0000U || pa.in_pppoe_sid == 0xffffU) {
			priv->ft_state->rejected_fallback++;
			return -EINVAL;
		}
		pa.has_in_pppoe = true;
	}
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IP)) {
		struct flow_match_ip ipm;

		flow_rule_match_ip(rule, &ipm);
		if (ipm.mask->ttl != 0U)
			pa.in_ttl = ipm.key->ttl;
	}

	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_TCP && basic.key->ip_proto != IPPROTO_UDP)
		return -EOPNOTSUPP;

	flow_rule_match_ports(rule, &ports);
	pa.ip_proto = basic.key->ip_proto;
	pa.sport = ntohs(ports.key->src);
	pa.dport = ntohs(ports.key->dst);

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_REDIRECT:
			if (znpb_resolve_out_hw_port(priv, act->dev, &pa.out_port) == 0)
				has_redirect = true;
			break;
		case FLOW_ACTION_ADD:
			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP6) {
				pa.dec_hoplimit = 1U;
			} else if (act->mangle.htype != FLOW_ACT_MANGLE_HDR_TYPE_IP4) {
				priv->ft_state->rejected_fallback++;
				return -EOPNOTSUPP;
			}
			break;
		case FLOW_ACTION_VLAN_PUSH:
			/*
			 * W3-G56 (`FG-133`): In Linux `nf_flow_table`, double-tag QinQ pushes
			 * the inner C-VLAN (`0x8100`) first and the outer S-VLAN (`0x88a8`/`0x8100`)
			 * second. Preserve the 1st push as `inner_vlan_*` when a 2nd push arrives.
			 */
			if (pa.l2.vlan_push_cnt == 1U) {
				pa.l2.inner_vlan_proto = pa.l2.vlan_proto;
				pa.l2.inner_vlan_vid = pa.l2.vlan_vid;
				pa.l2.inner_vlan_prio = pa.l2.vlan_prio;
			}
			pa.l2.vlan_push_cnt++;
			pa.l2.vlan_proto = ntohs(act->vlan.proto);
			pa.l2.vlan_vid = act->vlan.vid & 0x0fffU;
			pa.l2.vlan_prio = act->vlan.prio & 0x7U;
			break;
		case FLOW_ACTION_VLAN_POP:
			pa.l2.vlan_pop_cnt++;
			break;
		case FLOW_ACTION_VLAN_MANGLE:
			pa.l2.vlan_mangle_cnt++;
			pa.l2.vlan_proto = ntohs(act->vlan.proto);
			pa.l2.vlan_vid = act->vlan.vid & 0x0fffU;
			pa.l2.vlan_prio = act->vlan.prio & 0x7U;
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			pa.l2.pppoe_push_cnt++;
			pa.l2.pppoe_sid = act->pppoe.sid;
			break;
		case FLOW_ACTION_MANGLE:
			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH) {
				u32 idx = act->mangle.offset / 4U;

				if (idx < 3U && (act->mangle.offset & 3U) == 0U) {
					eth_w[idx] = (eth_w[idx] & act->mangle.mask) |
						     (act->mangle.val & ~act->mangle.mask);
					pa.l2.rewrite_mac = 1U;
				}
			} else if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_IP4) {
				if (act->mangle.offset == offsetof(struct iphdr, saddr)) {
					pa.is_snat = true;
					pa.new_ip = ntohl((__force __be32)act->mangle.val);
				} else if (act->mangle.offset == offsetof(struct iphdr, daddr)) {
					pa.is_dnat = true;
					pa.new_ip = ntohl((__force __be32)act->mangle.val);
				}
			} else if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_TCP ||
				   act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_UDP) {
				if (act->mangle.offset == 0U) {
					if ((act->mangle.mask & 0x0000ffffU) == 0U)
						pa.new_port = ntohs((__force __be16)(act->mangle.val & 0xffffU));
					else if ((act->mangle.mask & 0xffff0000U) == 0U)
						pa.new_port = ntohs((__force __be16)(act->mangle.val >> 16U));
				} else if (act->mangle.offset == 2U) {
					pa.new_port = ntohs((__force __be16)(act->mangle.val & 0xffffU));
				}
			}
			break;
		case FLOW_ACTION_CSUM:
		case FLOW_ACTION_CT_METADATA:
			break;
		default:
			priv->ft_state->rejected_fallback++;
			return -EOPNOTSUPP;
		}
	}

	if (!has_redirect || (pa.is_snat && pa.is_dnat)) {
		priv->ft_state->rejected_fallback++;
		return -EOPNOTSUPP;
	}

	if (pa.l2.rewrite_mac) {
		u8 eth_bytes[12];

		memcpy(eth_bytes, eth_w, sizeof(eth_bytes));
		memcpy(pa.l2.dmac, eth_bytes, ETH_ALEN);
		memcpy(pa.l2.smac, eth_bytes + ETH_ALEN, ETH_ALEN);
	}

	ret = nnp_ft_compile_l2_encap_actions(&pa.l2, pa.out_port,
					      &nh_spec, &needs_nh);
	if (ret) {
		priv->ft_state->rejected_fallback++;
		return ret;
	}

	if (priv->has_pon_port && pa.out_port == priv->pon_hw_port) {
		ret = znpb_pon_resolve_offload_uplink(priv, nh_spec.outer_tci,
						      &nh_spec.pon_qid9,
						      &nh_spec.pon_gem_id);
		if (ret) {
			priv->ft_state->rejected_fallback++;
			return ret;
		}
		nh_spec.dst_hw_port = pa.out_port;
		nh_spec.pon_uplink = 1U;
		needs_nh = true;
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS &&
	    flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV4_ADDRS)) {
		is_ipv6 = false;
	} else if (addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS &&
		   flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_IPV6_ADDRS) &&
		   !pa.is_snat && !pa.is_dnat) {
		is_ipv6 = true;
		if (!pa.dec_hoplimit && pa.l2.rewrite_mac)
			pa.dec_hoplimit = 1U;
	} else {
		priv->ft_state->rejected_fallback++;
		return -EOPNOTSUPP;
	}

	mutex_lock(&priv->datapath_lock);
	active_caps = priv->nnp_rt.base_hdr.builtin_caps_mask |
		      priv->nnp_rt.active_mod_caps_mask;
	ret = nnp_ft_check_offload_caps(active_caps, is_ipv6,
					nh_spec.pppoe_push != 0U || pa.has_in_pppoe);
	if (ret) {
		mutex_unlock(&priv->datapath_lock);
		priv->ft_state->rejected_fallback++;
		return ret;
	}

	znpb_ft_refresh_sdt_bindings_locked(priv);

	if (!is_ipv6) {
		struct flow_match_ipv4_addrs v4;
		struct nnp_ft_v4_compile_in cin;

		flow_rule_match_ipv4_addrs(rule, &v4);
		memset(&cin, 0, sizeof(cin));
		cin.src_ip = ntohl(v4.key->src);
		cin.dst_ip = ntohl(v4.key->dst);
		cin.sport = pa.sport;
		cin.dport = pa.dport;
		cin.proto = pa.ip_proto;
		cin.in_ttl = pa.in_ttl;
		/*
		 * FG-138 Live Silicon Law (SG350H): `nat.nnp` normalizes
		 * `eff_ingress_vid12 = 0` for `VLAN + PPPoE` ingress frames
		 * before looking up `SDT[2]`/`SDT[3]` (the outer VLAN is
		 * matched by `pppoe.nnp` `SDT[5]`).
		 */
		cin.ingress_vid = pa.has_in_pppoe ? 0U : pa.vid;
		cin.nat_ip = pa.new_ip;
		cin.nat_port = pa.new_port ? pa.new_port :
			       (pa.is_snat ? pa.sport : pa.dport);
		cin.is_snat = pa.is_snat ? 1U : 0U;
		cin.is_dnat = pa.is_dnat ? 1U : 0U;
		cin.dst_hw_port = pa.out_port;
		cin.vlan_op = nh_spec.vlan_op;
		cin.egress_tci = nh_spec.outer_tci;
		cin.pppoe_sid = nh_spec.pppoe_sid;
		ret = nnp_ft_manager_install_v4(&priv->ft_state->mgr, f->cookie,
						pa.in_port, &cin,
						needs_nh ? &nh_spec : NULL,
						znpb_ft_hw_zcam_cb, priv);
	} else {
		struct flow_match_ipv6_addrs v6;
		struct nnp_ft_v6_compile_in cin;
		unsigned int k;

		flow_rule_match_ipv6_addrs(rule, &v6);
		memset(&cin, 0, sizeof(cin));
		for (k = 0U; k < 4U; ++k) {
			cin.sip[k] = ntohl(v6.key->src.s6_addr32[k]);
			cin.dip[k] = ntohl(v6.key->dst.s6_addr32[k]);
		}
		cin.sport = pa.sport;
		cin.dport = pa.dport;
		cin.next_hdr = pa.ip_proto;
		cin.in_hoplimit = pa.in_ttl;
		cin.dec_hoplimit = pa.dec_hoplimit;
		cin.ingress_vid = pa.has_in_pppoe ? 0U : pa.vid;
		cin.dst_hw_port = pa.out_port;
		cin.vlan_op = nh_spec.vlan_op;
		cin.egress_tci = nh_spec.outer_tci;
		cin.pppoe_sid = nh_spec.pppoe_sid;
		ret = nnp_ft_manager_install_v6(&priv->ft_state->mgr, f->cookie,
						pa.in_port, &cin,
						needs_nh ? &nh_spec : NULL,
						znpb_ft_hw_zcam_cb, priv);
	}
	if (!ret && pa.has_in_pppoe) {
		ret = nnp_ft_manager_attach_ingress_pppoe(
			&priv->ft_state->mgr, f->cookie, pa.in_port,
			pa.has_in_smac ? pa.in_smac : NULL,
			pa.in_pppoe_sid, pa.cvid ? pa.cvid : pa.vid,
			pa.out_port, znpb_ft_hw_zcam_cb, priv);
		if (ret)
			(void)nnp_ft_manager_destroy_cookie(
				&priv->ft_state->mgr, f->cookie,
				znpb_ft_hw_zcam_cb, priv);
	}
	if (ret)
		priv->ft_state->rejected_fallback++;
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

static int znpb_ft_cls_destroy(struct znpb_priv *priv, struct flow_cls_offload *f)
{
	int ret;

	mutex_lock(&priv->datapath_lock);
	znpb_ft_refresh_sdt_bindings_locked(priv);
	ret = nnp_ft_manager_destroy_cookie(&priv->ft_state->mgr, f->cookie,
					    znpb_ft_hw_zcam_cb, priv);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

static u64 znpb_ft_read_me_out_sop_total(struct znpb_priv *priv)
{
	u64 total = 0;
	u32 agclk;
	unsigned int me;

	if (!priv->pps_base)
		return 0;

	mutex_lock(&priv->np_ind_lock);
	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	for (me = 0; me < 8U; ++me) {
		void __iomem *mb = priv->pps_base + ZNPB_PPU_ME_CNT_BASE +
				   8U * me + 0x100U;
		u32 lo = readl(mb);
		u32 hi = readl(mb + 4U);

		total += ((u64)hi << 32) | lo;
	}
	znpb_pps_agclk_put(priv, agclk);
	mutex_unlock(&priv->np_ind_lock);
	return total;
}

static u64 znpb_ft_read_cpu_rx_total(const struct znpb_priv *priv)
{
	/*
	 * Both CPU-punted RX (`rx_packets_ok`) and CPU-originated TX
	 * (`tx_packets_ok`) traverse PPU ME counters on ZX279133. Subtracting
	 * both isolates genuine hardware-forwarded packets so idle SSH/ARP
	 * traffic never falsely renews idle flows in `nf_flow_table`.
	 */
	return READ_ONCE(priv->rx_packets_ok) + READ_ONCE(priv->tx_packets_ok);
}

static int znpb_ft_cls_stats(struct znpb_priv *priv, struct flow_cls_offload *f)
{
	struct znpb_ft_state *st = priv->ft_state;
	bool found = false;
	u32 i;

	mutex_lock(&priv->datapath_lock);
	st->stats_queries++;
	for (i = 0U; i < NNP_HW_ZCAM64_CELLS; ++i) {
		if (st->mgr.flow_slots[i].occupied &&
		    st->mgr.flow_slots[i].cookie == f->cookie) {
			found = true;
			break;
		}
	}
	if (!found) {
		mutex_unlock(&priv->datapath_lock);
		return -ENOENT;
	}

	/*
	 * Refresh `nf_flow_table` flow timeout while hardware NPU fastpath is
	 * actively forwarding packets without punting them to ARM CPU.
	 */
	{
		u64 me_out = znpb_ft_read_me_out_sop_total(priv);
		u64 cpu_rx = znpb_ft_read_cpu_rx_total(priv);

		if (!st->stats_primed) {
			st->last_me_out_sop = me_out;
			st->last_cpu_rx_pkts = cpu_rx;
			st->last_hw_active_jiffies = jiffies;
			st->stats_primed = true;
		} else {
			u64 d_me = (me_out >= st->last_me_out_sop) ?
				   (me_out - st->last_me_out_sop) : 0ULL;
			u64 d_cpu = (cpu_rx >= st->last_cpu_rx_pkts) ?
				    (cpu_rx - st->last_cpu_rx_pkts) : 0ULL;

			if (d_me > d_cpu + 16ULL)
				st->last_hw_active_jiffies = jiffies;
			st->last_me_out_sop = me_out;
			st->last_cpu_rx_pkts = cpu_rx;
		}
		if (time_before_eq(jiffies, st->last_hw_active_jiffies + HZ))
			flow_stats_update(&f->stats, 0, 1, 0, jiffies,
					  FLOW_ACTION_HW_STATS_DELAYED);
	}
	mutex_unlock(&priv->datapath_lock);
	return 0;
}

static int znpb_ft_block_cb(enum tc_setup_type type, void *type_data, void *cb_priv)
{
	struct net_device *dev = cb_priv;
	struct znpb_netdev_priv *np = dev ? netdev_priv(dev) : NULL;
	struct znpb_priv *priv = np ? np->core : NULL;
	struct flow_cls_offload *f = type_data;

	if (!priv || !priv->ft_state)
		return -EOPNOTSUPP;
	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	/* FG-W3-034b: Always honor late `FLOW_CLS_DESTROY` even after `ft_ctl` disable! */
	if (f->command == FLOW_CLS_DESTROY)
		return znpb_ft_cls_destroy(priv, f);
	if (!priv->hw_flow_offload_en || znpb_is_tunnel_or_noarp_dev(dev))
		return -EOPNOTSUPP;

	switch (f->command) {
	case FLOW_CLS_REPLACE:
		return znpb_ft_cls_replace(priv, np->hw_port, f);
	case FLOW_CLS_STATS:
		return znpb_ft_cls_stats(priv, f);
	default:
		return -EOPNOTSUPP;
	}
}

int znpb_ndo_setup_tc(struct net_device *dev, enum tc_setup_type type,
		      void *type_data)
{
	struct znpb_netdev_priv *np = netdev_priv(dev);
	struct znpb_priv *priv = np ? np->core : NULL;

	if (!priv || !priv->ft_state)
		return -EOPNOTSUPP;
	if (type != TC_SETUP_FT)
		return -EOPNOTSUPP;

	return flow_block_cb_setup_simple(type_data,
					  &priv->ft_state->block_cb_list,
					  znpb_ft_block_cb, dev, dev, false);
}

int znpb_flow_offload_init(struct znpb_priv *priv, bool enabled)
{
	struct znpb_ft_state *st;

	priv->hw_flow_offload_en = enabled;
	priv->ft_ctl_override = -1; /* auto-track NAT/IPv6 capability */
	st = devm_kzalloc(priv->dev, sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	INIT_LIST_HEAD(&st->block_cb_list);
	nnp_ft_manager_init(&st->mgr, 300U);
	priv->ft_state = st;
	if (priv->nnp_rt.base_loaded) {
		mutex_lock(&priv->datapath_lock);
		znpb_flow_offload_sync_caps_locked(priv, true);
		mutex_unlock(&priv->datapath_lock);
	}
	return 0;
}

void znpb_flow_offload_bump_gen4(struct znpb_priv *priv)
{
	if (!priv || !priv->ft_state)
		return;
	mutex_lock(&priv->datapath_lock);
	nnp_ft_manager_bump_aging(&priv->ft_state->mgr, 1U, true);
	(void)nnp_ft_manager_sweep_expired(&priv->ft_state->mgr,
					   znpb_ft_hw_zcam_cb, priv);
	mutex_unlock(&priv->datapath_lock);
}

void znpb_flow_offload_flush_port(struct znpb_priv *priv, u8 hw_port)
{
	if (!priv || !priv->ft_state || hw_port == 0U)
		return;
	mutex_lock(&priv->datapath_lock);
	(void)nnp_ft_manager_flush_port(&priv->ft_state->mgr, hw_port,
					znpb_ft_hw_zcam_cb, priv);
	mutex_unlock(&priv->datapath_lock);
}

/* Caller holds `priv->datapath_lock` and MUST NOT hold `priv->np_ind_lock` */
void znpb_flow_offload_sync_caps_locked(struct znpb_priv *priv,
					bool hw_already_wiped)
{
	u64 eff_caps = 0ULL;
	bool has_nat, want_en;

	if (!priv || !priv->ft_state)
		return;
	if (priv->nnp_rt.base_loaded)
		eff_caps = priv->nnp_rt.base_hdr.builtin_caps_mask |
			   priv->nnp_rt.active_mod_caps_mask;
	(void)nnp_ft_manager_sync_caps(&priv->ft_state->mgr, eff_caps,
				       hw_already_wiped,
				       znpb_ft_hw_zcam_cb, priv);
	znpb_ft_refresh_sdt_bindings_locked(priv);

	/*
	 * P2-T2.2: Auto-enable `ft_ctl` when NAT/IPv6-capable firmware (`nat.nnp`
	 * or `nat-nnp.bin`) is loaded (unless manually disabled via `ft_ctl=0`),
	 * and safely auto-disable & re-seed `SDT[0]` when NAT cap is removed.
	 */
	has_nat = (eff_caps & (NNP_CAP_IPV4_NAT |
			       NNP_CAP_IPV6_FWD)) != 0ULL;
	if (!has_nat && priv->ft_ctl_override == 1)
		priv->ft_ctl_override = -1;
	want_en = has_nat && (priv->ft_ctl_override != 0);
	if (priv->hw_flow_offload_en != want_en) {
		priv->hw_flow_offload_en = want_en;
		priv->ft_state->stats_primed = false;
		mutex_lock(&priv->np_ind_lock);
		(void)znpb_seed_sdt0_ingress(priv);
		mutex_unlock(&priv->np_ind_lock);
		dev_info(priv->dev, "nnp: ft %s caps=0x%llx\n",
			 want_en ? "on" : "off", eff_caps);
	}
}

/* Caller holds `priv->datapath_lock` */
u32 znpb_flow_offload_active_flows_locked(const struct znpb_priv *priv)
{
	if (!priv || !priv->ft_state)
		return 0U;
	return priv->ft_state->mgr.active_v4 + priv->ft_state->mgr.active_v6;
}

void znpb_flow_offload_read_telemetry(struct znpb_priv *priv,
				      struct znpb_ft_telemetry *out)
{
	const struct nnp_ft_manager *mg;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!priv || !priv->ft_state)
		return;
	mutex_lock(&priv->datapath_lock);
	mg = &priv->ft_state->mgr;
	out->active_v4 = mg->active_v4;
	out->active_v6 = mg->active_v6;
	out->active_nh = mg->active_nh;
	out->collisions = mg->collision_fallbacks;
	out->port_flushes = mg->port_flushes;
	out->cap_flushes = mg->cap_flushes;
	mutex_unlock(&priv->datapath_lock);
}

int znpb_flow_offload_set_enabled(struct znpb_priv *priv, bool enabled)
{
	int ret;

	if (!priv || !priv->ft_state)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	priv->ft_ctl_override = enabled ? 1 : 0;
	priv->hw_flow_offload_en = enabled;
	priv->ft_state->stats_primed = false;
	znpb_ft_refresh_sdt_bindings_locked(priv);
	if (!enabled)
		(void)nnp_ft_manager_sync_caps(&priv->ft_state->mgr, 0ULL, false,
					       znpb_ft_hw_zcam_cb, priv);
	mutex_lock(&priv->np_ind_lock);
	ret = znpb_seed_sdt0_ingress(priv);
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_flow_offload_set_auto(struct znpb_priv *priv)
{
	if (!priv || !priv->ft_state)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	priv->ft_ctl_override = -1;
	znpb_flow_offload_sync_caps_locked(priv, false);
	mutex_unlock(&priv->datapath_lock);
	return 0;
}

int znpb_flow_offload_update_nh_port(struct znpb_priv *priv, u16 nh_idx,
				     u8 new_dst_hw_port, u16 opt_vlan_vid)
{
	struct nnp_ft_nh_spec ns;
	int ret;

	if (!priv || !priv->ft_state)
		return -ENODEV;
	if (nh_idx == 0U || nh_idx > NNP_FT_MAX_NH_INDEX ||
	    new_dst_hw_port > 6U ||
	    (opt_vlan_vid != 0xffffU && opt_vlan_vid >= 0x0fffU))
		return -EINVAL;

	mutex_lock(&priv->datapath_lock);
	znpb_ft_refresh_sdt_bindings_locked(priv);
	if (!priv->ft_state->mgr.nh_slots[nh_idx].valid) {
		mutex_unlock(&priv->datapath_lock);
		return -ENOENT;
	}
	ns = priv->ft_state->mgr.nh_slots[nh_idx].spec;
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
	ret = nnp_ft_manager_update_nh_inplace(&priv->ft_state->mgr, nh_idx,
					       &ns, znpb_ft_hw_zcam_cb, priv);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_flow_offload_roam_redirect(struct znpb_priv *priv,
				    const u8 sta_dmac[ETH_ALEN],
				    u8 new_dst_hw_port, u16 opt_vlan_vid,
				    u32 *out_updated_nhs)
{
	uint32_t upd = 0U;
	int ret;

	if (!priv || !priv->ft_state)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	znpb_ft_refresh_sdt_bindings_locked(priv);
	ret = nnp_ft_manager_roam_redirect_dmac(&priv->ft_state->mgr, sta_dmac,
						new_dst_hw_port, opt_vlan_vid,
						znpb_ft_hw_zcam_cb, priv, &upd);
	mutex_unlock(&priv->datapath_lock);
	if (out_updated_nhs)
		*out_updated_nhs = upd;
	return ret;
}

int znpb_flow_offload_debugfs_show(struct seq_file *m, struct znpb_priv *priv)
{
	const struct nnp_ft_manager *mg;

	if (!priv || !priv->ft_state) {
		seq_puts(m, "enabled=0 state=uninitialized\n");
		return 0;
	}

	mutex_lock(&priv->datapath_lock);
	mg = &priv->ft_state->mgr;
	seq_printf(m,
		   "enabled=%u gen4=%u epoch=%u active_v4=%u active_v6=%u installed_v4=%u installed_v6=%u deleted_v4=%u deleted_v6=%u hw_wr=%u hw_del=%u hw_err=%u nh=%u nh_upd=%u ppp_sess=%u coll=%u port_flush=%u cap_flush=%u rej=%u stats=%u\n",
		   priv->hw_flow_offload_en ? 1U : 0U,
		   mg->active_gen4, mg->now_epoch16,
		   mg->active_v4, mg->active_v6,
		   mg->installed_v4, mg->installed_v6,
		   mg->deleted_v4, mg->deleted_v6,
		   mg->zcam_hw_writes, mg->zcam_hw_deletes,
		   mg->zcam_hw_errors, mg->active_nh,
		   mg->nh_inplace_updates, mg->active_pppoe_sess,
		   mg->collision_fallbacks, mg->port_flushes,
		   mg->cap_flushes, priv->ft_state->rejected_fallback,
		   priv->ft_state->stats_queries);
	mutex_unlock(&priv->datapath_lock);
	return 0;
}
