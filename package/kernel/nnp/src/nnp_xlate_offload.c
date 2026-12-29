// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_xlate_offload.c — ABI 2.4 Cross-Address-Family NAT46 (`464XLAT CLAT /
 * RFC 6052 SIIT / MAP-T`) & NAT64 (`RFC 6146 /96 Prefix64`) Control-Plane,
 * IOCTL `0x10`/`0x11` Dispatcher, and `5s` `SMMU0` Dual-AF `OR` Aging Engine.
 *
 * Bypasses Linux `nf_flow_table` same-AF restriction (`FG-NAT46-18`) cleanly
 * via `/dev/nnp` IOCTLs while keeping every function strictly `< 512B`
 * AArch64 stack frame (`-Wframe-larger-than=512 -fstack-usage`).
 */
#include <linux/debugfs.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "nnp_kmod.h"
#include "nnp_xlate.h"
#include "nnp_uapi.h"
#include "nnp_ext_internal.h"

#define NNP_XLATE_SWEEP_PERIOD_MS	5000U
#define NNP_XLATE_DEFAULT_TIMEOUT_TICKS	6U /* 6 * 5s = 30s UDP / BIB keepalive floor */
#define NNP_XLATE_AGE_TRACK_SLOTS	5120U

struct nnp_xlate_offload_state {
	struct nnp_kmod_priv *vpriv;
	struct delayed_work age_work;
	bool age_armed;
	u32 sweep_period_ms;
	struct nnp_xlate_pair_spec pair_scratch;
	struct nnp_xlate46_spec s46_scratch;
	struct nnp_xlate64_spec s64_scratch;
	struct nnp_nh_spec nh_scratch;
	u32 age_seen_46[NNP_XLATE_MAX_PAIRS];
	u32 age_seen_64[NNP_XLATE_MAX_PAIRS];
	struct nnp_xlate_mgr mgr;
};

static int nnp_xlate_ddr_upsert_cb(void *ctx, uint64_t ext_cookie,
				   uint8_t sdt_no, const uint8_t *key_rw,
				   uint8_t key_bytes, const uint8_t *resp_le,
				   uint8_t row_bytes, uint32_t *out_age_idx,
				   bool *out_in_ddr)
{
	struct nnp_kmod_priv *vpriv = (struct nnp_kmod_priv *)ctx;

	return nnp_ddr_ext_upsert_locked(vpriv, ext_cookie, sdt_no, key_rw,
					 key_bytes, resp_le, row_bytes,
					 out_age_idx, out_in_ddr);
}

static int nnp_xlate_ddr_del_cb(void *ctx, uint64_t ext_cookie)
{
	struct nnp_kmod_priv *vpriv = (struct nnp_kmod_priv *)ctx;

	return nnp_ddr_ext_del_locked(vpriv, ext_cookie);
}

static void nnp_xlate_attach_ddr_ops(struct nnp_xlate_offload_state *st)
{
	st->mgr.ddr_ops.upsert = nnp_xlate_ddr_upsert_cb;
	st->mgr.ddr_ops.del = nnp_xlate_ddr_del_cb;
	st->mgr.ddr_ops.ctx = st->vpriv;
}

static void nnp_xlate_sync_pair_age_seen(struct nnp_xlate_offload_state *st,
					 u16 pair_id)
{
	struct nnp_kmod_priv *vpriv = st->vpriv;
	struct nnp_ft_state *ft = vpriv ? vpriv->v2_ft : NULL;
	const struct nnp_xlate_pair_entry *pe;
	u32 slot;

	WRITE_ONCE(vpriv->xlate_active_pairs, st->mgr.active_pairs);
	if (!pair_id || pair_id > NNP_XLATE_MAX_PAIRS)
		return;
	slot = pair_id - 1U;
	pe = &st->mgr.pairs[slot];
	if (!pe->occupied)
		return;
	if (ft && READ_ONCE(ft->ddr_enabled) && ft->age_last_gen) {
		if (pe->has_46 && pe->age_idx_46 < ft->age_depth)
			st->age_seen_46[slot] =
				READ_ONCE(ft->age_last_gen[pe->age_idx_46]);
		if (pe->has_64 && pe->age_idx_64 < ft->age_depth)
			st->age_seen_64[slot] =
				READ_ONCE(ft->age_last_gen[pe->age_idx_64]);
	}
}

static int nnp_xlate_hw_age_cb(void *ctx, uint32_t age_idx, bool *out_used)
{
	struct nnp_xlate_offload_state *st =
		(struct nnp_xlate_offload_state *)ctx;
	struct nnp_kmod_priv *vpriv = st->vpriv;
	struct nnp_ft_state *ft = vpriv ? vpriv->v2_ft : NULL;

	/*
	 * When SMMU0 Bank0 RCLR128 500ms batch sweep is active (`nnp_flow_offload.c`),
	 * hardware bits are read-cleared into `ft->age_last_gen[]`. Consume the per-pair
	 * generation counter across BOTH ZCAM (`0..5119`) and DDR (`5120..age_depth-1`).
	 */
	if (vpriv && vpriv->age_rclr128_mode != 0U && ft &&
	    READ_ONCE(ft->ddr_enabled) && ft->age_last_gen &&
	    age_idx < ft->age_depth) {
		u32 cur_gen = READ_ONCE(ft->age_last_gen[age_idx]);
		u32 *seen = NULL;
		u32 i;

		for (i = 0U; i < NNP_XLATE_MAX_PAIRS; ++i) {
			const struct nnp_xlate_pair_entry *pe = &st->mgr.pairs[i];

			if (!pe->occupied)
				continue;
			if (pe->has_46 && pe->age_idx_46 == age_idx) {
				if (!seen)
					seen = &st->age_seen_46[i];
				if (cur_gen != 0U &&
				    st->age_seen_46[i] != cur_gen) {
					seen = &st->age_seen_46[i];
					break;
				}
			}
			if (pe->has_64 && pe->age_idx_64 == age_idx) {
				if (!seen)
					seen = &st->age_seen_64[i];
				if (cur_gen != 0U &&
				    st->age_seen_64[i] != cur_gen) {
					seen = &st->age_seen_64[i];
					break;
				}
			}
		}
		if (seen) {
			*out_used = (cur_gen != 0U && cur_gen != *seen);
			*seen = cur_gen;
		} else {
			*out_used = false;
		}
		return 0;
	}

	return nnp_se_age_read_clear(&vpriv->base, age_idx, out_used);
}

static void nnp_xlate_age_work_fn(struct work_struct *work)
{
	struct nnp_xlate_offload_state *st =
		container_of(to_delayed_work(work),
			     struct nnp_xlate_offload_state, age_work);
	struct nnp_kmod_priv *vpriv = st->vpriv;
	bool rearm = false;

	if (!vpriv)
		return;

	mutex_lock(&vpriv->base.datapath_lock);
	if (st->age_armed && vpriv->v2_drv && vpriv->v2_drv->fw_loaded &&
	    vpriv->v2_drv->manifest.hdr.abi_minor >= NNP_ABI_MINOR_XLATE) {
		if (st->mgr.active_pairs > 0U) {
			u32 ka = 0U, ev = 0U;

			(void)nnp_xlate_age_sweep(vpriv->v2_drv, &st->mgr,
						     nnp_xlate_hw_age_cb,
						     st, &ka, &ev);
			WRITE_ONCE(vpriv->xlate_active_pairs,
				   st->mgr.active_pairs);
		}
		rearm = true;
	}
	mutex_unlock(&vpriv->base.datapath_lock);

	if (rearm)
		schedule_delayed_work(&st->age_work,
				      msecs_to_jiffies(st->sweep_period_ms));
}

int nnp_xlate_offload_init(struct nnp_kmod_priv *vpriv)
{
	struct nnp_xlate_offload_state *st;

	if (!vpriv)
		return -EINVAL;
	if (vpriv->xlate_offload)
		return 0;

	st = kvzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	st->vpriv = vpriv;
	st->sweep_period_ms = NNP_XLATE_SWEEP_PERIOD_MS;
	nnp_xlate_mgr_init(&st->mgr, NNP_XLATE_DEFAULT_TIMEOUT_TICKS);
	nnp_xlate_attach_ddr_ops(st);
	INIT_DELAYED_WORK(&st->age_work, nnp_xlate_age_work_fn);
	vpriv->xlate_offload = st;

	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded &&
	    vpriv->v2_drv->manifest.hdr.abi_minor >= NNP_ABI_MINOR_XLATE) {
		st->age_armed = true;
		schedule_delayed_work(&st->age_work,
				      msecs_to_jiffies(st->sweep_period_ms));
	}
	return 0;
}

void nnp_xlate_offload_exit(struct nnp_kmod_priv *vpriv)
{
	struct nnp_xlate_offload_state *st;

	if (!vpriv || !vpriv->xlate_offload)
		return;
	st = vpriv->xlate_offload;

	mutex_lock(&vpriv->base.datapath_lock);
	st->age_armed = false;
	mutex_unlock(&vpriv->base.datapath_lock);

	cancel_delayed_work_sync(&st->age_work);
	vpriv->xlate_offload = NULL;
	kvfree(st);
}

void nnp_xlate_offload_on_fw_reload(struct nnp_kmod_priv *vpriv)
{
	struct nnp_xlate_offload_state *st;
	uint32_t saved_to;
	bool want_arm = false;

	if (!vpriv || !vpriv->xlate_offload)
		return;
	st = vpriv->xlate_offload;

	/*
	 * Called under `datapath_lock` immediately after `nnp_drv_load_firmware`
	 * re-initializes `zcam_ledger`; reset software pair shadow to stay 0-drift
	 * with hardware ZCAM5120 (`FG-MC-08`).
	 */
	saved_to = st->mgr.timeout_ticks ? st->mgr.timeout_ticks :
					   NNP_XLATE_DEFAULT_TIMEOUT_TICKS;
	memset(st->age_seen_46, 0, sizeof(st->age_seen_46));
	memset(st->age_seen_64, 0, sizeof(st->age_seen_64));
	nnp_xlate_mgr_init(&st->mgr, saved_to);
	nnp_xlate_attach_ddr_ops(st);
	WRITE_ONCE(vpriv->xlate_active_pairs, 0U);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded &&
	    vpriv->v2_drv->manifest.hdr.abi_minor >= NNP_ABI_MINOR_XLATE)
		want_arm = true;

	st->age_armed = want_arm;
	if (want_arm)
		mod_delayed_work(system_percpu_wq, &st->age_work,
				 msecs_to_jiffies(st->sweep_period_ms));
}

static void nnp_xlate_uapi_to_nh(const struct nnp_xlate_nh *u,
				 struct nnp_nh_spec *nh)
{
	memset(nh, 0, sizeof(*nh));
	nh->dst_port6 = u->dst_port6;
	nh->rewrite_mac = u->rewrite_mac;
	nh->vlan_op = u->vlan_op;
	nh->pppoe_push = u->pppoe_push;
	nh->outer_tci = u->outer_tci;
	nh->inner_tci = u->inner_tci;
	nh->pppoe_sid = u->pppoe_sid;
	nh->pon_uplink = u->pon_uplink;
	nh->pon_gem_id = u->pon_gem_id;
	nh->pon_qid9 = u->pon_qid9;
	ether_addr_copy(nh->dmac, u->dmac);
	ether_addr_copy(nh->smac, u->smac);
}

static int nnp_xlate_apply_companion_nh(const struct nnp_priv *priv,
					u8 in_port6, u16 *in_vid12,
					struct nnp_nh_spec *nh)
{
	bool in_comp, out_comp;

	if (!priv->companion_port)
		return 0;
	in_comp = (in_port6 == priv->primary_hw_port);
	out_comp = (nh->dst_port6 == priv->primary_hw_port);
	if (in_comp && out_comp)
		return -EOPNOTSUPP;
	if (in_comp && in_vid12)
		*in_vid12 = 0U;
	if (out_comp) {
		if (nh->vlan_op == NNP_VLAN_OP_NONE ||
		    nh->vlan_op == NNP_VLAN_OP_POP) {
			nh->vlan_op = NNP_VLAN_OP_PUSH;
			nh->outer_tpid = 0x0703U;
			nh->outer_tci = 0U;
			nh->qinq_push = 0U;
		} else if (!nh->qinq_push &&
			   (nh->vlan_op == NNP_VLAN_OP_PUSH ||
			    nh->vlan_op == NNP_VLAN_OP_MANGLE)) {
			nh->qinq_push = 1U;
			nh->inner_tci = nh->outer_tci;
			nh->outer_tpid = 0x0703U;
			nh->outer_tci = 0U;
			nh->vlan_op = NNP_VLAN_OP_PUSH;
		} else {
			return -EOPNOTSUPP;
		}
	} else if (in_comp && nh->vlan_op == NNP_VLAN_OP_NONE) {
		nh->vlan_op = NNP_VLAN_OP_POP;
	}
	return 0;
}

static noinline int
nnp_xlate_op_dump_pairs_locked(struct nnp_xlate_offload_state *st,
			       struct nnp_xlate_flow_op_req *req,
			       struct nnp_xlate_pair_dump_rec *recs,
			       u32 cap)
{
	u32 i, cnt = 0U;

	for (i = 0U; i < NNP_XLATE_MAX_PAIRS; ++i) {
		const struct nnp_xlate_pair_entry *pe = &st->mgr.pairs[i];
		struct nnp_xlate_pair_dump_rec *d;

		if (!pe->occupied)
			continue;
		if (req->filter_sdt == 10U && !pe->has_46)
			continue;
		if (req->filter_sdt == 9U && !pe->has_64)
			continue;
		if (recs && cnt < cap) {
			d = &recs[cnt];
			d->pair_id = pe->pair_id;
			d->has_46 = pe->has_46;
			d->has_64 = pe->has_64;
			d->p96_mode2 = pe->p96_mode2;
			d->is_stateful_nat64 = pe->is_stateful_nat64;
			d->proto = pe->proto;
			d->last_age_mask = pe->last_age_mask;
			d->v4_in_port6 = pe->v4_in_port6;
			d->v6_in_port6 = pe->v6_in_port6;
			d->nh_v6_idx9 = pe->nh_v6_idx9;
			d->nh_v4_idx9 = pe->nh_v4_idx9;
			d->age_idx_46 = pe->age_idx_46;
			d->age_idx_64 = pe->age_idx_64;
			d->k_fixed16 = pe->k_fixed16;
			d->l4_delta_46 = pe->l4_delta_46;
			d->l4_delta_64 = pe->l4_delta_64;
			d->v4_sport = pe->v4_sport;
			d->v4_dport = pe->v4_dport;
			d->v6_sport = pe->v6_sport;
			d->v6_dport = pe->v6_dport;
			d->v4_sip = pe->v4_sip;
			d->v4_dip = pe->v4_dip;
			d->new_v4_sip = pe->new_v4_sip;
			d->new_v4_dip = pe->new_v4_dip;
			d->idle_ticks = pe->idle_ticks;
			d->keepalive_hits = pe->keepalive_hits;
			memcpy(d->local_v6, pe->local_v6, sizeof(d->local_v6));
			memcpy(d->prefix96, pe->prefix96, sizeof(d->prefix96));
		}
		cnt++;
	}
	req->out_count = recs ? min_t(u32, cnt, cap) : 0U;
	req->active_pairs = st->mgr.active_pairs;
	return 0;
}

long nnp_xlate_offload_flow_op_ioctl(struct nnp_kmod_priv *vpriv,
				     void __user *argp)
{
	struct nnp_xlate_offload_state *st;
	struct nnp_xlate_flow_op_req *req;
	struct nnp_xlate_pair_dump_rec *recs = NULL;
	u32 cap = 0U;
	long ret = 0;

	if (!vpriv || !vpriv->xlate_offload)
		return -ENODEV;
	st = vpriv->xlate_offload;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	if (req->op == NNP_XLATE_OP_DUMP_PAIRS &&
	    req->max_records > 0U && req->records_ptr) {
		cap = min_t(u32, req->max_records, NNP_XLATE_MAX_PAIRS);
		recs = kvcalloc(cap, sizeof(*recs), GFP_KERNEL);
		if (!recs) {
			kfree(req);
			return -ENOMEM;
		}
	}

	mutex_lock(&vpriv->base.datapath_lock);
	if (!vpriv->v2_drv || !vpriv->v2_drv->fw_loaded) {
		ret = -ENODEV;
		goto out_unlock;
	}

	switch (req->op) {
	case NNP_XLATE_OP_UPSERT_PAIR: {
		struct nnp_xlate_pair_spec *ps = &st->pair_scratch;
		u16 pid = 0U;
		u8 mode = 0U;

		memset(ps, 0, sizeof(*ps));
		ps->is_stateful_nat64 = !!(req->flags & NNP_XLATE_F_STATEFUL_NAT64);
		ps->clear_df_le1280 = !!(req->flags & NNP_XLATE_F_CLEAR_DF_LE1280);
		ps->wiretap_mirror = !!(req->flags & NNP_XLATE_F_WIRETAP_MIRROR);
		ps->proto = req->proto;
		ps->v4_in_port6 = req->v4_in_port6;
		ps->v6_in_port6 = req->v6_in_port6;
		ps->tm_qid3 = req->tm_qid3;
		ps->v4_ingress_vid12 = req->v4_ingress_vid12;
		ps->v6_ingress_vid12 = req->v6_ingress_vid12;
		ps->v4_sport = req->v4_sport;
		ps->v4_dport = req->v4_dport;
		ps->v4_xlat_port = req->v4_xlat_port;
		ps->ip_id_seed16 = req->ip_id_seed16;
		ps->v4_sip = req->v4_sip;
		ps->v4_dip = req->v4_dip;
		memcpy(ps->local_v6, req->local_v6, sizeof(ps->local_v6));
		memcpy(ps->prefix96, req->prefix96, sizeof(ps->prefix96));
		memcpy(ps->v6_sip, req->v6_orig_sip, sizeof(ps->v6_sip));
		memcpy(ps->v6_dip, req->v6_orig_dip, sizeof(ps->v6_dip));
		ps->v6_sport = req->v6_sport;
		ps->v6_dport = req->v6_dport;
		ps->v6_xlat_port = req->v6_xlat_port;
		ps->new_v4_sip = req->new_v4_sip;
		ps->new_v4_dip = req->new_v4_dip;
		nnp_xlate_uapi_to_nh(&req->nh_v6_egress, &ps->nh_v6_egress);
		nnp_xlate_uapi_to_nh(&req->nh_v4_egress, &ps->nh_v4_egress);
		ret = nnp_xlate_apply_companion_nh(&vpriv->base,
						   ps->v4_in_port6,
						   &ps->v4_ingress_vid12,
						   &ps->nh_v6_egress);
		if (!ret)
			ret = nnp_xlate_apply_companion_nh(
				&vpriv->base, ps->v6_in_port6,
				&ps->v6_ingress_vid12, &ps->nh_v4_egress);
		if (!ret)
			ret = nnp_xlate_upsert_pair(vpriv->v2_drv, &st->mgr,
						       ps, &pid, &mode);
		if (!ret)
			nnp_xlate_sync_pair_age_seen(st, pid);
		req->out_pair_id = pid;
		req->out_p96_mode2 = mode;
		req->active_pairs = st->mgr.active_pairs;
		break;
	}
	case NNP_XLATE_OP_UPSERT_46: {
		struct nnp_xlate46_spec *s46 = &st->s46_scratch;
		u16 pid = 0U;
		u8 mode = 0U;

		memset(s46, 0, sizeof(*s46));
		s46->src_ip = req->v4_sip;
		s46->dst_ip = req->v4_dip;
		s46->sport = req->v4_sport;
		s46->dport = req->v4_dport;
		s46->proto = req->proto;
		s46->tm_qid3 = req->tm_qid3;
		s46->wiretap_mirror = (req->flags & NNP_XLATE_F_WIRETAP_MIRROR) ? 1U : 0U;
		s46->ingress_vid12 = req->v4_ingress_vid12;
		s46->is_stateful_nat64 = !!(req->flags & NNP_XLATE_F_STATEFUL_NAT64);
		s46->xlat_port = req->v4_xlat_port;
		memcpy(s46->local_v6, req->local_v6, sizeof(s46->local_v6));
		memcpy(s46->prefix96, req->prefix96, sizeof(s46->prefix96));
		nnp_xlate_uapi_to_nh(&req->nh_v6_egress, &st->nh_scratch);
		ret = nnp_xlate_apply_companion_nh(&vpriv->base,
						   req->v4_in_port6,
						   &s46->ingress_vid12,
						   &st->nh_scratch);
		if (!ret)
			ret = nnp_xlate_upsert_46_only(
				vpriv->v2_drv, &st->mgr, req->v4_in_port6,
				s46, &st->nh_scratch, &pid, &mode);
		if (!ret)
			nnp_xlate_sync_pair_age_seen(st, pid);
		req->out_pair_id = pid;
		req->out_p96_mode2 = mode;
		req->active_pairs = st->mgr.active_pairs;
		break;
	}
	case NNP_XLATE_OP_UPSERT_64: {
		struct nnp_xlate64_spec *s64 = &st->s64_scratch;
		u16 pid = 0U;

		memset(s64, 0, sizeof(*s64));
		memcpy(s64->orig_sip6, req->v6_orig_sip, sizeof(s64->orig_sip6));
		memcpy(s64->orig_dip6, req->v6_orig_dip, sizeof(s64->orig_dip6));
		s64->sport = req->v6_sport;
		s64->dport = req->v6_dport;
		s64->xlat_port = req->v6_xlat_port;
		s64->new_v4_sip = req->new_v4_sip;
		s64->new_v4_dip = req->new_v4_dip;
		s64->next_hdr = req->proto;
		s64->tm_qid3 = req->tm_qid3;
		s64->wiretap_mirror = (req->flags & NNP_XLATE_F_WIRETAP_MIRROR) ? 1U : 0U;
		s64->ingress_vid12 = req->v6_ingress_vid12;
		s64->clear_df_le1280 = !!(req->flags & NNP_XLATE_F_CLEAR_DF_LE1280);
		s64->is_stateful_nat64 = !!(req->flags & NNP_XLATE_F_STATEFUL_NAT64);
		s64->ip_id_seed16 = req->ip_id_seed16;
		nnp_xlate_uapi_to_nh(&req->nh_v4_egress, &st->nh_scratch);
		ret = nnp_xlate_apply_companion_nh(&vpriv->base,
						   req->v6_in_port6,
						   &s64->ingress_vid12,
						   &st->nh_scratch);
		if (!ret)
			ret = nnp_xlate_upsert_64_only(
				vpriv->v2_drv, &st->mgr, req->v6_in_port6,
				s64, &st->nh_scratch, &pid);
		if (!ret)
			nnp_xlate_sync_pair_age_seen(st, pid);
		req->out_pair_id = pid;
		req->active_pairs = st->mgr.active_pairs;
		break;
	}
	case NNP_XLATE_OP_DEL_PAIR:
		ret = nnp_xlate_delete_pair(vpriv->v2_drv, &st->mgr,
					       req->pair_id);
		WRITE_ONCE(vpriv->xlate_active_pairs, st->mgr.active_pairs);
		req->active_pairs = st->mgr.active_pairs;
		break;
	case NNP_XLATE_OP_FLUSH_ALL:
		ret = nnp_xlate_flush_all(vpriv->v2_drv, &st->mgr);
		WRITE_ONCE(vpriv->xlate_active_pairs, st->mgr.active_pairs);
		req->active_pairs = st->mgr.active_pairs;
		break;
	case NNP_XLATE_OP_DUMP_PAIRS:
		ret = nnp_xlate_op_dump_pairs_locked(st, req, recs, cap);
		break;
	case NNP_XLATE_OP_AGE_SWEEP_NOW: {
		u32 ka = 0U, ev = 0U;

		if (req->timeout_ticks > 0U)
			st->mgr.timeout_ticks = req->timeout_ticks;
		ret = nnp_xlate_age_sweep(vpriv->v2_drv, &st->mgr,
					     nnp_xlate_hw_age_cb,
					     st, &ka, &ev);
		WRITE_ONCE(vpriv->xlate_active_pairs, st->mgr.active_pairs);
		req->out_keepalives = ka;
		req->out_evictions = ev;
		req->active_pairs = st->mgr.active_pairs;
		break;
	}
	case NNP_XLATE_OP_SET_PORT_ENABLE:
		ret = nnp_drv_set_port_xlate_enable(
			vpriv->v2_drv, req->v4_in_port6,
			!!(req->flags & NNP_XLATE_F_PORT_EN_46),
			!!(req->flags & NNP_XLATE_F_PORT_EN_64));
		break;
	default:
		ret = -EINVAL;
		break;
	}

out_unlock:
	mutex_unlock(&vpriv->base.datapath_lock);

	if (!ret && recs && req->out_count > 0U) {
		if (copy_to_user(u64_to_user_ptr(req->records_ptr), recs,
				 (size_t)req->out_count * sizeof(*recs)))
			ret = -EFAULT;
	}
	req->version = NNP_UAPI_VERSION;
	if (!ret && copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;

	kvfree(recs);
	kfree(req);
	return ret;
}

long nnp_xlate_offload_stats_ioctl(struct nnp_kmod_priv *vpriv,
				   void __user *argp)
{
	struct nnp_xlate_offload_state *st;
	struct nnp_xlate_stats_req *st_req;
	long ret = 0;

	if (!vpriv || !vpriv->xlate_offload)
		return -ENODEV;
	st = vpriv->xlate_offload;

	st_req = kzalloc(sizeof(*st_req), GFP_KERNEL);
	if (!st_req)
		return -ENOMEM;
	if (copy_from_user(st_req, argp, sizeof(*st_req))) {
		kfree(st_req);
		return -EFAULT;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st_req->version = NNP_UAPI_VERSION;
	st_req->chip_id = vpriv->base.is_zx279132 ? 0x9132U : 0x9133U;
	st_req->active_profile_is_xlate = vpriv->active_profile_is_xlate ? 1U : 0U;
	st_req->active_profile_is_mc = vpriv->active_profile_is_mc ? 1U : 0U;
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
		const struct nnp_zcam5120_ledger *lg = &vpriv->v2_drv->zcam_ledger;
		const struct nnp_ft_state *ft = vpriv->v2_ft;

		st_req->abi_minor = vpriv->v2_drv->manifest.hdr.abi_minor;
		st_req->sdt10_active = lg->sdt_active[NNP_SDT10_XLATE46_FLOW_SDT_NO] +
				       ((ft && ft->ddr_enabled) ?
					READ_ONCE(ft->ddr_sdt_active[3]) : 0U);
		st_req->sdt10_quota = (ft && ft->ddr_enabled) ?
				      ft->ddr_max_flows :
				      lg->sdt_cap[NNP_SDT10_XLATE46_FLOW_SDT_NO];
		st_req->sdt9_active = lg->sdt_active[NNP_SDT9_IPV6_NAPT66_SDT_NO] +
				      ((ft && ft->ddr_enabled) ?
				       READ_ONCE(ft->ddr_sdt_active[2]) : 0U);
		st_req->sdt9_quota = (ft && ft->ddr_enabled) ?
				     ft->ddr_max_flows :
				     lg->sdt_cap[NNP_SDT9_IPV6_NAPT66_SDT_NO];
	}
	st_req->active_pairs = st->mgr.active_pairs;
	st_req->active_46_legs = st->mgr.active_46_legs;
	st_req->active_64_legs = st->mgr.active_64_legs;
	st_req->total_pair_installs = st->mgr.total_pair_installs;
	st_req->total_pair_deletes = st->mgr.total_pair_deletes;
	st_req->rollback_on_sdt9_fail = st->mgr.rollback_on_sdt9_fail;
	st_req->age_sweeps = st->mgr.age_sweeps;
	st_req->age_keepalives = st->mgr.age_keepalives;
	st_req->aged_evictions = st->mgr.aged_evictions;
	st_req->rejected_eopnotsupp = st->mgr.rejected_eopnotsupp;
	st_req->rejected_einval = st->mgr.rejected_einval;
	st_req->timeout_ticks = st->mgr.timeout_ticks;
	st_req->sweep_period_ms = st->sweep_period_ms;
	if (st_req->drain_keepalive_bitmap)
		nnp_xlate_drain_keepalive_bitmap(&st->mgr,
						    st_req->keepalive_bitmap);
	else
		memcpy(st_req->keepalive_bitmap, st->mgr.keepalive_bitmap,
		       sizeof(st_req->keepalive_bitmap));
	mutex_unlock(&vpriv->base.datapath_lock);

	if (copy_to_user(argp, st_req, sizeof(*st_req)))
		ret = -EFAULT;
	kfree(st_req);
	return ret;
}

int nnp_xlate_offload_debugfs_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_xlate_offload_state *st;
	u32 i, printed = 0U;

	(void)v;
	if (!vpriv || !vpriv->xlate_offload) {
		seq_puts(m, "xlate_offload: uninitialized\n");
		return 0;
	}
	st = vpriv->xlate_offload;

	mutex_lock(&vpriv->base.datapath_lock);
	seq_printf(m, "abi_minor=%u profile_xlate=%u profile_mc=%u sweep_ms=%u timeout_ticks=%u\n",
		   (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) ?
		   vpriv->v2_drv->manifest.hdr.abi_minor : 0U,
		   vpriv->active_profile_is_xlate ? 1U : 0U,
		   vpriv->active_profile_is_mc ? 1U : 0U,
		   st->sweep_period_ms, st->mgr.timeout_ticks);
	seq_printf(m, "active_pairs=%u legs46=%u legs64=%u installs=%u deletes=%u rollback_sdt9=%u\n",
		   st->mgr.active_pairs, st->mgr.active_46_legs,
		   st->mgr.active_64_legs, st->mgr.total_pair_installs,
		   st->mgr.total_pair_deletes, st->mgr.rollback_on_sdt9_fail);
	seq_printf(m, "age_sweeps=%u keepalives=%u evictions=%u eopnotsupp=%u einval=%u\n",
		   st->mgr.age_sweeps, st->mgr.age_keepalives,
		   st->mgr.aged_evictions, st->mgr.rejected_eopnotsupp,
		   st->mgr.rejected_einval);

	for (i = 0U; i < NNP_XLATE_MAX_PAIRS && printed < 64U; ++i) {
		const struct nnp_xlate_pair_entry *pe = &st->mgr.pairs[i];

		if (!pe->occupied)
			continue;
		seq_printf(m, "  pair[%u]: mode=%u nat64=%u proto=%u 46=%u(age=%u,nh=%u,d46=0x%04x) 64=%u(age=%u,nh=%u,kf=0x%04x,d64=0x%04x) idle=%u ka=%u\n",
			   pe->pair_id, pe->p96_mode2, pe->is_stateful_nat64,
			   pe->proto, pe->has_46, pe->age_idx_46, pe->nh_v6_idx9,
			   pe->l4_delta_46, pe->has_64, pe->age_idx_64,
			   pe->nh_v4_idx9, pe->k_fixed16, pe->l4_delta_64,
			   pe->idle_ticks, pe->keepalive_hits);
		printed++;
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	return 0;
}
