// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_wed_flow.c — P0-a Wi-Fi nf_flow_table HW-offload companion.
 *
 * Architecture (user mandate): NO change to `npu-sdk` / base `nnp_ft_*`.
 * The base shared `nnp_ft_block_cb` (bound through `nnp_wifi_flow_setup_tc`)
 * already owns the actual ZCAM/NH programming (incl. `woe_routed` out_port
 * 49..51 + `woe_wcid12`).  This module adds an *observer* flow-block callback
 * on the very same flowtable block which, per Wi-Fi flow:
 *   1. resolves `DEV_PATH_MTK_WDMA` (wdma_idx/bss/wcid/queue) of the STA,
 *   2. guarantees the NPU prerequisites the base needs (`nnp_wifi_register_vport`
 *      for the VAP netdev + authorized `nnp_wifi_sta_upsert`), so the next
 *      `nf_flow_table` REPLACE retry (<= 1 s) is accepted by the base,
 *   3. tracks every flow by cookie with wcid + AC + sched hint (future
 *      per-STA MCS/MIMO/retry quota scheduling), flushes flows of removed /
 *      de-authorized STAs via `flow_offload_teardown()`,
 *   4. exports counters (flows_added/removed/failed, hw_tx_frames, hw_rx_fwd).
 * The observer always returns -EOPNOTSUPP for REPLACE so it can never fake an
 * offload; unknown / unauthorized / hairpin flows stay on the CPU path, and
 * mgmt/EAPOL/ARP/DHCP never form forwarded flows.  No ZFP microcode is used.
 */
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/hashtable.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <net/flow_offload.h>
#include <net/netfilter/nf_conntrack_acct.h>
#include <net/pkt_cls.h>
#include <net/switchdev.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_flow_table.h>

#include "zte_nnp_woe_core.h"

#define ZTE_FLOW_HASH_BITS	10
#define ZTE_FLOW_MAX_ENTRIES	8192U

enum zte_flow_fail_reason {
	ZTE_FLOW_FAIL_NO_DEV = 0,
	ZTE_FLOW_FAIL_HAIRPIN,
	ZTE_FLOW_FAIL_NO_MAC,
	ZTE_FLOW_FAIL_NO_PATH,
	ZTE_FLOW_FAIL_STA_UNAUTH,
	ZTE_FLOW_FAIL_BAND_DOWN,
	ZTE_FLOW_FAIL_NPU_PREP,
	ZTE_FLOW_FAIL_NOMEM,
	ZTE_FLOW_FAIL_MAX,
};

static const char * const zte_flow_fail_names[ZTE_FLOW_FAIL_MAX] = {
	"no_dev", "hairpin", "no_mac", "no_path", "sta_unauth",
	"band_down", "npu_prep", "nomem",
};

struct zte_flow_sta {
	u8  mac[ETH_ALEN];
	u8  band;
	u8  bss;
	u8  valid;
	u8  authorized;
	u8  npu_synced;
	u8  is_mlo;
	u8  ap_isolation;
	u8  bridge_punt_cpu;
	u8  is_4addr;
	u8  sw_crypto;
	s8  rssi;
	u8  link_flags;
	u8  cpu_fallback;
	u8  fb_weak;
	u16 bss_vid12;
	int vap_ifindex;
};

struct zte_flow_ent {
	struct hlist_node hn;
	unsigned long cookie;
	struct flow_offload *flow;
	struct zte_nnp_flow_meta meta;
	u8 hw_confirmed;
	u64 hw_pkts;
	u64 hw_bytes;
	u64 last_used;
};

struct zte_flow_ctx {
	struct zte_nnp_woe_dev *w;
	bool active;
	bool indr_registered;
	spinlock_t lock;		/* entries + sta cache */
	DECLARE_HASHTABLE(ht, ZTE_FLOW_HASH_BITS);
	u32 n_entries;
	struct zte_flow_sta *sta;	/* [NNP_WIFI_MAX_WCID] */
	u16 sta_hi;
	struct dentry *dbg;

	u64 flows_seen;
	u64 flows_prepared;
	u64 flows_added;		/* confirmed IPS_HW_OFFLOAD by base */
	u64 flows_removed;
	u64 flows_failed;
	u64 fail[ZTE_FLOW_FAIL_MAX];
	u64 sta_flushes;
	u64 flows_cpu_ctrl;		/* V2-1: DNS/DHCP/NTP/mDNS/SIP/STUN kept on CPU */
	u64 flows_cpu_elephant;		/* V2-1: short flows (<8 pkts & <4KiB) deferred */
	u64 flows_cpu_sta_fb;		/* V2-1: weak-STA / PS / TWT kept on CPU */
	u64 sta_fb_events;		/* V2-1: transitions into dynamic HW->CPU fallback */
	u64 sta_fb_ps;			/* V2-1: fallback transitions with PS flag */
	u64 sta_fb_twt;			/* V2-1: fallback transitions with TWT flag */
	u64 sta_fb_weak;		/* V2-1: fallback transitions with WEAK_LINK flag */
	u64 sta_fb_flushes;		/* V2-1: dynamic HW->CPU fallback flushes */
	u64 hw_rx_fwd;			/* Wi-Fi ingress pkts fwd by NPU */
	u64 hw_tx_flow_pkts;		/* Wi-Fi egress pkts fwd by NPU */
	u64 obs_binds;
	u64 indr_binds;
};

