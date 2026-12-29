// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_wed_flow.c — Direct `nf_flow_table -> NPU` Wi-Fi Control-Plane &
 * Telemetry Companion for `kmod-zte-nnp-wed` (`v5.0` Zero-Observer Architecture).
 *
 * All per-flow `TC_SETUP_FT` (`FLOW_CLS_REPLACE / STATS / DESTROY`) programming
 * and bidirectional (`in_wifi` + `out_wifi`) admission gating now execute
 * directly inside `nnp.ko`'s single deduplicated `nnp_ft_block_cb`:
 *   - Zero `zte_flow_obs_cb` / `zte_flow_indr_cb` observer block callbacks
 *   - Zero `g_flow.ht` 8,192-entry shadow flow hash table or per-flow `kzalloc`
 *   - Zero `g_wifi_defer_slots` or per-flow RCU event callbacks
 *
 * Responsibilities retained here:
 *   1. Per-WCID STA control-plane metadata cache (`g_flow.sta[]`) synchronizing
 *      `mt76` `MTK_WED_MSG_STA_META` (`vap_ifindex`, bridge VLAN/isolation,
 *      debounced `PS / TWT / WEAK_LINK`) with `nnp_wifi_sta_set_fallback()`
 *      (`< 1 ms` synchronous UL+DL NPU rule demotion -> `-ECANCELED` Gear-2).
 *   2. V1-2 Make-Before-Break roam protection: `zte_nnp_wed_flow_sta_event()`
 *      rejects delayed `remove(wcid_old)` when `wcid_old` has already been
 *      re-occupied by a new STA MAC, preventing `sta_upsert(remove)` from
 *      wiping the new occupant in `nnp_wifi_accel`.
 *   3. Bridge FDB learning touch (`zte_nnp_wed_flow_fdb_touch`) & compatible
 *      read-only `/sys/kernel/debug/zte_nnp_wed/flow` diagnostic view.
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/seq_file.h>
#include <linux/vmalloc.h>
#include <net/switchdev.h>

#include "zte_nnp_woe_core.h"

struct zte_flow_sta {
	u8  mac[ETH_ALEN];
	u8  mld_mac[ETH_ALEN];
	u8  band;
	u8  bss;
	u8  valid;
	u8  authorized;
	u8  npu_synced;
	u8  is_mlo;
	u8  valid_links_mask;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u8  drv_ap_isolation;
	u8  drv_bridge_punt_cpu;
	u8  ap_isolation;
	u8  bridge_punt_cpu;
	u8  is_4addr;
	u8  sw_crypto;
	s8  rssi;
	u8  link_flags;
	u8  cpu_fallback;
	u8  fb_weak;
	u16 drv_bss_vid12;
	u16 bss_vid12;
	int vap_ifindex;
	int eff_vap_ifindex;
};

struct zte_flow_ctx {
	struct zte_nnp_woe_dev *w;
	bool active;
	spinlock_t lock;
	struct zte_flow_sta *sta;	/* [NNP_WIFI_MAX_WCID] */
	u16 sta_hi;
	struct dentry *dbg;

	u64 sta_fb_events;
	u64 sta_fb_ps;
	u64 sta_fb_twt;
	u64 sta_fb_weak;
	u64 roam_stale_remove_drop;
};

static struct zte_flow_ctx g_flow;