static struct zte_flow_ctx g_flow;

static bool zte_flow_is_wifi(const struct net_device *dev)
{
	return dev && dev->ieee80211_ptr;
}

static struct zte_flow_ent *zte_flow_find_locked(unsigned long cookie)
{
	struct zte_flow_ent *e;

	hash_for_each_possible(g_flow.ht, e, hn, cookie)
		if (e->cookie == cookie)
			return e;
	return NULL;
}

static void zte_flow_fail(enum zte_flow_fail_reason r)
{
	spin_lock_bh(&g_flow.lock);
	g_flow.flows_failed++;
	g_flow.fail[r]++;
	spin_unlock_bh(&g_flow.lock);
}

static struct flow_offload *zte_flow_from_tuple(struct flow_offload_tuple *t)
{
	struct flow_offload_tuple_rhash *th =
		container_of(t, struct flow_offload_tuple_rhash, tuple);

	if (t->dir == FLOW_OFFLOAD_DIR_ORIGINAL)
		return container_of(th, struct flow_offload,
				    tuplehash[FLOW_OFFLOAD_DIR_ORIGINAL]);
	return container_of(th, struct flow_offload,
			    tuplehash[FLOW_OFFLOAD_DIR_REPLY]);
}

/* Resolve `DEV_PATH_MTK_WDMA` of @mac behind Wi-Fi @dev (mt76 fill_forward_path) */
static int zte_flow_resolve_wdma(const struct net_device *dev, const u8 *mac,
				 struct zte_nnp_flow_meta *m)
{
	struct net_device_path_stack *stack;
	struct net_device_path_ctx *ctx;
	int i, ret = -ENOENT;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	stack = kzalloc(sizeof(*stack), GFP_KERNEL);
	if (!ctx || !stack) {
		ret = -ENOMEM;
		goto out;
	}
	ctx->dev = dev;
	ether_addr_copy(ctx->daddr, mac);
	if (dev_fill_forward_path(ctx, stack) < 0)
		goto out;
	for (i = 0; i < stack->num_paths; i++) {
		const struct net_device_path *p = &stack->path[i];

		if (p->type != DEV_PATH_MTK_WDMA)
			continue;
		m->wdma_idx = p->mtk_wdma.wdma_idx;
		m->bss = p->mtk_wdma.bss;
		m->wcid = p->mtk_wdma.wcid;
		m->queue = p->mtk_wdma.queue;
		m->amsdu = p->mtk_wdma.amsdu;
		ret = 0;
		break;
	}
	dev_fill_forward_path_release(stack);
out:
	kfree(stack);
	kfree(ctx);
	return ret;
}

/* Make sure base prerequisites (VAP vport + authorized STA) exist; sleeps */
static int zte_flow_npu_prepare(struct net_device *wdev,
				struct zte_nnp_flow_meta *m)
{
	struct zte_nnp_woe_dev *w = g_flow.w;
	struct zte_nnp_woe_band_ctx *bc;
	struct nnp_wifi_sta_cfg cfg;
	struct zte_flow_sta s;
	bool need_sync;
	int ret;

	if (m->wcid >= NNP_WIFI_MAX_WCID)
		return -ERANGE;
	spin_lock_bh(&g_flow.lock);
	if (g_flow.sta)
		s = g_flow.sta[m->wcid];
	else
		memset(&s, 0, sizeof(s));
	spin_unlock_bh(&g_flow.lock);
	if (!s.valid || !s.authorized || !ether_addr_equal(s.mac, m->sta_mac))
		return -EPERM;
	if (s.band >= w->max_bands)
		return -ERANGE;
	bc = &w->bands[s.band];
	if (!bc->attached)
		return -ENODEV;
	m->band = s.band;
	m->hw_vport = (u8)(NNP_WIFI_VPORT_BAND0 + s.band);

	ret = nnp_wifi_register_vport(s.band, bc->chip_gen, wdev,
				      bc->rx_offload_en, NULL);
	if (ret)
		return ret;
	need_sync = !s.npu_synced;
	if (!need_sync)
		return 0;
	if (s.is_mlo)
		return -EAGAIN;	/* MLO link set owned by sta_update only */