void zte_nnp_wed_flow_sta_meta(const struct zte_wed_sta_meta_msg *meta)
{
	struct zte_nnp_woe_dev *w = g_flow.w;
	struct zte_flow_sta *s;
	u8 fb_flags = 0U;
	bool sync_fb = false;
	int reg_vap_ifidx = 0;
	u8 reg_band = 0U;

	if (!meta || meta->wcid == 0U || meta->wcid >= NNP_WIFI_MAX_WCID)
		return;

	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return;
	}
	s = &g_flow.sta[meta->wcid];
	if (!(meta->link_flags & ZTE_WED_STA_FLAG_LINK_UPDATE)) {
		if (meta->vap_ifindex > 0 && s->vap_ifindex != meta->vap_ifindex) {
			reg_vap_ifidx = meta->vap_ifindex;
			reg_band = s->valid ? s->band : meta->band_idx;
		}
		s->vap_ifindex = meta->vap_ifindex;
		s->drv_bss_vid12 = meta->bss_vid12 & 0x0fffU;
		s->bss_vid12 = s->drv_bss_vid12;
		s->drv_ap_isolation = meta->ap_isolation ? 1U : 0U;
		s->drv_bridge_punt_cpu = meta->bridge_punt_cpu ? 1U : 0U;
		s->ap_isolation = s->drv_ap_isolation;
		s->bridge_punt_cpu = s->drv_bridge_punt_cpu;
		s->is_4addr = meta->is_4addr ? 1U : 0U;
		s->sw_crypto = meta->sw_crypto ? 1U : 0U;
	}
	if ((meta->link_flags & ZTE_WED_STA_FLAG_LINK_UPDATE) ||
	    meta->rssi != 0 || meta->link_flags != 0U) {
		u8 lf = meta->link_flags & (u8)~ZTE_WED_STA_FLAG_LINK_UPDATE;
		bool want_fb;

		s->rssi = meta->rssi;
		s->link_flags = lf;
		s->fb_weak = !!(lf & ZTE_WED_STA_FLAG_WEAK_LINK);
		if (lf & ZTE_WED_STA_FLAG_PS)
			fb_flags |= NNP_WIFI_FB_PS;
		if (lf & ZTE_WED_STA_FLAG_TWT)
			fb_flags |= NNP_WIFI_FB_TWT;
		if (lf & ZTE_WED_STA_FLAG_WEAK_LINK)
			fb_flags |= NNP_WIFI_FB_WEAK_LINK;

		want_fb = (fb_flags != 0U);
		if (want_fb && !s->cpu_fallback) {
			s->cpu_fallback = 1U;
			g_flow.sta_fb_events++;
			if (fb_flags & NNP_WIFI_FB_PS)
				g_flow.sta_fb_ps++;
			if (fb_flags & NNP_WIFI_FB_TWT)
				g_flow.sta_fb_twt++;
			if (fb_flags & NNP_WIFI_FB_WEAK_LINK)
				g_flow.sta_fb_weak++;
			sync_fb = true;
		} else if (!want_fb && s->cpu_fallback) {
			s->cpu_fallback = 0U;
			s->fb_weak = 0U;
			sync_fb = true;
		} else if (want_fb) {
			sync_fb = true;
		}
	}
	if (meta->wcid > g_flow.sta_hi)
		g_flow.sta_hi = meta->wcid;
	spin_unlock_bh(&g_flow.lock);

	/* Audit-18: Eagerly register secondary SSID VAP ifindex into nnp_wifi_accel */
	if (reg_vap_ifidx > 0 && w && w->nnp_ops && w->nnp_ops->register_vport &&
	    reg_band < w->max_bands && READ_ONCE(w->bands[reg_band].attached)) {
		struct net_device *vndev = dev_get_by_index(&init_net,
							    reg_vap_ifidx);

		if (vndev) {
			if (vndev->reg_state <= NETREG_REGISTERED)
				(void)w->nnp_ops->register_vport(
					reg_band, w->bands[reg_band].chip_gen,
					vndev, w->bands[reg_band].rx_offload_en,
					NULL);
			dev_put(vndev);
		}
	}

	/* Audit-16: < 1 ms synchronous NPU UL+DL demotion & nf_flow_table_hw_resync */
	if (sync_fb)
		nnp_wifi_sta_set_fallback(meta->wcid, fb_flags);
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
	out->bss_vid12 = s->drv_bss_vid12;
	out->band_idx = s->band;
	out->bss_idx = s->bss;
	out->ap_isolation = s->drv_ap_isolation;
	out->bridge_punt_cpu = s->drv_bridge_punt_cpu;
	out->is_4addr = s->is_4addr;
	out->sw_crypto = s->sw_crypto;
	out->rssi = s->rssi;
	out->link_flags = s->link_flags;
	out->vap_ifindex = s->vap_ifindex;
	spin_unlock_bh(&g_flow.lock);
	return out->vap_ifindex > 0 || out->bss_vid12 != 0U ||
	       out->ap_isolation != 0U || out->bridge_punt_cpu != 0U ||
	       out->is_4addr != 0U || out->sw_crypto != 0U;
}