	memset(&cfg, 0, sizeof(cfg));
	ether_addr_copy(cfg.sta_mac, s.mac);
	ether_addr_copy(cfg.mld_mac, s.mac);
	cfg.wcid12 = m->wcid;
	cfg.bss_vid12 = s.bss_vid12;
	cfg.band_idx = s.band;
	cfg.bss_idx = s.bss;
	cfg.chip_gen = bc->chip_gen;
	cfg.authorized = 1U;
	cfg.is_mlo = s.is_mlo;
	cfg.ap_isolation = s.ap_isolation;
	cfg.bridge_punt_cpu = s.bridge_punt_cpu;
	cfg.vap_ifindex = (s.vap_ifindex > 0) ? s.vap_ifindex :
			  (wdev ? wdev->ifindex : 0);
	cfg.valid_links_mask = (u8)BIT(s.band);
	cfg.link_wcids12[s.band] = m->wcid;
	ret = nnp_wifi_sta_upsert(&cfg);
	if (ret)
		return ret;
	spin_lock_bh(&g_flow.lock);
	if (g_flow.sta && ether_addr_equal(g_flow.sta[m->wcid].mac, s.mac))
		g_flow.sta[m->wcid].npu_synced = 1U;
	spin_unlock_bh(&g_flow.lock);
	return 0;
}

static bool zte_flow_is_ctrl_udp(const struct flow_rule *rule)
{
	struct flow_match_basic basic;
	struct flow_match_ports ports;
	u16 sp, dp;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC))
		return false;
	flow_rule_match_basic(rule, &basic);
	if (basic.key->ip_proto != IPPROTO_UDP)
		return false;
	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS))
		return false;
	flow_rule_match_ports(rule, &ports);
	sp = ntohs(ports.key->src);
	dp = ntohs(ports.key->dst);
	switch (sp) {
	case 53: case 67: case 68: case 123: case 1900:
	case 3478: case 5060: case 5353:
		return true;
	default:
		break;
	}
	switch (dp) {
	case 53: case 67: case 68: case 123: case 1900:
	case 3478: case 5060: case 5353:
		return true;
	default:
		return false;
	}
}

static bool zte_flow_below_elephant_gate(const struct flow_offload *flow)
{
	const struct nf_conn_acct *acct;
	const struct nf_conn_counter *cnt;
	u64 pkts, bytes;

	if (!flow || !flow->ct)
		return false;
	acct = nf_conn_acct_find(flow->ct);
	if (!acct)
		return false;
	cnt = acct->counter;
	pkts = (u64)atomic64_read(&cnt[IP_CT_DIR_ORIGINAL].packets) +
	       (u64)atomic64_read(&cnt[IP_CT_DIR_REPLY].packets);
	bytes = (u64)atomic64_read(&cnt[IP_CT_DIR_ORIGINAL].bytes) +
		(u64)atomic64_read(&cnt[IP_CT_DIR_REPLY].bytes);
	return pkts < 8ULL && bytes < 4096ULL;
}

static int zte_flow_replace(struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct flow_offload_tuple *t = (struct flow_offload_tuple *)f->cookie;
	struct flow_offload_tuple *rt;
	struct net_device *idev, *odev = NULL, *wdev;
	struct zte_nnp_flow_meta m;
	struct flow_action_entry *act;
	struct flow_offload *flow;
	struct zte_flow_ent *e;
	const u8 *mac = NULL;
	int i, ret, iif;

	if (!rule || !t)
		return -EOPNOTSUPP;
	flow_action_for_each(i, act, &rule->action)
		if (act->id == FLOW_ACTION_REDIRECT)
			odev = act->dev;
	iif = t->iifidx;
	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META)) {
		struct flow_match_meta meta;

		flow_rule_match_meta(rule, &meta);
		if (meta.mask->ingress_ifindex && meta.key->ingress_ifindex)
			iif = meta.key->ingress_ifindex;
	}
	idev = dev_get_by_index(&init_net, iif);
	if (!zte_flow_is_wifi(idev) && !zte_flow_is_wifi(odev)) {
		dev_put(idev);
		return -EOPNOTSUPP;	/* wired<->wired: not ours */
	}
	spin_lock_bh(&g_flow.lock);
	g_flow.flows_seen++;
	spin_unlock_bh(&g_flow.lock);

	if (zte_flow_is_wifi(idev) && zte_flow_is_wifi(odev)) {
		dev_put(idev);
		zte_flow_fail(ZTE_FLOW_FAIL_HAIRPIN);	/* intra-WLAN stays in SW */
		return -EOPNOTSUPP;
	}
	/* V2-1a: Latency-sensitive / control UDP stays permanently on CPU */
	if (zte_flow_is_ctrl_udp(rule)) {
		dev_put(idev);
		spin_lock_bh(&g_flow.lock);
		g_flow.flows_cpu_ctrl++;
		spin_unlock_bh(&g_flow.lock);
		nnp_wifi_flow_defer_cookie(f->cookie, -EOPNOTSUPP);
		return -EOPNOTSUPP;
	}
	flow = zte_flow_from_tuple(t);
	/* V2-1b: Elephant gate (<8 pkts & <4 KiB) defers until flow warms up */
	if (zte_flow_below_elephant_gate(flow)) {
		dev_put(idev);
		spin_lock_bh(&g_flow.lock);
		g_flow.flows_cpu_elephant++;
		spin_unlock_bh(&g_flow.lock);
		nnp_wifi_flow_defer_cookie(f->cookie, -EAGAIN);
		return -EAGAIN;
	}
	rt = &flow->tuplehash[!t->dir].tuple;
	memset(&m, 0, sizeof(m));
	m.ac = ZTE_NNP_FLOW_AC_DSCP;
	if (zte_flow_is_wifi(odev)) {
		wdev = odev;
		m.to_wifi = 1U;
		if (t->xmit_type == FLOW_OFFLOAD_XMIT_DIRECT)
			mac = t->out.h_dest;
	} else {
		wdev = idev;
		if (rt->xmit_type == FLOW_OFFLOAD_XMIT_DIRECT)
			mac = rt->out.h_dest;
	}
	if (!mac || !is_valid_ether_addr(mac)) {
		dev_put(idev);
		zte_flow_fail(ZTE_FLOW_FAIL_NO_MAC);
		return -EOPNOTSUPP;
	}
	ether_addr_copy(m.sta_mac, mac);
	ret = zte_flow_resolve_wdma(wdev, mac, &m);
	if (ret) {
		dev_put(idev);
		zte_flow_fail(ret == -ENOMEM ? ZTE_FLOW_FAIL_NOMEM :
			      ZTE_FLOW_FAIL_NO_PATH);
		return -EOPNOTSUPP;
	}
	/* V2-1c: Bidirectional weak-STA / PS / TWT CPU fallback gate */
	if (m.wcid > 0U && m.wcid < NNP_WIFI_MAX_WCID) {
		bool in_fb = false;

		spin_lock_bh(&g_flow.lock);
		if (g_flow.sta && g_flow.sta[m.wcid].cpu_fallback) {
			in_fb = true;
			g_flow.flows_cpu_sta_fb++;
		}
		spin_unlock_bh(&g_flow.lock);
		if (in_fb) {
			dev_put(idev);
			nnp_wifi_flow_defer_cookie(f->cookie, -EAGAIN);
			return -EAGAIN;
		}
	}
	ret = zte_flow_npu_prepare(wdev, &m);
	dev_put(idev);
	if (ret) {
		zte_flow_fail(ret == -EPERM ? ZTE_FLOW_FAIL_STA_UNAUTH :
			      ret == -ENODEV ? ZTE_FLOW_FAIL_BAND_DOWN :
			      ZTE_FLOW_FAIL_NPU_PREP);
		return -EOPNOTSUPP;
	}

	spin_lock_bh(&g_flow.lock);
	e = zte_flow_find_locked(f->cookie);
	if (!e && g_flow.n_entries < ZTE_FLOW_MAX_ENTRIES) {
		e = kzalloc(sizeof(*e), GFP_ATOMIC);
		if (e) {
			e->cookie = f->cookie;
			hash_add(g_flow.ht, &e->hn, f->cookie);
			g_flow.n_entries++;
		}
	}
	if (e) {
		e->flow = flow;
		e->meta = m;
		g_flow.flows_prepared++;
	} else {
		g_flow.flows_failed++;
		g_flow.fail[ZTE_FLOW_FAIL_NOMEM]++;
	}
	spin_unlock_bh(&g_flow.lock);
	/* Never claim the flow: the base `nnp_ft_block_cb` programs it */
	return -EOPNOTSUPP;
}

static void zte_flow_stats(struct flow_cls_offload *f)
{
	struct zte_flow_ent *e;

	spin_lock_bh(&g_flow.lock);
	e = zte_flow_find_locked(f->cookie);
	if (e && e->flow) {
		if (!e->hw_confirmed && e->flow->ct &&
		    test_bit(IPS_HW_OFFLOAD_BIT, &e->flow->ct->status)) {
			e->hw_confirmed = 1U;
			g_flow.flows_added++;
		}
		/* De-dup double observer binds: only account a new lastused */
		if (f->stats.pkts && f->stats.lastused != e->last_used) {
			e->last_used = f->stats.lastused;
			e->hw_pkts += f->stats.pkts;
			e->hw_bytes += f->stats.bytes;
			if (e->meta.to_wifi)
				g_flow.hw_tx_flow_pkts += f->stats.pkts;
			else
				g_flow.hw_rx_fwd += f->stats.pkts;
		}
	}
	spin_unlock_bh(&g_flow.lock);
}