void zte_nnp_wed_flow_set_sta_effective(u16 wcid, u16 bss_vid12,
					u8 ap_isolation, u8 bridge_punt_cpu,
					const struct nnp_wifi_sta_cfg *cfg)
{
	struct zte_flow_sta *s;

	if (wcid == 0U || wcid >= NNP_WIFI_MAX_WCID)
		return;
	spin_lock_bh(&g_flow.lock);
	if (g_flow.sta) {
		s = &g_flow.sta[wcid];
		if (cfg && is_valid_ether_addr(cfg->sta_mac) &&
		    s->valid && !ether_addr_equal(s->mac, cfg->sta_mac)) {
			spin_unlock_bh(&g_flow.lock);
			return;
		}
		s->bss_vid12 = bss_vid12 & 0x0fffU;
		s->ap_isolation = ap_isolation ? 1U : 0U;
		s->bridge_punt_cpu = bridge_punt_cpu ? 1U : 0U;
		if (cfg) {
			s->eff_vap_ifindex = cfg->vap_ifindex;
			ether_addr_copy(s->mld_mac, cfg->mld_mac);
			s->valid_links_mask = cfg->valid_links_mask;
			memcpy(s->link_wcids12, cfg->link_wcids12,
			       sizeof(s->link_wcids12));
		} else if (s->vap_ifindex > 0) {
			s->eff_vap_ifindex = s->vap_ifindex;
		}
	}
	spin_unlock_bh(&g_flow.lock);
}

u16 zte_nnp_wed_flow_sta_hi(void)
{
	u16 hi;

	spin_lock_bh(&g_flow.lock);
	hi = g_flow.sta_hi;
	spin_unlock_bh(&g_flow.lock);
	return hi;
}

bool zte_nnp_wed_flow_get_resync_snap(u16 wcid, u8 band_idx,
				      struct zte_wed_sta_resync_snap *out)
{
	const struct zte_flow_sta *s;

	if (!out || wcid == 0U || wcid >= NNP_WIFI_MAX_WCID)
		return false;
	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return false;
	}
	s = &g_flow.sta[wcid];
	if (!s->valid || !s->authorized || s->band != band_idx) {
		spin_unlock_bh(&g_flow.lock);
		return false;
	}
	memset(out, 0, sizeof(*out));
	ether_addr_copy(out->mac, s->mac);
	ether_addr_copy(out->mld_mac, s->mld_mac);
	out->band_idx = s->band;
	out->bss_idx = s->bss;
	out->authorized = s->authorized;
	out->is_mlo = s->is_mlo;
	out->valid_links_mask = s->valid_links_mask;
	memcpy(out->link_wcids12, s->link_wcids12, sizeof(out->link_wcids12));
	out->eff_ap_isolation = s->ap_isolation;
	out->eff_bridge_punt_cpu = s->bridge_punt_cpu;
	out->eff_vid12 = s->bss_vid12;
	out->eff_vap_ifindex = s->eff_vap_ifindex;
	out->drv_meta.wcid = wcid;
	out->drv_meta.bss_vid12 = s->drv_bss_vid12;
	out->drv_meta.band_idx = s->band;
	out->drv_meta.bss_idx = s->bss;
	out->drv_meta.ap_isolation = s->drv_ap_isolation;
	out->drv_meta.bridge_punt_cpu = s->drv_bridge_punt_cpu;
	out->drv_meta.is_4addr = s->is_4addr;
	out->drv_meta.sw_crypto = s->sw_crypto;
	out->drv_meta.vap_ifindex = s->vap_ifindex;
	spin_unlock_bh(&g_flow.lock);
	return true;
}

/*
 * Returns false ONLY when a delayed `info->remove` targets a WCID slot already
 * re-occupied by a different STA MAC (`Audit-17` V1-2 MBB roam guard), telling
 * `zte_nnp_wed_sta_update()` NOT to forward a stale `sta_upsert(remove)`.
 */