static void zte_flow_destroy(struct flow_cls_offload *f)
{
	struct zte_flow_ent *e;

	spin_lock_bh(&g_flow.lock);
	e = zte_flow_find_locked(f->cookie);
	if (e) {
		if (e->hw_confirmed)
			g_flow.flows_removed++;
		hash_del(&e->hn);
		g_flow.n_entries--;
		kfree(e);
	}
	spin_unlock_bh(&g_flow.lock);
}

static int zte_flow_obs_cb(enum tc_setup_type type, void *type_data,
			   void *cb_priv)
{
	struct flow_cls_offload *f = type_data;

	(void)cb_priv;
	if (type != TC_SETUP_CLSFLOWER || !f)
		return -EOPNOTSUPP;
	switch (f->command) {
	case FLOW_CLS_REPLACE:
		if (!READ_ONCE(g_flow.active))
			return -EOPNOTSUPP;
		return zte_flow_replace(f);
	case FLOW_CLS_STATS:
		zte_flow_stats(f);
		return 0;
	case FLOW_CLS_DESTROY:
		zte_flow_destroy(f);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* Direct `ndo_setup_tc` binds hold a module ref until the block frees us */
static void zte_flow_obs_release(void *cb_priv)
{
	(void)cb_priv;
	module_put(THIS_MODULE);
}

int zte_nnp_wed_flow_obs_setup(u32 tc_type, void *type_data)
{
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;

	if (!f || ((enum tc_setup_type)tc_type != TC_SETUP_FT) ||
	    f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, zte_flow_obs_cb,
						&g_flow);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		if (!try_module_get(THIS_MODULE))
			return -ENODEV;
		block_cb = flow_block_cb_alloc(zte_flow_obs_cb, &g_flow,
					       &g_flow, zte_flow_obs_release);
		if (IS_ERR(block_cb)) {
			module_put(THIS_MODULE);
			return PTR_ERR(block_cb);
		}
		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		spin_lock_bh(&g_flow.lock);
		g_flow.obs_binds++;
		spin_unlock_bh(&g_flow.lock);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, zte_flow_obs_cb,
						&g_flow);
		if (!block_cb)
			return -ENOENT;
		if (!flow_block_cb_decref(block_cb))
			flow_block_cb_remove(block_cb, f);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int zte_flow_lower_is_wifi(struct net_device *lower,
				  struct netdev_nested_priv *priv)
{
	(void)priv;
	return zte_flow_is_wifi(lower) ? 1 : 0;
}

static bool zte_flow_indr_target(struct net_device *dev)
{
	struct netdev_nested_priv nested = { .data = NULL };
	int hit;

	if (!dev || dev->netdev_ops->ndo_setup_tc)
		return false;	/* direct path handles it */
	if (zte_flow_is_wifi(dev))
		return true;
	if (!netif_is_bridge_master(dev))
		return false;
	rcu_read_lock();
	hit = netdev_walk_all_lower_dev_rcu(dev, zte_flow_lower_is_wifi,
					    &nested);
	rcu_read_unlock();
	return hit != 0;
}

static void zte_flow_indr_release(void *cb_priv)
{
	(void)cb_priv;
}

static int zte_flow_indr_cb(struct net_device *dev, struct Qdisc *sch,
			    void *cb_priv, enum tc_setup_type type,
			    void *type_data, void *data,
			    void (*cleanup)(struct flow_block_cb *block_cb))
{
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;

	if (!zte_flow_indr_target(dev) || type != TC_SETUP_FT || !f ||
	    f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		if (flow_block_cb_lookup(f->block, zte_flow_obs_cb, &g_flow) ||
		    flow_block_cb_lookup(f->block, zte_flow_obs_cb, dev))
			return 0;	/* block already observed */
		block_cb = flow_indr_block_cb_alloc(zte_flow_obs_cb, dev,
						    &g_flow,
						    zte_flow_indr_release, f,
						    dev, sch, data, cb_priv,
						    cleanup);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);
		flow_block_cb_add(block_cb, f);
		spin_lock_bh(&g_flow.lock);
		g_flow.indr_binds++;
		spin_unlock_bh(&g_flow.lock);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, zte_flow_obs_cb, dev);
		if (!block_cb)
			return 0;
		flow_indr_block_cb_remove(block_cb, f);
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

/* Tear down (SW + HW via base DESTROY) every tracked flow matching filter */
static u32 zte_flow_teardown_locked(int band, int wcid)
{
	struct zte_flow_ent *e;
	struct hlist_node *tmp;
	unsigned int bkt;
	u32 n = 0U;

	hash_for_each_safe(g_flow.ht, bkt, tmp, e, hn) {
		if (band >= 0 && e->meta.band != (u8)band)
			continue;
		if (wcid >= 0 && e->meta.wcid != (u16)wcid)
			continue;
		if (e->flow)
			flow_offload_teardown(e->flow);
		n++;
	}
	return n;
}

void zte_nnp_wed_flow_sta_meta(const struct zte_wed_sta_meta_msg *meta)
{
	struct zte_flow_sta *s;
	bool want_fb;

	if (!meta || meta->wcid >= NNP_WIFI_MAX_WCID)
		return;
	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return;
	}
	s = &g_flow.sta[meta->wcid];
	if (!(meta->link_flags & ZTE_WED_STA_FLAG_LINK_UPDATE)) {
		s->vap_ifindex = meta->vap_ifindex;
		s->bss_vid12 = meta->bss_vid12 & 0x0fffU;
		s->ap_isolation = meta->ap_isolation ? 1U : 0U;
		s->bridge_punt_cpu = meta->bridge_punt_cpu ? 1U : 0U;
		s->is_4addr = meta->is_4addr ? 1U : 0U;
		s->sw_crypto = meta->sw_crypto ? 1U : 0U;
	}
	if ((meta->link_flags & ZTE_WED_STA_FLAG_LINK_UPDATE) ||
	    meta->rssi != 0 || meta->link_flags != 0U) {
		u8 lf = meta->link_flags & ~ZTE_WED_STA_FLAG_LINK_UPDATE;

		s->rssi = meta->rssi;
		s->link_flags = lf;
		/*
		 * Debounced CPU fallback: `mt76` sets `PS`/`TWT` only after
		 * >=1s RX-idle sleep and `WEAK_LINK` after >=2s sustained
		 * smoothed RSSI < -75 dBm (recover >= -72 dBm). Keep the
		 * -72 dBm exit hysteresis scoped to weak-link fallback so a
		 * -73..-74 dBm STA waking from brief PS is not trapped on CPU.
		 */
		if (lf & ZTE_WED_STA_FLAG_WEAK_LINK)
			s->fb_weak = 1U;
		if (lf & (ZTE_WED_STA_FLAG_PS | ZTE_WED_STA_FLAG_TWT |
			  ZTE_WED_STA_FLAG_WEAK_LINK)) {
			want_fb = true;
		} else if (s->cpu_fallback && s->fb_weak &&
			   s->rssi < -72 && s->rssi < 0) {
			want_fb = true;
		} else {
			want_fb = false;
		}
		if (want_fb && !s->cpu_fallback) {
			s->cpu_fallback = 1U;
			g_flow.sta_fb_events++;
			if (lf & ZTE_WED_STA_FLAG_PS)
				g_flow.sta_fb_ps++;
			if (lf & ZTE_WED_STA_FLAG_TWT)
				g_flow.sta_fb_twt++;
			if (lf & ZTE_WED_STA_FLAG_WEAK_LINK)
				g_flow.sta_fb_weak++;
			g_flow.sta_fb_flushes +=
				zte_flow_teardown_locked(-1, meta->wcid);
		} else if (!want_fb) {
			s->cpu_fallback = 0U;
			s->fb_weak = 0U;
		}
	}
	if (meta->wcid > g_flow.sta_hi)
		g_flow.sta_hi = meta->wcid;
	spin_unlock_bh(&g_flow.lock);
}

bool zte_nnp_wed_flow_get_sta_meta(u16 wcid, struct zte_wed_sta_meta_msg *out)
{
	const struct zte_flow_sta *s;

	if (!out || wcid >= NNP_WIFI_MAX_WCID)
		return false;
	memset(out, 0, sizeof(*out));
	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return false;
	}
	s = &g_flow.sta[wcid];
	out->wcid = wcid;
	out->bss_vid12 = s->bss_vid12;
	out->band_idx = s->band;
	out->bss_idx = s->bss;
	out->ap_isolation = s->ap_isolation;
	out->bridge_punt_cpu = s->bridge_punt_cpu;
	out->is_4addr = s->is_4addr;
	out->sw_crypto = s->sw_crypto;
	out->vap_ifindex = s->vap_ifindex;
	spin_unlock_bh(&g_flow.lock);
	return true;
}

void zte_nnp_wed_flow_sta_event(const struct mtk_wed_sta_info *info, u8 band)
{
	struct zte_flow_sta *s;
	bool gone;
	unsigned int w;

	if (!info || info->wcid >= NNP_WIFI_MAX_WCID)
		return;
	gone = info->remove || !info->authorize;
	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return;
	}
	s = &g_flow.sta[info->wcid];
	if (info->remove) {
		/*
		 * V1-2 MBB roam protection: if another STA has already reused
		 * `info->wcid`, never let a delayed `remove(STA A, wcid_old)`
		 * tear down or wipe the new occupant (`STA B`).
		 */
		if (s->valid && is_valid_ether_addr(info->addr) &&
		    !ether_addr_equal(s->mac, info->addr)) {
			spin_unlock_bh(&g_flow.lock);
			return;
		}
		if (s->valid)
			g_flow.sta_flushes +=
				zte_flow_teardown_locked(-1, info->wcid);
		memset(s, 0, sizeof(*s));
	} else {
		if (gone && s->valid)
			g_flow.sta_flushes +=
				zte_flow_teardown_locked(-1, info->wcid);
		/*
		 * V1-2 MBB roam: synchronously tear down any stale WCID entry
		 * carrying the same STA MAC so old flows never linger and
		 * later `remove(wcid_old)` cannot touch the newly roamed entry.
		 * Preserve active sibling link WCIDs belonging to the same MLO
		 * STA (`info->is_mlo`).
		 */
		for (w = 1U; w <= g_flow.sta_hi && w < NNP_WIFI_MAX_WCID; ++w) {
			struct zte_flow_sta *old = &g_flow.sta[w];
			bool is_mlo_sibling = false;

			if (w == info->wcid || !old->valid)
				continue;
			if (info->is_mlo) {
				unsigned int li;

				for (li = 0U; li < ARRAY_SIZE(info->link_wcids); ++li) {
					if ((info->valid_links & BIT(li)) &&
					    info->link_wcids[li] == (u16)w) {
						is_mlo_sibling = true;
						break;
					}
				}
			}
			if (is_mlo_sibling)
				continue;
			if (ether_addr_equal(old->mac, info->addr)) {
				g_flow.sta_flushes +=
					zte_flow_teardown_locked(-1, (int)w);
				memset(old, 0, sizeof(*old));
			}
		}
		ether_addr_copy(s->mac, info->addr);
		s->band = band;
		s->bss = info->bss_idx;
		s->is_mlo = info->is_mlo;
		s->authorized = info->authorize ? 1U : 0U;
		s->valid = 1U;
		/* sta_upsert is issued by the caller right after this */
		s->npu_synced = s->authorized;
		if (info->wcid > g_flow.sta_hi)
			g_flow.sta_hi = info->wcid;
	}
	spin_unlock_bh(&g_flow.lock);
}