bool zte_nnp_wed_flow_sta_event(const struct mtk_wed_sta_info *info, u8 band)
{
	struct zte_flow_sta *s;
	unsigned int w;

	if (!info || info->wcid == 0U || info->wcid >= NNP_WIFI_MAX_WCID)
		return false;

	spin_lock_bh(&g_flow.lock);
	if (!g_flow.sta) {
		spin_unlock_bh(&g_flow.lock);
		return true;
	}
	s = &g_flow.sta[info->wcid];
	if (info->remove) {
		if (s->valid && is_valid_ether_addr(info->addr) &&
		    !ether_addr_equal(s->mac, info->addr)) {
			g_flow.roam_stale_remove_drop++;
			spin_unlock_bh(&g_flow.lock);
			return false;
		}
		memset(s, 0, sizeof(*s));
	} else {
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
			if (ether_addr_equal(old->mac, info->addr))
				memset(old, 0, sizeof(*old));
		}
		ether_addr_copy(s->mac, info->addr);
		s->band = band;
		s->bss = info->bss_idx;
		s->is_mlo = info->is_mlo;
		s->authorized = info->authorize ? 1U : 0U;
		s->valid = 1U;
		s->npu_synced = s->authorized;
		if (info->wcid > g_flow.sta_hi)
			g_flow.sta_hi = info->wcid;
	}
	spin_unlock_bh(&g_flow.lock);
	return true;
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
	struct nnp_wifi_flow_telemetry tel = {};
	unsigned int i, sta_shown = 0U;

	(void)v;
	nnp_wifi_get_flow_telemetry(&tel);

	spin_lock_bh(&g_flow.lock);
	seq_printf(m, "mode=direct_nf_flow_table active=%u ul_hw_flows=%u dl_hw_flows=%u\n",
		   g_flow.active ? 1U : 0U,
		   tel.active_ul_flows, tel.active_dl_flows);
	seq_printf(m, "gate: ctrl_udp=%llu defer_eagain=%llu reject_eopnotsupp=%llu roam_stale_rm_drop=%llu\n",
		   tel.gate_ctrl_udp_cnt, tel.gate_eagain_cnt,
		   tel.gate_eopnotsupp_cnt, g_flow.roam_stale_remove_drop);
	seq_printf(m, "ps_fallback: events=%llu (ps=%llu twt=%llu weak=%llu) nnp_demote_events=%llu demoted_flows=%llu\n",
		   g_flow.sta_fb_events, g_flow.sta_fb_ps,
		   g_flow.sta_fb_twt, g_flow.sta_fb_weak,
		   tel.ps_demote_events, tel.ps_demote_flows);
	for (i = 0U; w && i < w->max_bands; ++i)
		seq_printf(m, "band%u: attached=%u hw_tx_frames=%llu woe_txd_rd=%u\n",
			   i, w->bands[i].attached ? 1U : 0U,
			   w->bands[i].woe_txd_hw_frames,
			   (u32)w->bands[i].woe_txd_rd);
	if (g_flow.sta) {
		for (i = 1U; i <= g_flow.sta_hi && i < NNP_WIFI_MAX_WCID &&
			     sta_shown < 32U; ++i) {
			const struct zte_flow_sta *s = &g_flow.sta[i];

			if (!s->valid)
				continue;
			seq_printf(m, "sta wcid=%u %pM band=%u auth=%u rssi=%d lf=0x%x fb=%u iso=%u bpunt=%u vid=%u\n",
				   i, s->mac, s->band, (unsigned int)s->authorized,
				   (int)s->rssi, (unsigned int)s->link_flags,
				   (unsigned int)s->cpu_fallback,
				   (unsigned int)s->ap_isolation,
				   (unsigned int)s->bridge_punt_cpu,
				   (unsigned int)s->bss_vid12);
			sta_shown++;
		}
	}
	spin_unlock_bh(&g_flow.lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_flow_dbg);

int zte_nnp_wed_flow_init(struct zte_nnp_woe_dev *w)
{
	memset(&g_flow, 0, sizeof(g_flow));
	spin_lock_init(&g_flow.lock);
	g_flow.sta = vzalloc(sizeof(*g_flow.sta) * NNP_WIFI_MAX_WCID);
	if (!g_flow.sta)
		return -ENOMEM;
	g_flow.w = w;
	if (w->debugfs_dir)
		g_flow.dbg = debugfs_create_file("flow", 0444, w->debugfs_dir,
						 NULL, &zte_flow_dbg_fops);
	return 0;
}

void zte_nnp_wed_flow_exit(struct zte_nnp_woe_dev *w)
{
	struct zte_flow_sta *sta;

	(void)w;
	WRITE_ONCE(g_flow.active, false);
	spin_lock_bh(&g_flow.lock);
	sta = g_flow.sta;
	g_flow.sta = NULL;
	g_flow.sta_hi = 0U;
	spin_unlock_bh(&g_flow.lock);
	debugfs_remove(g_flow.dbg);
	g_flow.dbg = NULL;
	vfree(sta);
}