void zte_nnp_wed_flow_sta_sync_failed(u16 wcid)
{
	if (wcid >= NNP_WIFI_MAX_WCID)
		return;
	spin_lock_bh(&g_flow.lock);
	if (g_flow.sta)
		g_flow.sta[wcid].npu_synced = 0U;
	spin_unlock_bh(&g_flow.lock);
}

void zte_nnp_wed_flow_band_state(u8 band, bool up)
{
	struct zte_nnp_woe_dev *w = g_flow.w;
	bool any = false;
	unsigned int b;

	if (!w)
		return;
	spin_lock_bh(&g_flow.lock);
	if (!up)
		g_flow.sta_flushes += zte_flow_teardown_locked(band, -1);
	spin_unlock_bh(&g_flow.lock);
	for (b = 0U; b < w->max_bands; ++b)
		any |= (b == band) ? up : w->bands[b].attached;
	WRITE_ONCE(g_flow.active, any);
}

int zte_nnp_wed_flow_fdb_touch(u16 wcid, const u8 mac[6],
			       struct net_device *ndev)
{
	int ret = 0;

	(void)wcid;
	if (!mac || !is_valid_ether_addr(mac))
		return -EINVAL;

	if (ndev && netif_is_bridge_port(ndev)) {
		u16 vid = 0U;

		rcu_read_lock();
		if (is_vlan_dev(ndev)) {
			vid = vlan_dev_vlan_id(ndev);
		} else {
			struct net_device *br =
				netdev_master_upper_dev_get_rcu(ndev);

			if (br && br_vlan_enabled(br)) {
				u16 pvid = 0U;

				if (br_vlan_get_pvid_rcu(ndev, &pvid) == 0 &&
				    pvid)
					vid = pvid;
			}
		}
		{
			struct switchdev_notifier_fdb_info info = {
				.addr = mac,
				.vid = vid,
				.added_by_user = false,
				.offloaded = false,
			};

			call_switchdev_notifiers(SWITCHDEV_FDB_ADD_TO_BRIDGE,
						 ndev, &info.info, NULL);
		}
		rcu_read_unlock();
	}

	ret = nnp_wifi_l2_fdb_touch(mac);
	return (ret == -ENOENT) ? 0 : ret;
}

static int zte_flow_dbg_show(struct seq_file *m, void *v)
{
	struct zte_nnp_woe_dev *w = g_flow.w;
	struct zte_flow_ent *e;
	unsigned int bkt, i, shown = 0U;

	(void)v;
	spin_lock_bh(&g_flow.lock);
	seq_printf(m, "active=%u entries=%u obs_binds=%llu indr_binds=%llu\n",
		   g_flow.active ? 1U : 0U, g_flow.n_entries,
		   g_flow.obs_binds, g_flow.indr_binds);
	seq_printf(m, "flows_seen=%llu flows_prepared=%llu flows_added=%llu flows_removed=%llu flows_failed=%llu sta_flushes=%llu\n",
		   g_flow.flows_seen, g_flow.flows_prepared, g_flow.flows_added,
		   g_flow.flows_removed, g_flow.flows_failed,
		   g_flow.sta_flushes);
	seq_printf(m, "cpu_first: ctrl=%llu elephant=%llu sta_fb=%llu fb_events=%llu (ps=%llu twt=%llu weak=%llu) fb_flushes=%llu\n",
		   g_flow.flows_cpu_ctrl, g_flow.flows_cpu_elephant,
		   g_flow.flows_cpu_sta_fb, g_flow.sta_fb_events,
		   g_flow.sta_fb_ps, g_flow.sta_fb_twt, g_flow.sta_fb_weak,
		   g_flow.sta_fb_flushes);
	seq_puts(m, "fail:");
	for (i = 0U; i < ZTE_FLOW_FAIL_MAX; ++i)
		seq_printf(m, " %s=%llu", zte_flow_fail_names[i],
			   g_flow.fail[i]);
	seq_printf(m, "\nhw_rx_fwd=%llu hw_tx_flow_pkts=%llu\n",
		   g_flow.hw_rx_fwd, g_flow.hw_tx_flow_pkts);
	for (i = 0U; w && i < w->max_bands; ++i)
		seq_printf(m, "band%u: attached=%u hw_tx_frames=%llu woe_txd_rd=%u\n",
			   i, w->bands[i].attached ? 1U : 0U,
			   w->bands[i].woe_txd_hw_frames,
			   (u32)w->bands[i].woe_txd_rd);
	if (g_flow.sta) {
		unsigned int sta_shown = 0U;

		for (i = 1U; i <= g_flow.sta_hi && i < NNP_WIFI_MAX_WCID &&
			     sta_shown < 16U; ++i) {
			const struct zte_flow_sta *s = &g_flow.sta[i];

			if (!s->valid)
				continue;
			seq_printf(m, "sta wcid=%u %pM band=%u rssi=%d lf=0x%x fb=%u\n",
				   i, s->mac, s->band, (int)s->rssi,
				   (unsigned int)s->link_flags,
				   (unsigned int)s->cpu_fallback);
			sta_shown++;
		}
	}
	hash_for_each(g_flow.ht, bkt, e, hn) {
		if (shown++ >= 32U)
			break;
		seq_printf(m, "flow %pM dir=%s band=%u vport=%u wdma=%u bss=%u wcid=%u q=%u ac=%u hw=%u pkts=%llu\n",
			   e->meta.sta_mac, e->meta.to_wifi ? "tx" : "rx",
			   e->meta.band, e->meta.hw_vport, e->meta.wdma_idx,
			   e->meta.bss, e->meta.wcid, e->meta.queue,
			   e->meta.ac, e->hw_confirmed, e->hw_pkts);
	}
	spin_unlock_bh(&g_flow.lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_flow_dbg);

int zte_nnp_wed_flow_init(struct zte_nnp_woe_dev *w)
{
	int ret;

	memset(&g_flow, 0, sizeof(g_flow));
	spin_lock_init(&g_flow.lock);
	hash_init(g_flow.ht);
	g_flow.sta = vzalloc(sizeof(*g_flow.sta) * NNP_WIFI_MAX_WCID);
	if (!g_flow.sta)
		return -ENOMEM;
	g_flow.w = w;
	if (w->debugfs_dir)
		g_flow.dbg = debugfs_create_file("flow", 0444, w->debugfs_dir,
						 NULL, &zte_flow_dbg_fops);
	ret = flow_indr_dev_register(zte_flow_indr_cb, &g_flow);
	if (ret)
		dev_warn(w->dev, "zte-nnp-wed: flow_indr register failed %d\n",
			 ret);
	else
		g_flow.indr_registered = true;
	return 0;
}

void zte_nnp_wed_flow_exit(struct zte_nnp_woe_dev *w)
{
	struct zte_flow_sta *sta;
	struct zte_flow_ent *e;
	struct hlist_node *tmp;
	unsigned int bkt;

	(void)w;
	WRITE_ONCE(g_flow.active, false);
	if (g_flow.indr_registered)
		flow_indr_dev_unregister(zte_flow_indr_cb, &g_flow,
					 zte_flow_indr_release);
	g_flow.indr_registered = false;
	spin_lock_bh(&g_flow.lock);
	(void)zte_flow_teardown_locked(-1, -1);
	hash_for_each_safe(g_flow.ht, bkt, tmp, e, hn) {
		hash_del(&e->hn);
		kfree(e);
	}
	g_flow.n_entries = 0U;
	sta = g_flow.sta;
	g_flow.sta = NULL;
	spin_unlock_bh(&g_flow.lock);
	debugfs_remove(g_flow.dbg);
	g_flow.dbg = NULL;
	vfree(sta);
	g_flow.w = NULL;
}
