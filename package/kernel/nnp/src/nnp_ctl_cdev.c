// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_ctl_cdev.c — Unified NNP Control Plane (`/dev/nnp`),
 * DebugFS Views (`/sys/kernel/debug/nnp/`), and Level-2 External
 * WOE / USB Offload Exports (`nnp_ext_api.h`).
 *
 * Strictly adheres to `< 512B` AArch64 stack frames via heap allocation for all
 * structs > 128B, and zero dependency on removed OEM control-plane layers.
 */
#include <linux/compat.h>
#include <linux/debugfs.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/fs.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/poll.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <net/net_namespace.h>
#include <net/netfilter/nf_flow_table.h>

#include "nnp_kmod.h"
#include "nnp_pon_hw.h"
#include "nnp_base_hw_abi.h"
#include "nnp_ext_api.h"
#include "nnp_uapi.h"
#include "nnp_ext_internal.h"

#define NNP_CTL_CLIENT_PLCR_BASE	1U
#define NNP_CTL_WOE_MAX_VPORTS		16U
#define NNP_CTL_WOE_MAX_STAS		64U
#define NNP_CTL_USB_MAX_DEVS		8U
#define NNP_CTL_FTTR_MAX_TRACK		64U
#define NNP_CTL_DEFAULT_BURST_BYTES	65536U

/* Layout parity guards between UAPI SQM records and kernel nf_flow_table_sqm */
static_assert(sizeof(struct zte_npu_sqm_wl_entry) == sizeof(struct nf_sqm_wl_rec),
	      "sqm wl_entry layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_app_hit) == sizeof(struct nf_sqm_app_hit_rec),
	      "sqm app_hit layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_flow_cap_entry) == sizeof(struct nf_sqm_flow_cap_rec),
	      "sqm flow_cap layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_client_entry) == sizeof(struct nf_sqm_client_rec),
	      "sqm client layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_port_entry) == sizeof(struct nf_sqm_port_rec),
	      "sqm port layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_qstat) == sizeof(struct nf_sqm_qstat_rec),
	      "sqm qstat layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_mac_app) == sizeof(struct nf_sqm_mac_app_rec),
	      "sqm mac_app layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_mac_rec) == sizeof(struct nf_sqm_mac_rec),
	      "sqm mac_rec layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_mac_rule_rec) == sizeof(struct nf_sqm_mac_rule_rec),
	      "sqm mac_rule layout mismatch");
static_assert(sizeof(struct zte_npu_sqm_audit_rec) == sizeof(struct nf_sqm_audit_rec),
	      "sqm audit_rec layout mismatch");
static_assert(sizeof(struct zte_npu_tun_op_req) == 608U,
	      "zte_npu_tun_op_req must stay 608 bytes");
static_assert(sizeof(struct nnp_info) == 44U,
	      "nnp_info binary UAPI must remain 44 bytes");
static_assert(sizeof(struct zte_npu_flows_req) == 32U,
	      "zte_npu_flows_req binary UAPI must remain 32 bytes");
static_assert(sizeof(struct zte_npu_flow_record) == 40U,
	      "zte_npu_flow_record binary UAPI must remain 40 bytes");

struct nnp_ctl_file_ctx {
	u64 audit_seen_seq;
};

struct nnp_woe_vport_entry {
	bool active;
	struct net_device *dev;
	u8 bss_idx;
	u8 band_idx;
	u8 hw_vport;
	char ifname[IFNAMSIZ];
};

struct nnp_woe_sta_entry {
	bool active;
	u8 mac[ETH_ALEN];
	u16 wcid;
	u8 bss_idx;
	u8 band_idx;
	u8 hw_vport;
	u8 ba_mask8;
	u16 dl_plcr_idx;
};

struct nnp_usb_dev_entry {
	bool active;
	struct net_device *dev;
	char ifname[IFNAMSIZ];
};

struct nnp_fttr_track_entry {
	bool active;
	u8 mac[ETH_ALEN];
	u16 vid;
	u16 gem;
	u16 onu_id;
	unsigned long updated_jiffies;
};

struct nnp_ctl_state {
	struct nnp_kmod_priv *vpriv;
	struct miscdevice miscdev;
	bool misc_registered;

	/* Client PLCR table */
	struct zte_npu_client_entry clients[NNP_MAX_CLIENTS];
	bool client_used[NNP_MAX_CLIENTS];

	/* QoS shapers / scheds / flags */
	u32 qos_flags;
	u32 shaper_count;
	u32 sched_count;
	struct zte_npu_qos_shaper_entry shapers[ZTE_NPU_QOS_MAX_SHAPERS];
	struct zte_npu_qos_sched_entry scheds[ZTE_NPU_QOS_MAX_SCHEDS];

	/* WAN port mask & interface list */
	u32 wan_count;
	u32 wan_enable;
	u64 wan_mask;
	char wan_ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
	bool wan_dl_pipe_enabled;
	u64 wan_dl_pipe_mask;

	/* TUN_OP / SDT 16 state */
	bool tun_enabled;
	bool tun_active;
	bool tun_dport_armed;
	u32 tun_dport_count;
	u32 tun_direct_entries;

	/* FTTR local mirror for debugfs & roam */
	struct nnp_fttr_track_entry fttr_nodes[NNP_CTL_FTTR_MAX_TRACK];

	/* Level-2 optional WOE / USB registrations */
	const struct zte_npu_woe_ops *woe_ops;
	bool woe_enabled;
	struct nnp_woe_vport_entry woe_vports[NNP_CTL_WOE_MAX_VPORTS];
	struct nnp_woe_sta_entry woe_stas[NNP_CTL_WOE_MAX_STAS];

	const struct zte_npu_usb_ops *usb_ops;
	struct nnp_usb_dev_entry usb_devs[NNP_CTL_USB_MAX_DEVS];
};

static DEFINE_MUTEX(g_nnp_ctl_lock);
static struct nnp_ctl_state *g_nnp_ctl;

struct nnp_client_plcr_shadow {
	u8 mac[ETH_ALEN];
	u16 ul_meter;
	u16 dl_meter;
	bool active;
};

static DEFINE_SPINLOCK(g_nnp_client_plcr_lock);
static struct nnp_client_plcr_shadow g_nnp_client_plcr[NNP_MAX_CLIENTS];

u16 nnp_ctl_lookup_client_plcr(const struct nnp_kmod_priv *vpriv,
			       const u8 *src_mac, const u8 *dst_mac)
{
	unsigned long flags;
	u16 meter = 0U;
	u32 i;

	(void)vpriv;
	if (!src_mac && !dst_mac)
		return 0U;

	spin_lock_irqsave(&g_nnp_client_plcr_lock, flags);
	for (i = 0U; i < NNP_MAX_CLIENTS; ++i) {
		const struct nnp_client_plcr_shadow *e = &g_nnp_client_plcr[i];

		if (!e->active)
			continue;
		if (src_mac && e->ul_meter && ether_addr_equal(e->mac, src_mac)) {
			meter = e->ul_meter;
			break;
		}
		if (dst_mac && e->dl_meter && ether_addr_equal(e->mac, dst_mac)) {
			meter = e->dl_meter;
			break;
		}
	}
	spin_unlock_irqrestore(&g_nnp_client_plcr_lock, flags);
	return meter;
}

static u64 nnp_ctl_seeded_port_bmap(const struct nnp_driver *drv)
{
	u64 bmap = 0ULL;
	u32 p, limit;

	if (!drv || !drv->fw_loaded)
		return 0ULL;
	limit = min_t(u32, drv->manifest.hdr.sdt0_eram_depth,
		      NNP_SDT0_MAX_PORTS);
	for (p = 0U; p < limit; ++p) {
		if (drv->sdt0_mgr.seeded[p])
			bmap |= BIT_ULL(p);
	}
	if (!bmap)
		bmap = GENMASK_ULL(min_t(u32, 6U, limit ? limit - 1U : 0U), 1U);
	return bmap;
}

static bool nnp_match_phys_ifname(const struct nnp_priv *priv,
				  const char *ifname, u8 *out_hw_port)
{
	u32 i;

	if (!ifname || !ifname[0])
		return false;
	if (priv->primary_ndev && !strcmp(priv->primary_ndev->name, ifname)) {
		*out_hw_port = priv->primary_hw_port;
		return true;
	}
	if (priv->companion_port && priv->companion_lan_ndev &&
	    !strcmp(priv->companion_lan_ndev->name, ifname)) {
		*out_hw_port = priv->primary_hw_port;
		return true;
	}
	if (priv->pon_ndev && !strcmp(priv->pon_ndev->name, ifname)) {
		*out_hw_port = priv->pon_hw_port;
		return true;
	}
	for (i = 0U; i < priv->ge_port_count && i < NNP_MAX_GE_PORTS; ++i) {
		if (priv->ge_ports[i].ndev &&
		    !strcmp(priv->ge_ports[i].ndev->name, ifname)) {
			*out_hw_port = priv->ge_ports[i].hw_port;
			return true;
		}
	}
	if (!strcmp(ifname, "pon")) {
		*out_hw_port = priv->pon_hw_port ? priv->pon_hw_port : 6U;
		return true;
	}
	return false;
}

static bool nnp_resolve_ifname_to_hw_port(const struct nnp_kmod_priv *vpriv,
					  const char *ifname, u8 *out_hw_port)
{
	const struct nnp_priv *priv = &vpriv->base;
	struct net_device *ndev, *lower;
	struct list_head *iter;
	const char *dot;
	bool found = false;

	if (!ifname || !ifname[0] || !out_hw_port)
		return false;

	if (nnp_match_phys_ifname(priv, ifname, out_hw_port))
		return true;

	/* Strip VLAN suffix (e.g. lan1.45 -> lan1) for any WAN/LAN port */
	dot = strchr(ifname, '.');
	if (dot && dot > ifname && (size_t)(dot - ifname) < IFNAMSIZ) {
		char base[IFNAMSIZ];
		size_t n = (size_t)(dot - ifname);

		memcpy(base, ifname, n);
		base[n] = '\0';
		if (nnp_match_phys_ifname(priv, base, out_hw_port))
			return true;
	}

	/* Walk lower netdevices (VLAN / bridge / PPPoE / macvlan) */
	ndev = dev_get_by_name(&init_net, ifname);
	if (!ndev)
		return false;

	if (is_vlan_dev(ndev)) {
		struct net_device *real = vlan_dev_real_dev(ndev);

		if (real && nnp_match_phys_ifname(priv, real->name, out_hw_port))
			found = true;
	}
	if (!found) {
		rcu_read_lock();
		netdev_for_each_lower_dev(ndev, lower, iter) {
			if (nnp_match_phys_ifname(priv, lower->name, out_hw_port)) {
				found = true;
				break;
			}
			if (is_vlan_dev(lower)) {
				struct net_device *real = vlan_dev_real_dev(lower);

				if (real && nnp_match_phys_ifname(priv, real->name,
								  out_hw_port)) {
					found = true;
					break;
				}
			}
		}
		rcu_read_unlock();
	}
	dev_put(ndev);
	return found;
}

static u32 nnp_bps_to_kbps_ceil(u64 bytes_per_sec)
{
	u64 kbps;

	if (!bytes_per_sec)
		return 0U;
	/* UAPI upload_bps/download_bps are bytes/sec (125 B/s = 1 kbps). */
	kbps = div_u64(bytes_per_sec * 8ULL + 999ULL, 1000ULL);
	if (kbps > 10000000ULL)
		kbps = 10000000ULL;
	return (u32)kbps;
}

static u32 nnp_default_plcr_burst(u32 kbps)
{
	u64 bytes = (u64)kbps * 20ULL; /* ~160 ms burst for unpaced LAN TCP TSO */

	return (u32)clamp_t(u64, bytes, 262144ULL, 2097152ULL);
}

/* Caller holds g_nnp_ctl_lock AND priv->datapath_lock */
static int nnp_ctl_sync_sqm_feat_locked(struct nnp_ctl_state *ctl)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	bool need_sqm;
	u32 i;
	u64 bmap;

	if (!vpriv->v2_drv || !vpriv->v2_drv->fw_loaded ||
	    !(vpriv->v2_drv->manifest.hdr.supported_feature_mask &
	      NNP_FEAT_SQM))
		return 0;

	need_sqm = !!(ctl->qos_flags & ZTE_NPU_QOS_F_SQM_ENABLED) ||
		   ctl->wan_dl_pipe_enabled;
	for (i = 0U; !need_sqm && i < NNP_MAX_CLIENTS; ++i) {
		if (ctl->client_used[i] &&
		    (ctl->clients[i].upload_bps > 0ULL ||
		     ctl->clients[i].download_bps > 0ULL))
			need_sqm = true;
	}
	bmap = nnp_ctl_seeded_port_bmap(vpriv->v2_drv);
	if (!bmap)
		return 0;
	return nnp_drv_set_feature_ports(vpriv->v2_drv, bmap,
					    NNP_FEAT_SQM, need_sqm);
}

/* =========================================================================
 * IOCTL 0x01 / 0x02: GET_CLIENTS / SET_CLIENT
 * ========================================================================= */
static long nnp_ctl_get_clients(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct zte_npu_clients_resp *resp;
	u32 i, cnt = 0U;
	long ret = 0;

	resp = kzalloc(sizeof(*resp), GFP_KERNEL);
	if (!resp)
		return -ENOMEM;

	mutex_lock(&g_nnp_ctl_lock);
	resp->version = NNP_UAPI_VERSION;
	resp->capacity = NNP_MAX_CLIENTS;
	resp->experimental_enabled =
		(ctl->qos_flags & ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED) ? 1U : 0U;
	for (i = 0U; i < NNP_MAX_CLIENTS; ++i) {
		if (ctl->client_used[i])
			resp->entries[cnt++] = ctl->clients[i];
	}
	resp->count = cnt;
	mutex_unlock(&g_nnp_ctl_lock);

	if (copy_to_user(argp, resp, sizeof(*resp)))
		ret = -EFAULT;
	kfree(resp);
	return ret;
}

static long nnp_ctl_set_client(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct zte_npu_client_req req;
	int slot = -1, empty = -1;
	u32 i, ul_kbps, dl_kbps, burst;
	int hw_err = 0;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	if (is_zero_ether_addr(req.mac))
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	for (i = 0U; i < NNP_MAX_CLIENTS; ++i) {
		if (ctl->client_used[i] &&
		    ether_addr_equal(ctl->clients[i].mac, req.mac)) {
			slot = (int)i;
			break;
		}
		if (!ctl->client_used[i] && empty < 0)
			empty = (int)i;
	}

	/* Clearing a client when both upload & download rates are 0 */
	if (req.upload_bps == 0ULL && req.download_bps == 0ULL) {
		if (slot >= 0) {
			unsigned long sflags;
			u16 ul_meter = (u16)(NNP_CTL_CLIENT_PLCR_BASE + (u32)slot * 2U);
			u16 dl_meter = (u16)(ul_meter + 1U);

			ctl->client_used[slot] = false;
			memset(&ctl->clients[slot], 0, sizeof(ctl->clients[slot]));

			spin_lock_irqsave(&g_nnp_client_plcr_lock, sflags);
			memset(&g_nnp_client_plcr[slot], 0,
			       sizeof(g_nnp_client_plcr[slot]));
			spin_unlock_irqrestore(&g_nnp_client_plcr_lock, sflags);

			mutex_lock(&priv->datapath_lock);
			if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
				(void)nnp_drv_plcr_meter_set(
					vpriv->v2_drv, ul_meter, 0U, 0U, 0U, 0U);
				(void)nnp_drv_plcr_meter_set(
					vpriv->v2_drv, dl_meter, 0U, 0U, 0U, 0U);
				(void)nnp_ctl_sync_sqm_feat_locked(ctl);
				nnp_flow_offload_flush_all_locked(vpriv);
			}
			mutex_unlock(&priv->datapath_lock);
		}
		mutex_unlock(&g_nnp_ctl_lock);
		return 0;
	}

	if (slot < 0)
		slot = empty;
	if (slot < 0) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENOSPC;
	}

	ul_kbps = nnp_bps_to_kbps_ceil(req.upload_bps);
	dl_kbps = nnp_bps_to_kbps_ceil(req.download_bps);
	burst = req.burst_bytes ? req.burst_bytes :
		nnp_default_plcr_burst(max(ul_kbps, dl_kbps));

	{
		unsigned long sflags;
		u16 ul_meter = (u16)(NNP_CTL_CLIENT_PLCR_BASE + (u32)slot * 2U);
		u16 dl_meter = (u16)(ul_meter + 1U);
		u32 ul_burst = req.burst_bytes ? req.burst_bytes :
			       nnp_default_plcr_burst(ul_kbps);
		u32 dl_burst = req.burst_bytes ? req.burst_bytes :
			       nnp_default_plcr_burst(dl_kbps);

		ctl->client_used[slot] = true;
		ether_addr_copy(ctl->clients[slot].mac, req.mac);
		ctl->clients[slot].slot = (u8)slot;
		ctl->clients[slot].burst_bytes = burst;
		ctl->clients[slot].upload_bps = req.upload_bps;
		ctl->clients[slot].download_bps = req.download_bps;

		mutex_lock(&priv->datapath_lock);
		if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
			hw_err = nnp_drv_plcr_meter_set(
				vpriv->v2_drv, ul_meter,
				ul_kbps, ul_kbps ? ul_burst : 0U,
				ul_kbps, ul_kbps ? ul_burst : 0U);
			if (!hw_err)
				hw_err = nnp_drv_plcr_meter_set(
					vpriv->v2_drv, dl_meter,
					dl_kbps, dl_kbps ? dl_burst : 0U,
					dl_kbps, dl_kbps ? dl_burst : 0U);
		} else {
			hw_err = -ENODEV;
		}

		spin_lock_irqsave(&g_nnp_client_plcr_lock, sflags);
		ether_addr_copy(g_nnp_client_plcr[slot].mac, req.mac);
		g_nnp_client_plcr[slot].ul_meter = (!hw_err && ul_kbps) ? ul_meter : 0U;
		g_nnp_client_plcr[slot].dl_meter = (!hw_err && dl_kbps) ? dl_meter : 0U;
		g_nnp_client_plcr[slot].active = (hw_err == 0);
		spin_unlock_irqrestore(&g_nnp_client_plcr_lock, sflags);

		if (!hw_err && vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
			(void)nnp_ctl_sync_sqm_feat_locked(ctl);
			nnp_flow_offload_flush_all_locked(vpriv);
		}
		mutex_unlock(&priv->datapath_lock);
	}

	ctl->clients[slot].programmed = (hw_err == 0) ? 1U : 0U;
	ctl->clients[slot].error = hw_err;
	mutex_unlock(&g_nnp_ctl_lock);

	return 0;
}

/* =========================================================================
 * IOCTL 0x03: DUMP_FLOWS
 * ========================================================================= */
/*
 * CP-M5-01: Exact bijection from hardware `SDT 2` `rw16` (`[0]=proto,
 * [2..3]=vid_le, [4..5]=dport_le, [6..7]=sport_le, [8..11]=dip_le,
 * [12..15]=sip_le`) to UAPI `zte_npu_flow_record.key[16]` (`[0..1]=vid_le,
 * [3..4]=dport_le, [5..6]=sport_le, [7..10]=dip_le, [11..14]=sip_le,
 * [15]=proto`) expected by `ops_flow.c` and `sqm_ctl_conn.c`.
 */
static inline void nnp_ctl_rw16_to_uapi_key(const u8 rw16[16], u8 out[16])
{
	out[0] = rw16[2];
	out[1] = rw16[3];
	out[2] = 0U;
	memcpy(out + 3, rw16 + 4, 12U);
	out[15] = rw16[0];
}

static u32 nnp_ctl_ipv6_crc32(u32 crc, const u8 *data, size_t len)
{
	while (len--) {
		int bit;

		crc ^= (u32)(*data++) << 24;
		for (bit = 0; bit < 8; ++bit)
			crc = (crc & 0x80000000U) ? ((crc << 1) ^ 0x04c11db7U) :
						    (crc << 1);
	}
	return crc;
}

static noinline void
nnp_ctl_zcam_rec_to_uapi_key(const struct nnp_flow_record *fr, u8 out[16])
{
	memset(out, 0, 16U);
	if (fr->owner_sdt_no == NNP_SDT2_IPV4_FLOW_SDT_NO &&
	    fr->key_bytes == 16U) {
		nnp_ctl_rw16_to_uapi_key(fr->key_rw, out);
		return;
	}
	if (fr->owner_sdt_no == NNP_SDT3_IPV6_EXACT_FLOW_SDT_NO &&
	    fr->key_bytes == 40U) {
		u8 src6_be[16], dst6_be[16];
		u32 dip_crc, sip_crc;
		unsigned int k;

		out[0] = fr->key_rw[2];
		out[1] = fr->key_rw[3];
		out[3] = fr->key_rw[4];
		out[4] = fr->key_rw[5];
		out[5] = fr->key_rw[6];
		out[6] = fr->key_rw[7];
		out[15] = fr->key_rw[0];
		for (k = 0U; k < 4U; ++k) {
			const u8 *sw = &fr->key_rw[(9U - k) * 4U];
			const u8 *dw = &fr->key_rw[(5U - k) * 4U];

			src6_be[4U * k + 0U] = sw[3];
			src6_be[4U * k + 1U] = sw[2];
			src6_be[4U * k + 2U] = sw[1];
			src6_be[4U * k + 3U] = sw[0];
			dst6_be[4U * k + 0U] = dw[3];
			dst6_be[4U * k + 1U] = dw[2];
			dst6_be[4U * k + 2U] = dw[1];
			dst6_be[4U * k + 3U] = dw[0];
		}
		dip_crc = nnp_ctl_ipv6_crc32(0U, dst6_be, 16U);
		dip_crc = nnp_ctl_ipv6_crc32(dip_crc, src6_be, 16U);
		sip_crc = nnp_ctl_ipv6_crc32(0U, src6_be, 16U);
		sip_crc = nnp_ctl_ipv6_crc32(sip_crc, dst6_be, 16U);
		put_unaligned_le32(dip_crc, out + 7);
		put_unaligned_le32(sip_crc, out + 11);
		return;
	}
	if (fr->key_bytes >= 8U) {
		out[0] = fr->key_rw[2];
		out[1] = fr->key_rw[3];
		out[3] = fr->key_rw[4];
		out[4] = fr->key_rw[5];
		out[5] = fr->key_rw[6];
		out[6] = fr->key_rw[7];
		out[15] = fr->key_rw[0];
		if (fr->key_bytes >= 16U)
			memcpy(out + 7, fr->key_rw + 8, 8U);
	} else {
		memcpy(out, fr->key_rw,
		       min_t(size_t, 16U, (size_t)fr->key_bytes));
	}
}

#ifdef CONFIG_NF_FLOW_TABLE_CLIENT_STATS
static void nnp_ctl_fill_priv_stat(struct nnp_priv *priv,
				   const struct nnp_flow_stat_bind *b,
				   struct zte_npu_flow_record *dst,
				   u32 *flags)
{
	u64 fp = 0ULL, fb = 0ULL, live_dp = 0ULL, live_db = 0ULL;

	dst->queue = b->egress_queue;
	if (b->policer_id != 0U) {
		*flags |= ZTE_NPU_FLOW_F_POLICE_SET;
		dst->meter_bucket = b->policer_id;
	}
	if (nnp_se_fast_stat_read(priv, b->stat_id, &fp, &fb) == 0 &&
	    fp >= b->last_pkts && fb >= b->last_bytes) {
		u16 fbytes = b->group ? b->group->key.frame_bytes :
					b->frame_bytes;

		live_dp = fp - b->last_pkts;
		live_db = fb - b->last_bytes;
		if (live_dp && fbytes) {
			u64 ovh = live_dp * (u64)fbytes;

			live_db = (live_db > ovh) ? (live_db - ovh) : 0ULL;
		}
	}
	dst->packets = b->total_pkts + live_dp;
	dst->bytes = b->total_bytes + live_db;
}
#endif

static long nnp_ctl_dump_flows(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct zte_npu_flows_req req;
	struct zte_npu_flow_record *recs = NULL;
	u32 max_recs, start_cursor, active_ord = 0U;
	u32 out_cnt = 0U, total_zcam = 0U, total_ddr = 0U, i;
	u8 resp32[32];
	u64 wan_mask;
	long ret = 0;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	start_cursor = req.reserved;
	max_recs = min_t(u32, req.max_records, NNP_MAX_FLOWS_BATCH);
	if (max_recs > 0U && req.records_ptr) {
		recs = kvcalloc(max_recs, sizeof(*recs), GFP_KERNEL);
		if (!recs)
			return -ENOMEM;
	}

	mutex_lock(&g_nnp_ctl_lock);
	wan_mask = ctl->wan_mask;
	mutex_unlock(&g_nnp_ctl_lock);

	/*
	 * Lock ordering (`CP-M3-01`): `datapath_lock -> down_write(&topology_rwsem)`
	 * pauses 4-core striped DDR fast-path insertions/deletions/Cuckoo moves
	 * cleanly in sleepable context while `nnp_se_fast_stat_read` runs.
	 */
	mutex_lock(&priv->datapath_lock);
	if (vpriv->v2_ft)
		down_write(&vpriv->v2_ft->topology_rwsem);

	if (vpriv->v2_ft && vpriv->v2_ft->ddr_enabled) {
		struct nnp_ft_state *st = vpriv->v2_ft;
		u32 hw = READ_ONCE(st->ddr_high_water);

		total_ddr = READ_ONCE(st->ddr_active);
		for (i = 0U; i < hw; ++i) {
			u32 cid = i >> NNP_DDR_CHUNK_SHIFT;
			const struct nnp_ddr_flow_entry *chunk =
				(cid < NNP_DDR_MAX_CHUNKS) ?
				READ_ONCE(st->ddr_chunks[cid]) : NULL;
			const struct nnp_ddr_flow_entry *e =
				chunk ? &chunk[i & (NNP_DDR_CHUNK_SIZE - 1U)] : NULL;
			struct zte_npu_flow_record *dst;
			bool in_zcam;
			u32 ord, flags = 0U;
			u16 hw_plcr = 0U;
			u8 way;

			if (!e || !(READ_ONCE(e->flags8) & NNP_DDR_F_OCCUPIED))
				continue;
			in_zcam = (e->flags8 & NNP_DDR_F_IN_ZCAM) != 0U;
			if (in_zcam)
				total_zcam++;
			ord = active_ord++;
			if (!recs || ord < start_cursor || out_cnt >= max_recs)
				continue;

			dst = &recs[out_cnt++];
			{
				u8 sdt_no = e->sdt_no ? e->sdt_no :
					    NNP_SDT2_IPV4_FLOW_SDT_NO;
				u8 kb = nnp_ddr_sdt_key_bytes(sdt_no);
				u8 rb = nnp_ddr_sdt_row_bytes(sdt_no);
				u8 key_tmp[NNP_DDR_MAX_KEY_BYTES];

				if (in_zcam) {
					if (sdt_no == NNP_SDT2_IPV4_FLOW_SDT_NO &&
					    st->zcam_victim_keys &&
					    e->ddr_bucket16 < st->zcam_victim_cap)
						nnp_ctl_rw16_to_uapi_key(
							st->zcam_victim_keys[e->ddr_bucket16],
							dst->key);
				} else {
					way = (u8)((e->flags8 >> NNP_DDR_F_WAY_SHIFT) &
						   NNP_DDR_F_WAY_MASK);
					if (kb > 0U && rb > 0U &&
					    nnp_se_ddr_unpack_entry(
						    vpriv, sdt_no, way,
						    e->ddr_bucket16, key_tmp,
						    kb, resp32, rb, NULL) == 0) {
						if (sdt_no == NNP_SDT2_IPV4_FLOW_SDT_NO ||
						    sdt_no == NNP_SDT10_XLATE46_FLOW_SDT_NO)
							nnp_ctl_rw16_to_uapi_key(
								key_tmp, dst->key);
						if (sdt_no == NNP_SDT2_IPV4_FLOW_SDT_NO)
							hw_plcr = (u16)((get_unaligned_le32(
										 resp32 + 28) >>
									 18) & 0x0fffU);
						else if (sdt_no == NNP_SDT3_IPV6_EXACT_FLOW_SDT_NO)
							hw_plcr = (u16)((get_unaligned_le32(
										 resp32 + 12) >>
									 18) & 0x0fffU);
					}
					flags |= ZTE_NPU_FLOW_F_IN_DDR;
				}
			}
			if ((e->out_port < 64U &&
			     (wan_mask & BIT_ULL(e->out_port))) ||
			    (priv->has_pon_port &&
			     e->out_port == priv->pon_hw_port))
				flags |= ZTE_NPU_FLOW_F_UPSTREAM;
			else
				flags |= ZTE_NPU_FLOW_F_LAN_ROUTED;
			dst->queue = 4U;
			if (hw_plcr != 0U) {
				flags |= ZTE_NPU_FLOW_F_POLICE_SET;
				dst->meter_bucket = hw_plcr;
			} else if (e->plcr_slot8 < NNP_FLOW_PLCR_COUNT) {
				flags |= ZTE_NPU_FLOW_F_POLICE_SET;
				dst->meter_bucket =
					(u16)(NNP_FLOW_PLCR_BASE + e->plcr_slot8);
			}
#ifdef CONFIG_NF_FLOW_TABLE_CLIENT_STATS
			if (e->stat_id16 < NNP_SE_FAST_STAT_DEPTH) {
				flags |= ZTE_NPU_FLOW_F_HAS_STAT;
				if ((e->flags8 & NNP_DDR_F_STAT_PRIV) &&
				    st->priv_binds &&
				    st->priv_binds[e->stat_id16].active)
					nnp_ctl_fill_priv_stat(
						priv,
						&st->priv_binds[e->stat_id16],
						dst, &flags);
				else
					flags |= ZTE_NPU_FLOW_F_STAT_SHARED;
			}
#endif
			dst->flags = flags;
		}
	}
	if (vpriv->v2_ft && vpriv->v2_drv) {
		struct nnp_ft_state *st = vpriv->v2_ft;
		const struct nnp_zcam5120_ledger *lg = &vpriv->v2_drv->zcam_ledger;

		for (i = 0U; i < ARRAY_SIZE(st->tnl_4in6_flows); ++i) {
			struct zte_npu_flow_record *dst;
			u8 out_p = 0U;
			u32 ord, flags = 0U;

			if (!st->tnl_4in6_flows[i].active)
				continue;
			total_zcam++;
			ord = active_ord++;
			if (!recs || ord < start_cursor || out_cnt >= max_recs)
				continue;

			dst = &recs[out_cnt++];
			put_unaligned_le16(st->tnl_4in6_flows[i].ingress_vid12,
					   dst->key + 0);
			dst->key[2] = 0U;
			put_unaligned_le16(st->tnl_4in6_flows[i].dport,
					   dst->key + 3);
			put_unaligned_le16(st->tnl_4in6_flows[i].sport,
					   dst->key + 5);
			put_unaligned_le32(st->tnl_4in6_flows[i].dip,
					   dst->key + 7);
			put_unaligned_le32(st->tnl_4in6_flows[i].sip,
					   dst->key + 11);
			dst->key[15] = st->tnl_4in6_flows[i].proto;
			if (st->tnl_4in6_flows[i].nh_idx9 > 0U &&
			    st->tnl_4in6_flows[i].nh_idx9 <= NNP_MAX_NH_INDEX &&
			    lg->nh_slots[st->tnl_4in6_flows[i].nh_idx9].valid)
				out_p = lg->nh_slots[st->tnl_4in6_flows[i].nh_idx9].spec.dst_port6;
			if ((out_p < 64U && (wan_mask & BIT_ULL(out_p))) ||
			    (priv->has_pon_port && out_p == priv->pon_hw_port))
				flags |= ZTE_NPU_FLOW_F_UPSTREAM;
			else
				flags |= ZTE_NPU_FLOW_F_LAN_ROUTED;
			dst->queue = 4U;
			if (st->tnl_4in6_flows[i].plcr_slot8 < NNP_FLOW_PLCR_COUNT) {
				flags |= ZTE_NPU_FLOW_F_POLICE_SET;
				dst->meter_bucket =
					(u16)(NNP_FLOW_PLCR_BASE +
					      st->tnl_4in6_flows[i].plcr_slot8);
			}
#ifdef CONFIG_NF_FLOW_TABLE_CLIENT_STATS
			if (st->tnl_4in6_flows[i].stat_id16 < NNP_SE_FAST_STAT_DEPTH) {
				u16 sid = st->tnl_4in6_flows[i].stat_id16;

				flags |= ZTE_NPU_FLOW_F_HAS_STAT;
				if (st->tnl_4in6_flows[i].stat_priv &&
				    st->priv_binds && st->priv_binds[sid].active)
					nnp_ctl_fill_priv_stat(
						priv, &st->priv_binds[sid],
						dst, &flags);
				else
					flags |= ZTE_NPU_FLOW_F_STAT_SHARED;
			}
#endif
			dst->flags = flags;
		}
	}
	if (vpriv->v2_drv) {
		const struct nnp_zcam5120_ledger *lg = &vpriv->v2_drv->zcam_ledger;
		struct nnp_ft_state *st = vpriv->v2_ft;

		for (i = 0U; i < NNP_MAX_FLOW_TRACK; ++i) {
			const struct nnp_flow_record *fr = &lg->flows[i];
			struct zte_npu_flow_record *dst;
			u32 ord, flags = 0U;

			if (!fr->occupied)
				continue;
			total_zcam++;
			ord = active_ord++;
			if (!recs || ord < start_cursor || out_cnt >= max_recs)
				continue;

			dst = &recs[out_cnt++];
			nnp_ctl_zcam_rec_to_uapi_key(fr, dst->key);
			if ((fr->out_port < 64U &&
			     (wan_mask & BIT_ULL(fr->out_port))) ||
			    (priv->has_pon_port &&
			     fr->out_port == priv->pon_hw_port))
				flags |= ZTE_NPU_FLOW_F_UPSTREAM;
			else
				flags |= ZTE_NPU_FLOW_F_LAN_ROUTED;

			dst->queue = 4U;
			if (st && st->zcam_plcr_slot[i] < NNP_FLOW_PLCR_COUNT) {
				flags |= ZTE_NPU_FLOW_F_POLICE_SET;
				dst->meter_bucket =
					(u16)(NNP_FLOW_PLCR_BASE +
					      st->zcam_plcr_slot[i]);
			}
#ifdef CONFIG_NF_FLOW_TABLE_CLIENT_STATS
			if (st && st->zcam_stat_id[i] < NNP_SE_FAST_STAT_DEPTH) {
				u16 sid = st->zcam_stat_id[i];

				flags |= ZTE_NPU_FLOW_F_HAS_STAT;
				if (st->zcam_stat_priv[i] && st->priv_binds &&
				    st->priv_binds[sid].active) {
					const struct nnp_flow_stat_bind *b =
						&st->priv_binds[sid];
					u8 vid0 = dst->key[0], vid1 = dst->key[1];

					memcpy(dst->key, b->tuple_key,
					       sizeof(dst->key));
					dst->key[0] = vid0;
					dst->key[1] = vid1;
					nnp_ctl_fill_priv_stat(priv, b, dst,
							       &flags);
				} else {
					flags |= ZTE_NPU_FLOW_F_STAT_SHARED;
				}
			}
#endif
			dst->flags = flags;
		}
	}
	if (vpriv->v2_ft)
		up_write(&vpriv->v2_ft->topology_rwsem);
	mutex_unlock(&priv->datapath_lock);

	if (recs && out_cnt > 0U) {
		if (copy_to_user(u64_to_user_ptr(req.records_ptr), recs,
				 (size_t)out_cnt * sizeof(*recs))) {
			ret = -EFAULT;
			goto out_free;
		}
	}

	req.version = NNP_UAPI_VERSION;
	req.count = out_cnt;
	req.total_zcam = total_zcam;
	req.total_ddr = total_ddr;
	/* Cursor pagination in `req.reserved` (`0` = end of dump) */
	req.reserved = (recs && max_recs > 0U &&
			active_ord > start_cursor + out_cnt) ?
		       (start_cursor + out_cnt) : 0U;
	if (copy_to_user(argp, &req, sizeof(req)))
		ret = -EFAULT;

out_free:
	kvfree(recs);
	return ret;
}

/* =========================================================================
 * IOCTL 0x04 / 0x05 / 0x0d: QoS STATUS / QOS_OP / TELEMETRY
 * ========================================================================= */
static long nnp_ctl_get_qos_status(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct zte_npu_qos_status *st;
	long ret = 0;

	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	mutex_lock(&g_nnp_ctl_lock);
	st->version = NNP_UAPI_VERSION;
	st->flags = ctl->qos_flags;
	st->seddr_mb = 0U;
	st->plcr_buckets = vpriv->v2_drv ? vpriv->v2_drv->plcr_meters_configured : 0U;
	st->shaper_count = ctl->shaper_count;
	st->sched_count = ctl->sched_count;
	memcpy(st->shapers, ctl->shapers, sizeof(st->shapers));
	memcpy(st->scheds, ctl->scheds, sizeof(st->scheds));
	mutex_unlock(&g_nnp_ctl_lock);

	if (copy_to_user(argp, st, sizeof(*st)))
		ret = -EFAULT;
	kfree(st);
	return ret;
}

static long nnp_ctl_qos_op(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct zte_npu_qos_op_req *req;
	u8 hw_port = 0U;
	bool port_ok;
	u32 i;
	int ret = 0;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}
	req->ifname[sizeof(req->ifname) - 1U] = '\0';
	port_ok = nnp_resolve_ifname_to_hw_port(vpriv, req->ifname, &hw_port);

	mutex_lock(&g_nnp_ctl_lock);
	switch (req->op) {
	case ZTE_NPU_QOS_OP_SET_SHAPER: {
		struct zte_npu_qos_shaper_entry *se = NULL;
		int hw_rc = 0;

		for (i = 0U; i < ctl->shaper_count; ++i) {
			if (!strcmp(ctl->shapers[i].ifname, req->ifname) &&
			    ctl->shapers[i].queue == req->queue) {
				se = &ctl->shapers[i];
				break;
			}
		}
		if (!se) {
			if (ctl->shaper_count >= ZTE_NPU_QOS_MAX_SHAPERS) {
				ret = -ENOSPC;
				break;
			}
			se = &ctl->shapers[ctl->shaper_count++];
			memset(se, 0, sizeof(*se));
		}

		mutex_lock(&priv->datapath_lock);
		if (port_ok && hw_port >= NNP_TM_UNI_HW_PORT_MIN &&
		    hw_port <= NNP_TM_UNI_HW_PORT_MAX) {
			if (req->queue == 0xffU)
				hw_rc = nnp_tm_configure_port_shaper_locked(
					priv, hw_port, req->rate_kbps);
			else if (req->queue < 8U)
				hw_rc = nnp_tm_configure_queue_shaper_locked(
					priv, hw_port, req->queue, req->rate_kbps, 0U);
		}
		mutex_unlock(&priv->datapath_lock);

		strscpy(se->ifname, req->ifname, sizeof(se->ifname));
		se->port = hw_port;
		se->queue = req->queue;
		se->applied = (port_ok && hw_rc == 0) ? 1U : 0U;
		se->rate_kbps = req->rate_kbps;
		se->nominal_kbps = req->rate_kbps;
		se->cap_raw = req->cap_raw;
		ret = hw_rc;
		break;
	}
	case ZTE_NPU_QOS_OP_CLEAR_SHAPER:
		for (i = 0U; i < ctl->shaper_count; ++i) {
			if (!strcmp(ctl->shapers[i].ifname, req->ifname) &&
			    (req->queue == 0xffU || ctl->shapers[i].queue == req->queue)) {
				if (i + 1U < ctl->shaper_count)
					memmove(&ctl->shapers[i], &ctl->shapers[i + 1U],
						(ctl->shaper_count - i - 1U) *
						sizeof(ctl->shapers[0]));
				ctl->shaper_count--;
				memset(&ctl->shapers[ctl->shaper_count], 0,
				       sizeof(ctl->shapers[0]));
				break;
			}
		}
		mutex_lock(&priv->datapath_lock);
		if (port_ok && hw_port >= NNP_TM_UNI_HW_PORT_MIN &&
		    hw_port <= NNP_TM_UNI_HW_PORT_MAX) {
			if (req->queue == 0xffU)
				(void)nnp_tm_configure_port_shaper_locked(
					priv, hw_port, 0U);
			else if (req->queue < 8U)
				(void)nnp_tm_configure_queue_shaper_locked(
					priv, hw_port, req->queue, 0U, 0U);
		}
		mutex_unlock(&priv->datapath_lock);
		break;
	case ZTE_NPU_QOS_OP_SET_SCHED: {
		struct zte_npu_qos_sched_entry *sc = NULL;
		u8 sp_mask = 0U;
		int hw_rc = 0;

		for (i = 0U; i < ctl->sched_count; ++i) {
			if (!strcmp(ctl->scheds[i].ifname, req->ifname)) {
				sc = &ctl->scheds[i];
				break;
			}
		}
		if (!sc) {
			if (ctl->sched_count >= ZTE_NPU_QOS_MAX_SCHEDS) {
				ret = -ENOSPC;
				break;
			}
			sc = &ctl->scheds[ctl->sched_count++];
			memset(sc, 0, sizeof(*sc));
		}

		if (req->strict_queue < 8U)
			sp_mask = (u8)GENMASK(7, req->strict_queue);

		mutex_lock(&priv->datapath_lock);
		if (port_ok && hw_port >= NNP_TM_UNI_HW_PORT_MIN &&
		    hw_port <= NNP_TM_UNI_HW_PORT_MAX) {
			u32 ssch_port = (u32)(hw_port - 1U);

			hw_rc = nnp_tm_set_ssch_mode_locked(priv, hw_port,
							     sp_mask);
			for (i = 0U; !hw_rc && i < 8U; ++i) {
				if (req->weights[i] > 0U)
					hw_rc = nnp_tm_configure_queue_shaper_locked(
						priv, hw_port, (u8)i,
						priv->ssch_queue_rate_kbps[ssch_port * 8U + i],
						(u16)min_t(u32, req->weights[i], 0xffffU));
			}
		}
		mutex_unlock(&priv->datapath_lock);

		strscpy(sc->ifname, req->ifname, sizeof(sc->ifname));
		sc->port = hw_port;
		sc->strict_queue = req->strict_queue;
		sc->applied = (port_ok && hw_rc == 0) ? 1U : 0U;
		memcpy(sc->weights, req->weights, sizeof(sc->weights));
		ret = hw_rc;
		break;
	}
	case ZTE_NPU_QOS_OP_CLEAR_SCHED:
		for (i = 0U; i < ctl->sched_count; ++i) {
			if (!strcmp(ctl->scheds[i].ifname, req->ifname)) {
				if (i + 1U < ctl->sched_count)
					memmove(&ctl->scheds[i], &ctl->scheds[i + 1U],
						(ctl->sched_count - i - 1U) *
						sizeof(ctl->scheds[0]));
				ctl->sched_count--;
				memset(&ctl->scheds[ctl->sched_count], 0,
				       sizeof(ctl->scheds[0]));
				break;
			}
		}
		if (port_ok && hw_port >= NNP_TM_UNI_HW_PORT_MIN &&
		    hw_port <= NNP_TM_UNI_HW_PORT_MAX) {
			u32 ssch_port = (u32)(hw_port - 1U);

			mutex_lock(&priv->datapath_lock);
			(void)nnp_tm_set_ssch_mode_locked(priv, hw_port, 0U);
			for (i = 0U; i < 8U; ++i)
				(void)nnp_tm_configure_queue_shaper_locked(
					priv, hw_port, (u8)i,
					priv->ssch_queue_rate_kbps[ssch_port * 8U + i],
					0x1000U);
			mutex_unlock(&priv->datapath_lock);
		}
		break;
	case ZTE_NPU_QOS_OP_SET_FLAGS: {
		u32 mask = req->flags_mask & ZTE_NPU_QOS_F_ALL_MASK;
		u32 new_flags = (ctl->qos_flags & ~mask) | (req->flags_val & mask);

		ctl->qos_flags = new_flags;
		if (mask & ZTE_NPU_QOS_F_SQM_ENABLED) {
			mutex_lock(&priv->datapath_lock);
			ret = nnp_ctl_sync_sqm_feat_locked(ctl);
			mutex_unlock(&priv->datapath_lock);
		}
		break;
	}
	case ZTE_NPU_QOS_OP_WAN_DL_PIPE_SET: {
		u64 wan_bmap = 0ULL;
		u32 pir_kbps = req->rate_kbps;
		u32 cir_kbps = req->cir_kbps ? req->cir_kbps : pir_kbps;
		u32 burst = nnp_default_plcr_burst(pir_kbps);
		bool en = (pir_kbps > 0U) &&
			  ((req->pipe_flags == 0U) ||
			   !!(req->pipe_flags & ZTE_NPU_QOS_PIPE_F_ENABLE));
		bool ecn = !!(req->pipe_flags & ZTE_NPU_QOS_PIPE_F_ECN);

		if (port_ok && hw_port < 64U)
			wan_bmap = BIT_ULL(hw_port);
		else if (ctl->wan_mask)
			wan_bmap = ctl->wan_mask;
		else if (priv->primary_ndev && priv->primary_hw_port < 64U)
			wan_bmap = BIT_ULL(priv->primary_hw_port);

		mutex_lock(&priv->datapath_lock);
		if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
			u64 stale_mask = ctl->wan_dl_pipe_mask & ~wan_bmap;

			if (stale_mask)
				(void)nnp_drv_sqm_wan_pipe_set(
					vpriv->v2_drv, stale_mask, false, false,
					0U, 0U, 0U, 0U);
			if (wan_bmap) {
				ret = nnp_drv_sqm_wan_pipe_set(
					vpriv->v2_drv, wan_bmap, en, ecn,
					cir_kbps, en ? burst : 0U,
					pir_kbps, en ? burst : 0U);
			} else if (en) {
				ret = -ENODEV;
			}
			if (!ret) {
				ctl->wan_dl_pipe_enabled = en;
				ctl->wan_dl_pipe_mask = en ? wan_bmap : 0ULL;
				(void)nnp_ctl_sync_sqm_feat_locked(ctl);
			}
		} else {
			ret = -ENODEV;
		}
		mutex_unlock(&priv->datapath_lock);
		break;
	}
	case ZTE_NPU_QOS_OP_SECSCH_SET:
		/* Non-PON WANs have no PON secondary scheduler; succeed cleanly. */
		ret = 0;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&g_nnp_ctl_lock);

	kfree(req);
	return ret;
}

static long nnp_ctl_get_qos_telemetry(struct nnp_ctl_state *ctl,
				      void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct zte_npu_qos_telemetry telem;
	struct rtnl_link_stats64 lstats;
	u64 ul_bytes = 0ULL, dl_bytes = 0ULL, wan_mask;
	u32 i, qmg_wm = 0U, bmu_free = 0U, bmu_used = 0U;

	memset(&telem, 0, sizeof(telem));
	telem.version = NNP_UAPI_VERSION;
	telem.mono_ns = ktime_get_ns();
	if (priv->hw_ready)
		telem.flags |= ZTE_NPU_QOS_TELEM_F_HW_READY;

	mutex_lock(&g_nnp_ctl_lock);
	wan_mask = ctl->wan_mask;
	mutex_unlock(&g_nnp_ctl_lock);

	if (priv->pon_ndev) {
		dev_get_stats(priv->pon_ndev, &lstats);
		ul_bytes += lstats.tx_bytes;
		dl_bytes += lstats.rx_bytes;
	}
	if (priv->primary_ndev) {
		dev_get_stats(priv->primary_ndev, &lstats);
		if (priv->primary_hw_port < 64U &&
		    (wan_mask & BIT_ULL(priv->primary_hw_port))) {
			ul_bytes += lstats.tx_bytes;
			dl_bytes += lstats.rx_bytes;
		} else {
			dl_bytes += lstats.tx_bytes;
		}
	}
	for (i = 0U; i < priv->ge_port_count && i < NNP_MAX_GE_PORTS; ++i) {
		if (!priv->ge_ports[i].ndev)
			continue;
		dev_get_stats(priv->ge_ports[i].ndev, &lstats);
		if (priv->ge_ports[i].hw_port < 64U &&
		    (wan_mask & BIT_ULL(priv->ge_ports[i].hw_port))) {
			ul_bytes += lstats.tx_bytes;
			dl_bytes += lstats.rx_bytes;
		} else {
			dl_bytes += lstats.tx_bytes;
		}
	}

	if (priv->nppt_base) {
		bmu_free = readl(priv->nppt_base + NNP_BMU_BPPE_CNT) & 0x3fffU;
		qmg_wm = readl(priv->nppt_base + NNP_QMG_WATERMARK);
		if (priv->bmu_normal_count > bmu_free)
			bmu_used = priv->bmu_normal_count - bmu_free;
		telem.flags |= ZTE_NPU_QOS_TELEM_F_RED_VALID;
	}

	telem.ul_tx_bytes = ul_bytes;
	telem.dl_tx_bytes = dl_bytes;
	telem.usch_red_qlen_max = (qmg_wm & 0xffffU);
	telem.ssch_red_qlen_max = ((qmg_wm >> 16) & 0xffffU);
	telem.usch_red_qlen_sum = bmu_used;
	telem.ssch_red_qlen_sum = bmu_used;
	telem.plcr_active_buckets = vpriv->v2_drv ?
		vpriv->v2_drv->plcr_meters_configured : 0U;
	telem.plcr_max_buckets = NNP_PLCR_MAX_DEPTH;
	telem.rx_sqm_port_hints = vpriv->v2_drv ?
		(u64)vpriv->v2_drv->sqm_dscp_configured : 0ULL;

	if (copy_to_user(argp, &telem, sizeof(telem)))
		return -EFAULT;
	return 0;
}

/* =========================================================================
 * IOCTL 0x06: SYNC_WAN_PORTS
 * ========================================================================= */
static long nnp_ctl_sync_wan_ports(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct zte_npu_wan_ports_req *req;
	u32 i;
	long ret = 0;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	mutex_lock(&g_nnp_ctl_lock);
	if (req->op == ZTE_NPU_WAN_OP_SYNC) {
		u32 cnt = min_t(u32, req->count, ZTE_NPU_WAN_MAX_PORTS);
		u64 mask = 0ULL;

		ctl->wan_count = 0U;
		memset(ctl->wan_ifnames, 0, sizeof(ctl->wan_ifnames));
		for (i = 0U; i < cnt; ++i) {
			u8 hw_port = 0U;

			req->ifnames[i][15] = '\0';
			if (!req->ifnames[i][0])
				continue;
			strscpy(ctl->wan_ifnames[ctl->wan_count],
				req->ifnames[i],
				sizeof(ctl->wan_ifnames[0]));
			ctl->wan_count++;
			if (nnp_resolve_ifname_to_hw_port(vpriv, req->ifnames[i],
							  &hw_port) &&
			    hw_port < 64U)
				mask |= BIT_ULL(hw_port);
		}
		ctl->wan_mask = mask;
		ctl->wan_enable = (ctl->wan_count > 0U) ? 1U : 0U;
	} else if (req->op == ZTE_NPU_WAN_OP_SET_ONE) {
		u8 hw_port = 0U;

		req->ifnames[0][15] = '\0';
		if (req->ifnames[0][0]) {
			bool exists = false;

			for (i = 0U; i < ctl->wan_count; ++i) {
				if (!strcmp(ctl->wan_ifnames[i], req->ifnames[0])) {
					exists = true;
					if (!req->wan_enable) {
						if (i + 1U < ctl->wan_count)
							memmove(ctl->wan_ifnames[i],
								ctl->wan_ifnames[i + 1U],
								(ctl->wan_count - i - 1U) *
								sizeof(ctl->wan_ifnames[0]));
						ctl->wan_count--;
						memset(ctl->wan_ifnames[ctl->wan_count], 0,
						       sizeof(ctl->wan_ifnames[0]));
					}
					break;
				}
			}
			if (!exists && req->wan_enable &&
			    ctl->wan_count < ZTE_NPU_WAN_MAX_PORTS) {
				strscpy(ctl->wan_ifnames[ctl->wan_count++],
					req->ifnames[0],
					sizeof(ctl->wan_ifnames[0]));
			}
			ctl->wan_mask = 0ULL;
			for (i = 0U; i < ctl->wan_count; ++i) {
				if (nnp_resolve_ifname_to_hw_port(
					    vpriv, ctl->wan_ifnames[i], &hw_port) &&
				    hw_port < 64U)
					ctl->wan_mask |= BIT_ULL(hw_port);
			}
			ctl->wan_enable = (ctl->wan_count > 0U) ? 1U : 0U;
		}
	} else if (req->op != ZTE_NPU_WAN_OP_GET) {
		ret = -EINVAL;
	}

	if (!ret) {
		req->version = NNP_UAPI_VERSION;
		req->active_count = ctl->wan_count;
		req->wan_enable = ctl->wan_enable;
		req->has_pon_port = vpriv->has_pon_hw ? 1U : 0U;
		memset(req->active_ifnames, 0, sizeof(req->active_ifnames));
		for (i = 0U; i < ctl->wan_count && i < ZTE_NPU_WAN_MAX_PORTS; ++i)
			strscpy(req->active_ifnames[i], ctl->wan_ifnames[i],
				sizeof(req->active_ifnames[0]));
	}
	mutex_unlock(&g_nnp_ctl_lock);

	if (!ret && copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;
	kfree(req);
	return ret;
}

/* =========================================================================
 * IOCTL 0x07 / 0x08 / 0x09: Netfilter SQM Bridge (patch 317)
 * ========================================================================= */
static long nnp_ctl_sqm_snap(void __user *argp)
{
	struct zte_npu_sqm_snap_req *ureq;
	struct nf_sqm_snap_kreq *kreq;
	long ret = 0;

	ureq = kzalloc(sizeof(*ureq), GFP_KERNEL);
	kreq = kzalloc(sizeof(*kreq), GFP_KERNEL);
	if (!ureq || !kreq) {
		ret = -ENOMEM;
		goto out_free;
	}

	if (copy_from_user(ureq, argp, sizeof(*ureq))) {
		ret = -EFAULT;
		goto out_free;
	}

	kreq->max_whitelist = min_t(u32, ureq->max_whitelist, ZTE_NPU_SQM_MAX_WL_BATCH);
	kreq->max_app_hits = min_t(u32, ureq->max_app_hits, ZTE_NPU_SQM_MAX_APPHIT_BATCH);
	kreq->max_flow_caps = min_t(u32, ureq->max_flow_caps, ZTE_NPU_SQM_MAX_FCAP_BATCH);
	kreq->max_clients = min_t(u32, ureq->max_clients, ZTE_NPU_SQM_MAX_CLIENT_BATCH);
	kreq->max_ports = min_t(u32, ureq->max_ports, ZTE_NPU_SQM_MAX_PORT_BATCH);

	if (kreq->max_whitelist && ureq->whitelist_ptr) {
		kreq->whitelist = kvcalloc(kreq->max_whitelist,
					   sizeof(*kreq->whitelist), GFP_KERNEL);
		if (!kreq->whitelist) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_whitelist = 0U;
	}
	if (kreq->max_app_hits && ureq->app_hits_ptr) {
		kreq->app_hits = kvcalloc(kreq->max_app_hits,
					  sizeof(*kreq->app_hits), GFP_KERNEL);
		if (!kreq->app_hits) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_app_hits = 0U;
	}
	if (kreq->max_flow_caps && ureq->flow_caps_ptr) {
		kreq->flow_caps_out = kvcalloc(kreq->max_flow_caps,
					       sizeof(*kreq->flow_caps_out), GFP_KERNEL);
		if (!kreq->flow_caps_out) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_flow_caps = 0U;
	}
	if (kreq->max_clients && ureq->clients_ptr) {
		kreq->clients = kvcalloc(kreq->max_clients,
					 sizeof(*kreq->clients), GFP_KERNEL);
		if (!kreq->clients) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_clients = 0U;
	}
	if (kreq->max_ports && ureq->ports_ptr) {
		kreq->ports = kvcalloc(kreq->max_ports,
				       sizeof(*kreq->ports), GFP_KERNEL);
		if (!kreq->ports) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_ports = 0U;
	}

	ret = nf_flow_sqm_fill_snap(&init_net, kreq);
	if (ret)
		goto out_free;

	if (kreq->out_whitelist && kreq->whitelist &&
	    copy_to_user(u64_to_user_ptr(ureq->whitelist_ptr), kreq->whitelist,
			 (size_t)kreq->out_whitelist * sizeof(*kreq->whitelist))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_app_hits && kreq->app_hits &&
	    copy_to_user(u64_to_user_ptr(ureq->app_hits_ptr), kreq->app_hits,
			 (size_t)kreq->out_app_hits * sizeof(*kreq->app_hits))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_flow_caps && kreq->flow_caps_out &&
	    copy_to_user(u64_to_user_ptr(ureq->flow_caps_ptr), kreq->flow_caps_out,
			 (size_t)kreq->out_flow_caps * sizeof(*kreq->flow_caps_out))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_clients && kreq->clients &&
	    copy_to_user(u64_to_user_ptr(ureq->clients_ptr), kreq->clients,
			 (size_t)kreq->out_clients * sizeof(*kreq->clients))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_ports && kreq->ports &&
	    copy_to_user(u64_to_user_ptr(ureq->ports_ptr), kreq->ports,
			 (size_t)kreq->out_ports * sizeof(*kreq->ports))) {
		ret = -EFAULT;
		goto out_free;
	}

	ureq->version = NNP_UAPI_VERSION;
	ureq->enabled = kreq->enabled;
	ureq->sensitivity = kreq->sensitivity;
	ureq->ds_bt_mode = kreq->ds_bt_mode;
	ureq->ds_bt_active = kreq->ds_bt_active;
	ureq->trust_dscp = kreq->trust_dscp;
	ureq->wash_dscp_up = kreq->wash_dscp_up;
	ureq->wash_dscp_down = kreq->wash_dscp_down;
	ureq->hi_prio_level = kreq->hi_prio_level;
	ureq->obs_pkts = kreq->obs_pkts;
	ureq->fanout_thresh = kreq->fanout_thresh;
	ureq->port_ttl = kreq->port_ttl;
	ureq->p2p_ttl = kreq->p2p_ttl;
	ureq->udp_game_max_pps = kreq->udp_game_max_pps;
	ureq->ack_demote_ratio = kreq->ack_demote_ratio;
	ureq->domain_rules = kreq->domain_rules;
	ureq->sig_rules = kreq->sig_rules;
	ureq->active_probes = kreq->active_probes;
	ureq->whitelist_count = kreq->whitelist_count;
	ureq->learned_ports = kreq->learned_ports;
	ureq->active_p2p_clients = kreq->active_p2p_clients;
	ureq->policy_gen = kreq->policy_gen;
	ureq->flow_caps = kreq->flow_caps;
	ureq->cap_buckets = kreq->cap_buckets;
	ureq->cap_buckets_max = kreq->cap_buckets_max;
	ureq->seddr_mb = kreq->seddr_mb;
	ureq->probes_max = kreq->probes_max;
	ureq->custom_rules = kreq->custom_rules;
	ureq->ds_bt_rate_kbps = kreq->ds_bt_rate_kbps;
	ureq->ds_bulk_rate_kbps = kreq->ds_bulk_rate_kbps;
	ureq->elephant_mb = kreq->elephant_mb;
	ureq->port_hw_hits = kreq->port_hw_hits;
	memcpy(ureq->wan_dev, kreq->wan_dev, sizeof(ureq->wan_dev));
	memcpy(ureq->counters, kreq->counters, sizeof(ureq->counters));
	memcpy(ureq->queues, kreq->queues, sizeof(ureq->queues));
	ureq->out_whitelist = kreq->out_whitelist;
	ureq->out_app_hits = kreq->out_app_hits;
	ureq->out_flow_caps = kreq->out_flow_caps;
	ureq->out_clients = kreq->out_clients;
	ureq->out_ports = kreq->out_ports;

	if (copy_to_user(argp, ureq, sizeof(*ureq)))
		ret = -EFAULT;

out_free:
	if (kreq) {
		kvfree(kreq->whitelist);
		kvfree(kreq->app_hits);
		kvfree(kreq->flow_caps_out);
		kvfree(kreq->clients);
		kvfree(kreq->ports);
		kfree(kreq);
	}
	kfree(ureq);
	return ret;
}

static long nnp_ctl_sqm_cmd(void __user *argp)
{
	struct zte_npu_sqm_cmd_req req;
	char *kbuf;
	long ret;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	if (!req.len || req.len > ZTE_NPU_SQM_MAX_CMD_BYTES || !req.buf_ptr)
		return -EINVAL;

	kbuf = kvmalloc(req.len + 1U, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	if (copy_from_user(kbuf, u64_to_user_ptr(req.buf_ptr), req.len)) {
		kvfree(kbuf);
		return -EFAULT;
	}
	kbuf[req.len] = '\0';

	ret = nf_flow_sqm_ctl_cmd(&init_net, kbuf, req.len);
	kvfree(kbuf);
	return ret;
}

static long nnp_ctl_sqm_mac_snap(void __user *argp)
{
	struct zte_npu_sqm_mac_snap_req *ureq;
	struct nf_sqm_mac_snap_kreq *kreq;
	long ret = 0;

	ureq = kzalloc(sizeof(*ureq), GFP_KERNEL);
	kreq = kzalloc(sizeof(*kreq), GFP_KERNEL);
	if (!ureq || !kreq) {
		ret = -ENOMEM;
		goto out_free;
	}

	if (copy_from_user(ureq, argp, sizeof(*ureq))) {
		ret = -EFAULT;
		goto out_free;
	}

	kreq->tz_offset_min = ureq->tz_offset_min;
	kreq->max_macs = min_t(u32, ureq->max_macs, ZTE_NPU_SQM_MAX_MAC_BATCH);
	kreq->max_rules = min_t(u32, ureq->max_rules, ZTE_NPU_SQM_MAX_MPOL_BATCH);
	kreq->max_audits = min_t(u32, ureq->max_audits, ZTE_NPU_SQM_MAX_AUDIT_BATCH);

	if (kreq->max_macs && ureq->macs_ptr) {
		kreq->macs = kvcalloc(kreq->max_macs, sizeof(*kreq->macs), GFP_KERNEL);
		if (!kreq->macs) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_macs = 0U;
	}
	if (kreq->max_rules && ureq->rules_ptr) {
		kreq->rules = kvcalloc(kreq->max_rules, sizeof(*kreq->rules), GFP_KERNEL);
		if (!kreq->rules) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_rules = 0U;
	}
	if (kreq->max_audits && ureq->audits_ptr) {
		kreq->audits = kvcalloc(kreq->max_audits, sizeof(*kreq->audits),
					GFP_KERNEL);
		if (!kreq->audits) {
			ret = -ENOMEM;
			goto out_free;
		}
	} else {
		kreq->max_audits = 0U;
	}

	ret = nf_flow_sqm_fill_mac_snap(&init_net, kreq);
	if (ret)
		goto out_free;

	if (kreq->out_macs && kreq->macs &&
	    copy_to_user(u64_to_user_ptr(ureq->macs_ptr), kreq->macs,
			 (size_t)kreq->out_macs * sizeof(*kreq->macs))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_rules && kreq->rules &&
	    copy_to_user(u64_to_user_ptr(ureq->rules_ptr), kreq->rules,
			 (size_t)kreq->out_rules * sizeof(*kreq->rules))) {
		ret = -EFAULT;
		goto out_free;
	}
	if (kreq->out_audits && kreq->audits &&
	    copy_to_user(u64_to_user_ptr(ureq->audits_ptr), kreq->audits,
			 (size_t)kreq->out_audits * sizeof(*kreq->audits))) {
		ret = -EFAULT;
		goto out_free;
	}

	ureq->version = NNP_UAPI_VERSION;
	ureq->tz_offset_min = kreq->tz_offset_min;
	ureq->cur_slot = kreq->cur_slot;
	ureq->cur_wday = kreq->cur_wday;
	ureq->cur_min_of_day = kreq->cur_min_of_day;
	ureq->out_macs = kreq->out_macs;
	ureq->out_rules = kreq->out_rules;
	ureq->out_audits = kreq->out_audits;

	if (copy_to_user(argp, ureq, sizeof(*ureq)))
		ret = -EFAULT;

out_free:
	if (kreq) {
		kvfree(kreq->macs);
		kvfree(kreq->rules);
		kvfree(kreq->audits);
		kfree(kreq);
	}
	kfree(ureq);
	return ret;
}

/* =========================================================================
 * IOCTL 0x0a: TUN_OP (`SDT 16` `tun_dport`)
 * ========================================================================= */
static int nnp_ctl_apply_tun_cmd(struct nnp_ctl_state *ctl, char *cmd_buf)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	char *p = cmd_buf, *line;
	int ret = 0;

	while ((line = strsep(&p, "\n;")) != NULL) {
		char *s = skip_spaces(line);
		bool is_udp = false, allow = true, hw_applied = false;
		unsigned int port = 0U;

		if (!*s)
			continue;

		if (!strncmp(s, "enable", 6) || !strcmp(s, "on") || !strcmp(s, "1")) {
			ctl->tun_enabled = true;
			ctl->tun_active = true;
		} else if (!strncmp(s, "disable", 7) || !strcmp(s, "off") ||
			   !strcmp(s, "0")) {
			ctl->tun_enabled = false;
			ctl->tun_active = false;
			mutex_lock(&priv->datapath_lock);
			if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded)
				(void)nnp_drv_tun_dport_clear_all(vpriv->v2_drv);
			mutex_unlock(&priv->datapath_lock);
			ctl->tun_dport_count = 0U;
		} else if (!strncmp(s, "clear", 5)) {
			mutex_lock(&priv->datapath_lock);
			if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded)
				ret = nnp_drv_tun_dport_clear_all(vpriv->v2_drv);
			mutex_unlock(&priv->datapath_lock);
			if (!ret)
				ctl->tun_dport_count = 0U;
		} else if (!strncmp(s, "add ", 4) || !strncmp(s, "del ", 4) ||
			   !strncmp(s, "bypass ", 7)) {
			char *arg;

			if (!strncmp(s, "del ", 4)) {
				allow = false;
				arg = skip_spaces(s + 4);
			} else if (!strncmp(s, "add ", 4)) {
				allow = true;
				arg = skip_spaces(s + 4);
			} else {
				allow = true;
				arg = skip_spaces(s + 7);
			}

			if (!strncmp(arg, "udp ", 4)) {
				is_udp = true;
				arg = skip_spaces(arg + 4);
			} else if (!strncmp(arg, "tcp ", 4)) {
				is_udp = false;
				arg = skip_spaces(arg + 4);
			}
			if (kstrtouint(arg, 0, &port) || port == 0U || port > 65535U)
				return -EINVAL;

			mutex_lock(&priv->datapath_lock);
			if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
				ret = nnp_drv_tun_dport_set_port(
					vpriv->v2_drv, is_udp, (u16)port,
					allow, &hw_applied);
			} else {
				ret = -ENODEV;
			}
			mutex_unlock(&priv->datapath_lock);
			if (ret)
				return ret;

			if (allow) {
				ctl->tun_enabled = true;
				ctl->tun_active = true;
				ctl->tun_dport_count++;
			} else if (ctl->tun_dport_count > 0U) {
				ctl->tun_dport_count--;
			}
		}
	}
	return ret;
}

static long nnp_ctl_tun_op(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct zte_npu_tun_op_req *req;
	long ret = 0;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	mutex_lock(&g_nnp_ctl_lock);
	if (req->op == ZTE_NPU_TUN_OP_SET_CMD) {
		u32 clen = min_t(u32, req->cmd_len, ZTE_NPU_TUN_CMD_MAX - 1U);

		req->cmd[clen] = '\0';
		ret = nnp_ctl_apply_tun_cmd(ctl, req->cmd);
	} else if (req->op != ZTE_NPU_TUN_OP_GET) {
		ret = -EINVAL;
	}

	if (!ret) {
		req->version = NNP_UAPI_VERSION;
		req->enabled = ctl->tun_enabled ? 1U : 0U;
		req->active = ctl->tun_active ? 1U : 0U;
		req->ppu_armed = (vpriv->v2_drv && vpriv->v2_drv->fw_loaded &&
				  vpriv->v2_drv->tun_dport_slices_configured > 0U) ?
				 1U : 0U;
		req->dev_count = (u8)min_t(u32, ctl->tun_dport_count, 255U);
		req->rx_bypass_hits = vpriv->v2_drv ?
			vpriv->v2_drv->tun_dport_slices_configured : 0ULL;
		req->rx_xmit_packets = nnp_rx_sum_fakeip(vpriv);
	}
	mutex_unlock(&g_nnp_ctl_lock);

	if (!ret && copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;
	kfree(req);
	return ret;
}

/* =========================================================================
 * IOCTL 0x0b: MESH_ROAM (FTTR / FDB / ZCAM Eviction)
 * ========================================================================= */
static long nnp_ctl_mesh_roam(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct zte_npu_mesh_roam_req req;
	struct nnp_l2_fdb_spec fdb_spec;
	bool flush_all;
	u16 wcid_hint12;
	u32 flushed_fdb = 0U, flushed_flows = 0U, i;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	flush_all = !!(req.flags & ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL);
	if (!flush_all && is_zero_ether_addr(req.sta_mac))
		return -EINVAL;

	wcid_hint12 = flush_all ? 0U :
		      nnp_wifi_lookup_wcid_by_mac(vpriv, req.sta_mac);

	memset(&fdb_spec, 0, sizeof(fdb_spec));
	ether_addr_copy(fdb_spec.dmac, req.sta_mac);
	fdb_spec.vid12 = req.vid & 0x0fffU;

	mutex_lock(&priv->datapath_lock);
	if (!flush_all)
		nnp_l2_fdb_evict_mac_locked(vpriv, req.sta_mac,
					    req.vid & 0x0fffU);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
		struct nnp_driver *drv = vpriv->v2_drv;

		if (!flush_all) {
			if (nnp_drv_fttr_node_del(drv, req.sta_mac,
						  req.vid & 0x0fffU) == 0)
				flushed_fdb++;
			if (nnp_drv_l2_fdb_del(drv, &fdb_spec) == 0)
				flushed_fdb++;
		}
		flushed_flows = nnp_flow_offload_evict_roam_locked(
			vpriv, req.sta_mac, wcid_hint12, flush_all);
	}
	mutex_unlock(&priv->datapath_lock);

	/*
	 * CP-M5-03: Synchronize Linux `nf_flow_table` bridge port state &
	 * immediately trigger `nf_flow_table_hw_resync` so `-ESTALE` cookies
	 * in `stale_ring` tear down stale conntrack fastpath routes in < 1 ms.
	 */
	if (!flush_all) {
		struct net_device *new_dev, *br_port = NULL;

		rcu_read_lock();
		new_dev = req.new_ifindex ?
			  dev_get_by_index_rcu(&init_net, (int)req.new_ifindex) :
			  NULL;
		if (new_dev && netif_is_bridge_port(new_dev))
			br_port = new_dev;
		nf_flow_table_mac_moved(&init_net, req.sta_mac,
					req.vid & 0x0fffU, br_port);
		rcu_read_unlock();
	}
	if (flushed_flows > 0U)
		nf_flow_table_hw_resync(&init_net);

	mutex_lock(&g_nnp_ctl_lock);
	for (i = 0U; i < NNP_CTL_FTTR_MAX_TRACK; ++i) {
		if (!ctl->fttr_nodes[i].active)
			continue;
		if (flush_all ||
		    (ether_addr_equal(ctl->fttr_nodes[i].mac, req.sta_mac) &&
		     (!req.vid || ctl->fttr_nodes[i].vid == req.vid))) {
			ctl->fttr_nodes[i].active = false;
			flushed_fdb++;
		}
	}
	mutex_unlock(&g_nnp_ctl_lock);

	req.flushed_fdb = flushed_fdb;
	req.flushed_flows = flushed_flows;
	if (copy_to_user(argp, &req, sizeof(req)))
		return -EFAULT;
	return 0;
}

/* =========================================================================
 * IOCTL 0x0c: AUDIT_OP (`nf_flow_audit_ctl_op` + V2 ZCAM Active Flows)
 * ========================================================================= */
static long nnp_ctl_audit_op(struct nnp_ctl_state *ctl,
			     struct nnp_ctl_file_ctx *fctx, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct zte_npu_audit_op_req *req;
	struct zte_npu_audit_rec *kbuf = NULL;
	u32 cap = 0U;
	long ret;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	if (req->op == ZTE_NPU_AUDIT_OP_DRAIN && req->max_recs > 0U &&
	    req->recs_ptr) {
		cap = min_t(u32, req->max_recs, ZTE_NPU_AUDIT_MAX_DRAIN);
		kbuf = kvcalloc(cap, sizeof(*kbuf), GFP_KERNEL);
		if (!kbuf) {
			kfree(req);
			return -ENOMEM;
		}
	}

	ret = nf_flow_audit_ctl_op(&init_net, req, kbuf, cap);
	if (ret)
		goto out_free;

	mutex_lock(&vpriv->base.datapath_lock);
	req->hw_zcam_flows = vpriv->v2_drv ?
		vpriv->v2_drv->zcam_ledger.total_active : 0U;
	req->hw_ddr_flows = (vpriv->v2_ft && vpriv->v2_ft->ddr_enabled) ?
		READ_ONCE(vpriv->v2_ft->ddr_active) : 0U;
	mutex_unlock(&vpriv->base.datapath_lock);

	if (kbuf && req->out_recs > 0U) {
		u32 n = min_t(u32, req->out_recs, cap);

		if (copy_to_user(u64_to_user_ptr(req->recs_ptr), kbuf,
				 (size_t)n * sizeof(*kbuf))) {
			ret = -EFAULT;
			goto out_free;
		}
	}

	if (fctx) {
		if (req->op == ZTE_NPU_AUDIT_OP_DRAIN)
			fctx->audit_seen_seq = req->cursor_seq ?
				req->cursor_seq : req->write_seq;
		else if (req->op == ZTE_NPU_AUDIT_OP_CLEAR)
			fctx->audit_seen_seq = nf_flow_audit_current_seq(&init_net);
	}

	if (copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;

out_free:
	kvfree(kbuf);
	kfree(req);
	return ret;
}

/* =========================================================================
 * IOCTL 0x0e: GET_INFO & IOCTL 0x0f: EXT_HOOK_OP
 * ========================================================================= */
static long nnp_ctl_get_info(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	struct nnp_priv *priv = &vpriv->base;
	struct nnp_info info;

	memset(&info, 0, sizeof(info));
	info.version = NNP_UAPI_VERSION;
	info.abi_major = 2U;
	info.abi_minor = 2U;
	info.chip_id = priv->is_zx279132 ? 0x9132U : 0x9133U;
	info.has_pon = vpriv->has_pon_hw ? 1U : 0U;

	mutex_lock(&priv->datapath_lock);
	if (vpriv->v2_drv) {
		const struct nnp_ft_state *st = vpriv->v2_ft;

		info.fw_loaded = vpriv->v2_drv->fw_loaded ? 1U : 0U;
		if (vpriv->v2_drv->fw_loaded) {
			info.abi_major = vpriv->v2_drv->manifest.hdr.abi_major;
			info.abi_minor = vpriv->v2_drv->manifest.hdr.abi_minor;
			info.supported_feature_mask =
				vpriv->v2_drv->manifest.hdr.supported_feature_mask;
		}
		info.active_flows = vpriv->v2_drv->zcam_ledger.total_active +
			((st && st->ddr_enabled) ? READ_ONCE(st->ddr_active) : 0U);
		if (st && st->ddr_enabled) {
			u16 chunks = (u16)min_t(u32, st->ddr_chunks_allocated,
						NNP_INFO_RSVD_DDR_CHUNKS_MASK);

			info.reserved = (u16)(NNP_INFO_RSVD_DDR_EN |
					      ((u16)st->ddr_mem_tier &
					       NNP_INFO_RSVD_DDR_TIER_MASK) |
					      (chunks <<
					       NNP_INFO_RSVD_DDR_CHUNKS_SHIFT));
		}
	}
	mutex_unlock(&priv->datapath_lock);

	if (priv->nppt_base)
		info.bmu_free = readl(priv->nppt_base + NNP_BMU_BPPE_CNT) & 0x3fffU;

	nnp_ext_hooks_get_summary(vpriv, info.hook_pc, info.hook_ret_pc,
				  &info.ext_pool_start_pc,
				  &info.ext_pool_end_pc,
				  &info.ext_pool_free_slots);

	if (copy_to_user(argp, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static long nnp_ctl_ext_hook_op(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct nnp_ext_hook_req *req;
	long ret;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;

	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	ret = nnp_ext_hooks_ioctl(ctl->vpriv, req);
	if (!ret && copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;

	kfree(req);
	return ret;
}

/* =========================================================================
 * File Operations for `/dev/nnp`
 * ========================================================================= */
static int nnp_ctl_open(struct inode *inode, struct file *file)
{
	struct nnp_ctl_file_ctx *fctx;

	fctx = kzalloc(sizeof(*fctx), GFP_KERNEL);
	if (!fctx)
		return -ENOMEM;

	fctx->audit_seen_seq = nf_flow_audit_current_seq(&init_net);
	file->private_data = fctx;
	return 0;
}

static int nnp_ctl_release(struct inode *inode, struct file *file)
{
	kfree(file->private_data);
	file->private_data = NULL;
	return 0;
}

static __poll_t nnp_ctl_poll(struct file *file, struct poll_table_struct *wait)
{
	struct nnp_ctl_file_ctx *fctx = file->private_data;
	u64 seen = fctx ? fctx->audit_seen_seq : 0ULL;

	return nf_flow_audit_poll_check(&init_net, file, wait, seen);
}

static int nnp_ctl_tun_apply_bitmap_locked(struct nnp_ctl_state *ctl,
					   const u32 *bm, u32 words)
{
	struct nnp_driver *drv = ctl->vpriv ? ctl->vpriv->v2_drv : NULL;
	u32 active_bits = 0U;
	int rc;

	if (!drv || !drv->fw_loaded || !bm || words < 4096U)
		return -EINVAL;
	rc = nnp_drv_tun_dport_apply_bitmap(drv, bm, &active_bits);
	if (rc)
		return rc;
	ctl->tun_dport_count = active_bits;
	ctl->tun_dport_armed = (active_bits > 0U);
	return 0;
}

static_assert(sizeof(struct zte_npu_direct_ip_item) == 20U,
	      "zte_npu_direct_ip_item ABI size mismatch");
static_assert(offsetof(struct zte_npu_direct_ip_item, addr) == 4U,
	      "zte_npu_direct_ip_item.addr ABI offset mismatch");
static_assert(sizeof(struct zte_npu_tun_v2_req) == 216U,
	      "zte_npu_tun_v2_req ABI size mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, fakeip4_net) == 48U,
	      "zte_npu_tun_v2_req.fakeip4_net ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, fakeip6_hi) == 56U,
	      "zte_npu_tun_v2_req.fakeip6_hi ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, bypass_v4_ptr) == 96U,
	      "zte_npu_tun_v2_req.bypass_v4_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, port_bitmap_ptr) == 136U,
	      "zte_npu_tun_v2_req.port_bitmap_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, direct_batch_ptr) == 144U,
	      "zte_npu_tun_v2_req.direct_batch_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, status_flags) == 152U,
	      "zte_npu_tun_v2_req.status_flags ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, rx_fakeip_hits) == 160U,
	      "zte_npu_tun_v2_req.rx_fakeip_hits ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, tx_dl_sqm_punts) == 208U,
	      "zte_npu_tun_v2_req.tx_dl_sqm_punts ABI offset mismatch");
static_assert((u32)_IOWR('N', 0x0e, struct zte_npu_tun_v2_req) == 0xc0d84e0eU,
	      "legacy 'N' TUN_CFG_V2 ioctl number mismatch");
static_assert((u32)NNP_IOC_TUN_CFG_V2 == 0xc0d8560eU,
	      "NNP_IOC_TUN_CFG_V2 ioctl number mismatch");

static int nnp_ctl_tun_cfg_v2(struct nnp_ctl_state *ctl, void __user *argp)
{
	struct zte_npu_tun_v2_req *req;
	struct nnp_kmod_priv *vpriv = ctl->vpriv;
	int ret = 0;

	if (!vpriv || !vpriv->v2_drv)
		return -ENODEV;
	req = kmalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	switch (req->op) {
	case ZTE_NPU_TUN_V2_OP_APPLY_FULL:
	case ZTE_NPU_TUN_V2_OP_UPDATE_PORTS: {
		u32 *bm = NULL;
		bool en = (req->flags & ZTE_NPU_TUN_V2_F_ENABLED) != 0U ||
			  req->op == ZTE_NPU_TUN_V2_OP_UPDATE_PORTS;

		if (req->port_bitmap_ptr &&
		    req->port_bitmap_bytes >= ZTE_NPU_TUN_V2_PORT_BYTES) {
			bm = kvzalloc(ZTE_NPU_TUN_V2_PORT_BYTES, GFP_KERNEL);
			if (!bm) {
				kfree(req);
				return -ENOMEM;
			}
			if (copy_from_user(bm,
					   u64_to_user_ptr(req->port_bitmap_ptr),
					   ZTE_NPU_TUN_V2_PORT_BYTES)) {
				kvfree(bm);
				kfree(req);
				return -EFAULT;
			}
		}
		mutex_lock(&g_nnp_ctl_lock);
		mutex_lock(&vpriv->base.datapath_lock);
		ctl->tun_enabled = en;
		ctl->tun_active = en && vpriv->v2_drv->fw_loaded;
		if (bm) {
			ret = nnp_ctl_tun_apply_bitmap_locked(ctl, bm, 4096U);
		} else if (!en && vpriv->v2_drv->fw_loaded) {
			(void)nnp_drv_tun_dport_clear_all(vpriv->v2_drv);
			ctl->tun_dport_count = 0U;
			ctl->tun_dport_armed = false;
		}
		mutex_unlock(&vpriv->base.datapath_lock);
		mutex_unlock(&g_nnp_ctl_lock);
		kvfree(bm);
		break;
	}
	case ZTE_NPU_TUN_V2_OP_DIRECT_BATCH: {
		struct zte_npu_direct_ip_item *items = NULL;
		u32 cnt = min_t(u32, req->direct_batch_count, 512U);
		u32 idx;

		if (cnt > 0U) {
			if (!req->direct_batch_ptr) {
				kfree(req);
				return -EINVAL;
			}
			items = kvmalloc_array(cnt, sizeof(*items), GFP_KERNEL);
			if (!items) {
				kfree(req);
				return -ENOMEM;
			}
			if (copy_from_user(items,
					   u64_to_user_ptr(req->direct_batch_ptr),
					   (size_t)cnt * sizeof(*items))) {
				kvfree(items);
				kfree(req);
				return -EFAULT;
			}
		}
		mutex_lock(&g_nnp_ctl_lock);
		for (idx = 0U; idx < cnt; ++idx) {
			if (items[idx].is_del) {
				if (ctl->tun_direct_entries > 0U)
					ctl->tun_direct_entries--;
			} else {
				ctl->tun_direct_entries++;
			}
		}
		mutex_unlock(&g_nnp_ctl_lock);
		kvfree(items);
		break;
	}
	case ZTE_NPU_TUN_V2_OP_DIRECT_FLUSH:
		mutex_lock(&g_nnp_ctl_lock);
		ctl->tun_direct_entries = 0U;
		mutex_unlock(&g_nnp_ctl_lock);
		break;
	case ZTE_NPU_TUN_V2_OP_DISABLE:
		mutex_lock(&g_nnp_ctl_lock);
		mutex_lock(&vpriv->base.datapath_lock);
		if (vpriv->v2_drv->fw_loaded)
			(void)nnp_drv_tun_dport_clear_all(vpriv->v2_drv);
		ctl->tun_enabled = false;
		ctl->tun_active = false;
		ctl->tun_dport_armed = false;
		ctl->tun_dport_count = 0U;
		ctl->tun_direct_entries = 0U;
		mutex_unlock(&vpriv->base.datapath_lock);
		mutex_unlock(&g_nnp_ctl_lock);
		break;
	case ZTE_NPU_TUN_V2_OP_GET_STATS:
		break;
	default:
		kfree(req);
		return -EINVAL;
	}

	mutex_lock(&g_nnp_ctl_lock);
	req->status_flags = 0U;
	if (ctl->tun_active)
		req->status_flags |= ZTE_NPU_TUN_V2_S_ACTIVE |
				     ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED;
	if (ctl->tun_dport_armed)
		req->status_flags |= ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED;
	if (vpriv->base.is_zx279132)
		req->status_flags |= ZTE_NPU_TUN_V2_S_IS_ZX279132;
	req->direct_ht_entries = ctl->tun_direct_entries;
	req->rx_fakeip_hits = nnp_rx_sum_fakeip(vpriv);
	mutex_unlock(&g_nnp_ctl_lock);

	if (copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;
	kfree(req);
	return ret;
}

static long nnp_ctl_unlocked_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	struct nnp_ctl_file_ctx *fctx = file->private_data;
	void __user *argp = (void __user *)arg;

	if (!ctl || !ctl->vpriv)
		return -ENODEV;

	/*
	 * Userspace tools migrated from `/dev/zx279133-ctl` (`prism-mem`,
	 * `flowproxy`, `zmeshd`, `zmesh-agent`, etc.) encode identical UAPI
	 * structs with magic `'N'` (`0x4e`) while native `/dev/nnp` clients
	 * use `NNP_IOC_MAGIC` (`'V'`, `0x56`). Normalize `'N'` -> `'V'` so
	 * both magics share one canonical dispatch table with zero duplication.
	 */
	if (_IOC_TYPE(cmd) == 'N')
		cmd = (cmd & ~((unsigned int)_IOC_TYPEMASK << _IOC_TYPESHIFT)) |
		      ((unsigned int)NNP_IOC_MAGIC << _IOC_TYPESHIFT);

	switch (cmd) {
	case NNP_IOC_GET_CLIENTS:
		return nnp_ctl_get_clients(ctl, argp);
	case NNP_IOC_SET_CLIENT:
		return nnp_ctl_set_client(ctl, argp);
	case NNP_IOC_DUMP_FLOWS:
		return nnp_ctl_dump_flows(ctl, argp);
	case NNP_IOC_GET_QOS_STATUS:
		return nnp_ctl_get_qos_status(ctl, argp);
	case NNP_IOC_QOS_OP:
		return nnp_ctl_qos_op(ctl, argp);
	case NNP_IOC_SYNC_WAN_PORTS:
		return nnp_ctl_sync_wan_ports(ctl, argp);
	case NNP_IOC_SQM_SNAP:
		return nnp_ctl_sqm_snap(argp);
	case NNP_IOC_SQM_CMD:
		return nnp_ctl_sqm_cmd(argp);
	case NNP_IOC_SQM_MAC_SNAP:
		return nnp_ctl_sqm_mac_snap(argp);
	case NNP_IOC_TUN_OP:
		return nnp_ctl_tun_op(ctl, argp);
	case NNP_IOC_TUN_CFG_V2:
		return nnp_ctl_tun_cfg_v2(ctl, argp);
	case NNP_IOC_MESH_ROAM:
		return nnp_ctl_mesh_roam(ctl, argp);
	case NNP_IOC_AUDIT_OP:
		return nnp_ctl_audit_op(ctl, fctx, argp);
	case NNP_IOC_GET_QOS_TELEMETRY:
		return nnp_ctl_get_qos_telemetry(ctl, argp);
	case NNP_IOC_GET_INFO:
		return nnp_ctl_get_info(ctl, argp);
	case NNP_IOC_EXT_HOOK_OP:
		return nnp_ctl_ext_hook_op(ctl, argp);
	case NNP_IOC_XLATE_FLOW_OP:
		return nnp_xlate_offload_flow_op_ioctl(ctl->vpriv, argp);
	case NNP_IOC_XLATE_STATS:
		return nnp_xlate_offload_stats_ioctl(ctl->vpriv, argp);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations nnp_ctl_fops = {
	.owner          = THIS_MODULE,
	.open           = nnp_ctl_open,
	.release        = nnp_ctl_release,
	.poll           = nnp_ctl_poll,
	.unlocked_ioctl = nnp_ctl_unlocked_ioctl,
	.compat_ioctl   = compat_ptr_ioctl,
};

/* =========================================================================
 * Unified V2 DebugFS Views (`/sys/kernel/debug/nnp/`)
 * ========================================================================= */
#ifdef CONFIG_DEBUG_FS

static int nnp_dbg_xlate_flows_show(struct seq_file *m, void *v)
{
	return nnp_xlate_offload_debugfs_show(m, v);
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_xlate_flows);

static int nnp_dbg_ext_hooks_show(struct seq_file *m, void *v)
{
	return nnp_ext_hooks_debugfs_show(m, v);
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_ext_hooks);

static int nnp_dbg_pon_status_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_pon_ctx *pon = READ_ONCE(vpriv->base.pon);

	if (!vpriv->has_pon_hw || !pon) {
		seq_puts(m, "pon_hw=0 state=disabled\n");
		return 0;
	}

	seq_printf(m, "pon_hw=1 mode=%u onu_state=%u onu_id=%u omcc_gem=%u data_gem=%u\n",
		   pon->pon_mode, pon->onu_state, pon->onu_id,
		   pon->omcc_gem_id, pon->default_data_gem);
	seq_printf(m, "service_ready=%u laser=%u emerg_stop=%u omci_tx_mode=%u active_tx=%u\n",
		   pon->service_ready ? 1U : 0U,
		   pon->tx_laser_enabled ? 1U : 0U,
		   pon->emergency_stop ? 1U : 0U,
		   pon->omci_tx_mode, pon->active_tx_path);
	seq_printf(m, "sn=%s loid=%s loid_status=%u eqd=%u\n",
		   pon->sn_str, pon->loid_str, pon->loid_auth_status, pon->hw_eqd);
	seq_printf(m, "ploam_rx=%u ploam_tx=%u omci_rx=%u omci_tx=%u irq=%llu\n",
		   pon->ploam_rx_cnt, pon->ploam_tx_cnt,
		   pon->omci_rx_cnt, pon->omci_tx_cnt, pon->irq_cnt);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_pon_status);

static int nnp_dbg_pon_hw_regs_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_pon_ctx *pon = READ_ONCE(vpriv->base.pon);

	if (!vpriv->has_pon_hw || !pon || !pon->pon_base) {
		seq_puts(m, "pon_hw_regs: unavailable\n");
		return 0;
	}

	seq_printf(m, "pon_top_00=0x%08x pon_top_20=0x%08x pon_top_68=0x%08x pon_top_6c=0x%08x\n",
		   readl(pon->pon_base + 0x00U),
		   readl(pon->pon_base + 0x20U),
		   readl(pon->pon_base + 0x68U),
		   readl(pon->pon_base + 0x6cU));
	if (pon->serdes_base) {
		seq_printf(m, "serdes_00=0x%08x serdes_e4=0x%08x\n",
			   readl(pon->serdes_base + 0x00U),
			   readl(pon->serdes_base + 0xe4U));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_pon_hw_regs);

static int nnp_dbg_fttr_fdb_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	unsigned long flags;
	u32 i;

	seq_printf(m, "# fttr_nodes_installed=%u up_hw_req=%u up_hw_active=%u hairpin=%u onu_mask=0x%08x roam_gen=%u\n",
		   vpriv->v2_drv ? vpriv->v2_drv->fttr_nodes_installed : 0U,
		   READ_ONCE(vpriv->fttr_up_hw_req) ? 1U : 0U,
		   READ_ONCE(vpriv->fttr_up_hw_active) ? 1U : 0U,
		   READ_ONCE(vpriv->fttr_hairpin_en) ? 1U : 0U,
		   READ_ONCE(vpriv->fttr_onu_mask),
		   READ_ONCE(vpriv->fttr_roam_gen4));

	spin_lock_irqsave(&vpriv->fttr_fdb_lock, flags);
	for (i = 0U; i < NNP_FTTR_FDB_MAX; ++i) {
		unsigned long age_s;

		if (!vpriv->fttr_fdb[i].active)
			continue;
		age_s = (jiffies - vpriv->fttr_fdb[i].last_jiffies) / HZ;
		seq_printf(m, "%pM vid=%u gem=0x%04x onu=%u hw=%u age=%lu\n",
			   vpriv->fttr_fdb[i].mac, vpriv->fttr_fdb[i].vid12,
			   vpriv->fttr_fdb[i].gem16, vpriv->fttr_fdb[i].onu_id,
			   vpriv->fttr_fdb[i].hw_installed ? 1U : 0U, age_s);
	}
	spin_unlock_irqrestore(&vpriv->fttr_fdb_lock, flags);

	if (!ctl)
		return 0;

	mutex_lock(&g_nnp_ctl_lock);
	for (i = 0U; i < NNP_CTL_FTTR_MAX_TRACK; ++i) {
		const struct nnp_fttr_track_entry *e = &ctl->fttr_nodes[i];
		unsigned long age_s;

		if (!e->active)
			continue;
		age_s = (jiffies - e->updated_jiffies) / HZ;
		seq_printf(m, "ctl %pM vid=%u gem=0x%x onu=%u age=%lu\n",
			   e->mac, e->vid, e->gem, e->onu_id, age_s);
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_fttr_fdb);

static int nnp_dbg_l2br_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv) {
		unsigned int i, shown = 0U;

		seq_printf(m, "l2_fdb_installed=%u fdb_lru_evictions=%u fttr_nodes=%u br_ifidx=%d\n",
			   vpriv->v2_drv->l2_fdb_installed,
			   vpriv->v2_drv->fdb_lru_evictions,
			   vpriv->v2_drv->fttr_nodes_installed,
			   READ_ONCE(vpriv->l2_br_ifindex));
		for (i = 0U; i < ARRAY_SIZE(vpriv->l2_fdb_shadow) && shown < 16U;
		     ++i) {
			if (!vpriv->l2_fdb_shadow[i].active)
				continue;
			seq_printf(m, "  fdb[%u] mac=%pM vid=%u port=%u ifidx=%d stat=%u pkts=%llu ext=%u\n",
				   i, vpriv->l2_fdb_shadow[i].dmac,
				   vpriv->l2_fdb_shadow[i].vid12,
				   vpriv->l2_fdb_shadow[i].hw_port,
				   vpriv->l2_fdb_shadow[i].ifindex,
				   vpriv->l2_fdb_shadow[i].has_stat ?
					vpriv->l2_fdb_shadow[i].stat_id : 0U,
				   (unsigned long long)vpriv->l2_fdb_shadow[i].last_pkts,
				   vpriv->l2_fdb_shadow[i].ext_learned ? 1U : 0U);
			shown++;
		}
	} else {
		seq_puts(m, "l2br: v2_drv uninitialized\n");
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_l2br);

static int nnp_dbg_qos_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	u32 i;

	if (!ctl) {
		seq_puts(m, "qos: uninitialized\n");
		return 0;
	}

	mutex_lock(&g_nnp_ctl_lock);
	seq_printf(m, "flags=0x%x shapers=%u scheds=%u plcr_meters=%u wan_dl_pipe=%u\n",
		   ctl->qos_flags, ctl->shaper_count, ctl->sched_count,
		   vpriv->v2_drv ? vpriv->v2_drv->plcr_meters_configured : 0U,
		   (vpriv->v2_drv && vpriv->v2_drv->wan_dl_pipe_enabled) ? 1U : 0U);
	for (i = 0U; i < ctl->shaper_count; ++i) {
		const struct zte_npu_qos_shaper_entry *se = &ctl->shapers[i];

		seq_printf(m, "  shaper[%u]: if=%s port=%u q=%u rate_kbps=%u applied=%u\n",
			   i, se->ifname, se->port, se->queue,
			   se->rate_kbps, se->applied);
	}
	for (i = 0U; i < ctl->sched_count; ++i) {
		const struct zte_npu_qos_sched_entry *sc = &ctl->scheds[i];

		seq_printf(m, "  sched[%u]: if=%s port=%u strict_q=%u applied=%u\n",
			   i, sc->ifname, sc->port, sc->strict_queue, sc->applied);
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_qos);

static int nnp_dbg_sqm_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv) {
		seq_printf(m, "sqm_dscp_configured=%u dirty64=0x%016llx wan_dl_pipe=%u plcr_meters=%u\n",
			   vpriv->v2_drv->sqm_dscp_configured,
			   (unsigned long long)vpriv->v2_drv->sqm_dscp_dirty64,
			   vpriv->v2_drv->wan_dl_pipe_enabled ? 1U : 0U,
			   vpriv->v2_drv->plcr_meters_configured);
	} else {
		seq_puts(m, "sqm: v2_drv uninitialized\n");
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_sqm);

static int nnp_dbg_flows_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_ft_state *st;
	u32 i, printed = 0U, ddr_printed = 0U;
	u8 rw16[16];

	mutex_lock(&vpriv->base.datapath_lock);
	if (!vpriv->v2_drv) {
		seq_puts(m, "flows: v2_drv uninitialized\n");
		mutex_unlock(&vpriv->base.datapath_lock);
		return 0;
	}
	st = vpriv->v2_ft;
	if (st)
		down_read(&st->topology_rwsem);

	seq_printf(m, "zcam_active=%u quota=%u direct=%u cuckoo=%u collisions=%u ddr_en=%u ddr_tier=%u ddr_chunks=%u/%u ddr_active=%u ddr_sdt=2:%u,3:%u,9:%u,10:%u zcam_victim=%u\n",
		   vpriv->v2_drv->zcam_ledger.total_active,
		   vpriv->v2_drv->zcam_ledger.total_quota_limit,
		   vpriv->v2_drv->zcam_ledger.direct_inserts,
		   vpriv->v2_drv->zcam_ledger.cuckoo_relocations,
		   vpriv->v2_drv->zcam_ledger.collision_exhausted,
		   (st && st->ddr_enabled) ? 1U : 0U,
		   st ? st->ddr_mem_tier : 0U,
		   st ? st->ddr_chunks_allocated : 0U,
		   st ? st->ddr_chunks_max : 0U,
		   (st && st->ddr_enabled) ? READ_ONCE(st->ddr_active) : 0U,
		   (st && st->ddr_enabled) ? READ_ONCE(st->ddr_sdt_active[0]) : 0U,
		   (st && st->ddr_enabled) ? READ_ONCE(st->ddr_sdt_active[1]) : 0U,
		   (st && st->ddr_enabled) ? READ_ONCE(st->ddr_sdt_active[2]) : 0U,
		   (st && st->ddr_enabled) ? READ_ONCE(st->ddr_sdt_active[3]) : 0U,
		   st ? READ_ONCE(st->zcam_victim_active) : 0U);

	if (st && st->ddr_enabled) {
		u32 hw = READ_ONCE(st->ddr_high_water);

		for (i = 0U; i < hw && ddr_printed < 32U; ++i) {
			u32 cid = i >> NNP_DDR_CHUNK_SHIFT;
			const struct nnp_ddr_flow_entry *chunk =
				(cid < NNP_DDR_MAX_CHUNKS) ?
				READ_ONCE(st->ddr_chunks[cid]) : NULL;
			const struct nnp_ddr_flow_entry *e =
				chunk ? &chunk[i & (NNP_DDR_CHUNK_SIZE - 1U)] : NULL;
			bool in_zcam;
			u8 sdt_no;

			if (!e || !(READ_ONCE(e->flags8) & NNP_DDR_F_OCCUPIED))
				continue;
			in_zcam = (e->flags8 & NNP_DDR_F_IN_ZCAM) != 0U;
			sdt_no = e->sdt_no ? e->sdt_no :
				 NNP_SDT2_IPV4_FLOW_SDT_NO;
			if (sdt_no == NNP_SDT2_IPV4_FLOW_SDT_NO ||
			    sdt_no == NNP_SDT10_XLATE46_FLOW_SDT_NO) {
				memset(rw16, 0, sizeof(rw16));
				if (in_zcam) {
					if (st->zcam_victim_keys &&
					    e->ddr_bucket16 < st->zcam_victim_cap)
						memcpy(rw16,
						       st->zcam_victim_keys[e->ddr_bucket16],
						       sizeof(rw16));
				} else {
					u8 way = (u8)((e->flags8 >> NNP_DDR_F_WAY_SHIFT) &
						      NNP_DDR_F_WAY_MASK);

					(void)nnp_se_ddr_unpack_entry(
						vpriv, sdt_no, way,
						e->ddr_bucket16, rw16, 16U,
						NULL, 32U, NULL);
				}
				seq_printf(m,
					   "  ddr[%u]: sdt=%u loc=%s in=%u out=%u nh=%u proto=%u %u.%u.%u.%u:%u->%u.%u.%u.%u:%u cookie=0x%llx\n",
					   i, sdt_no, in_zcam ? "zvic" : "ddr",
					   e->in_port, e->out_port, e->nh_idx9,
					   rw16[0], rw16[15], rw16[14], rw16[13], rw16[12],
					   get_unaligned_le16(rw16 + 6),
					   rw16[11], rw16[10], rw16[9], rw16[8],
					   get_unaligned_le16(rw16 + 4),
					   (unsigned long long)e->cookie);
			} else {
				seq_printf(m,
					   "  ddr[%u]: sdt=%u loc=%s way=%u bkt=%u in=%u out=%u nh=%u cookie=0x%llx\n",
					   i, sdt_no, in_zcam ? "zvic" : "ddr",
					   (unsigned int)((e->flags8 >> NNP_DDR_F_WAY_SHIFT) &
							  NNP_DDR_F_WAY_MASK),
					   e->ddr_bucket16,
					   e->in_port, e->out_port, e->nh_idx9,
					   (unsigned long long)e->cookie);
			}
			ddr_printed++;
		}
	}
	for (i = 0U; i < NNP_MAX_FLOW_TRACK && printed < 64U; ++i) {
		const struct nnp_flow_record *fr =
			&vpriv->v2_drv->zcam_ledger.flows[i];
		if (!fr->occupied)
			continue;
		seq_printf(m, "  flow[%u]: sdt=%u in=%u out=%u nh=%u cookie=0x%llx\n",
			   i, fr->owner_sdt_no, fr->in_port, fr->out_port,
			   fr->nh_idx9, (unsigned long long)fr->cookie);
		printed++;
	}
	if (st)
		up_read(&st->topology_rwsem);
	mutex_unlock(&vpriv->base.datapath_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_flows);

static int nnp_dbg_tm_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_priv *priv = &vpriv->base;
	u32 bmu_free = 0U, qmg_wm = 0U, p;

	if (priv->nppt_base) {
		bmu_free = readl(priv->nppt_base + NNP_BMU_BPPE_CNT) & 0x3fffU;
		qmg_wm = readl(priv->nppt_base + NNP_QMG_WATERMARK);
	}
	seq_printf(m, "bmu_free=%u bmu_total=%u qmg_wm=0x%08x\n",
		   bmu_free, priv->bmu_normal_count, qmg_wm);
	if (priv->nppt_base) {
		seq_printf(m, "ssch_cfg=0x%08x spend=0x%08x fill_time=0x%08x qen=0x%08x/%08x nppt_hz=%lu\n",
			   readl(priv->nppt_base + NNP_SSCH_CFG),
			   readl(priv->nppt_base + NNP_SSCH_SPEND_BYTE),
			   readl(priv->nppt_base + NNP_SSCH_FILL_TIME),
			   readl(priv->nppt_base + NNP_SSCH_QEN0),
			   readl(priv->nppt_base + NNP_SSCH_QEN1),
			   zx279133_nppt_rate_get());
	}
	for (p = 0U; p < NNP_TM_UNI_HW_PORT_MAX; ++p) {
		seq_printf(m, "  uni_port[%u]: port_rate_kbps=%u sp_mask=0x%02x\n",
			   p, priv->ssch_port_rate_kbps[p],
			   priv->ssch_port_sp_mask[p]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_tm);

static int nnp_dbg_wanid_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	u32 i;

	if (!ctl) {
		seq_puts(m, "wanid: uninitialized\n");
		return 0;
	}

	mutex_lock(&g_nnp_ctl_lock);
	seq_printf(m, "wan_enable=%u wan_mask=0x%llx has_pon=%u pon_hw_port=%u count=%u\n",
		   ctl->wan_enable, (unsigned long long)ctl->wan_mask,
		   vpriv->has_pon_hw ? 1U : 0U, vpriv->base.pon_hw_port,
		   ctl->wan_count);
	for (i = 0U; i < ctl->wan_count; ++i)
		seq_printf(m, "  wan[%u]=%s\n", i, ctl->wan_ifnames[i]);
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_wanid);

static int nnp_dbg_woe_show(struct seq_file *m, void *v)
{
	struct nnp_kmod_priv *vpriv = m->private;
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	u32 i;

	if (!ctl) {
		seq_puts(m, "woe: uninitialized\n");
		return 0;
	}

	mutex_lock(&g_nnp_ctl_lock);
	{
		bool wa_en = false;
		u32 wa_peers = 0U;
		const char *ops_name;
		u32 en_val, stas_val;

		nnp_wifi_accel_get_summary(vpriv, &wa_en, &wa_peers);
		if (ctl->woe_ops && ctl->woe_ops->name) {
			ops_name = ctl->woe_ops->name;
			en_val = ctl->woe_enabled ? 1U : 0U;
			stas_val = vpriv->v2_drv ? vpriv->v2_drv->woe_stas_installed : 0U;
		} else if (wa_en) {
			ops_name = "wifi-accel";
			en_val = 1U;
			stas_val = wa_peers;
		} else {
			ops_name = "none";
			en_val = 0U;
			stas_val = vpriv->v2_drv ? vpriv->v2_drv->woe_stas_installed : 0U;
		}
		seq_printf(m, "ops=%s enabled=%u hw_stas=%u\n",
			   ops_name, en_val, stas_val);
	}
	for (i = 0U; i < NNP_CTL_WOE_MAX_VPORTS; ++i) {
		if (!ctl->woe_vports[i].active)
			continue;
		seq_printf(m, "  vport[%u]: if=%s hw_vport=%u bss=%u band=%u\n",
			   i, ctl->woe_vports[i].ifname,
			   ctl->woe_vports[i].hw_vport,
			   ctl->woe_vports[i].bss_idx,
			   ctl->woe_vports[i].band_idx);
	}
	for (i = 0U; i < NNP_CTL_WOE_MAX_STAS; ++i) {
		if (!ctl->woe_stas[i].active)
			continue;
		seq_printf(m, "  sta[%u]: mac=%pM wcid=%u vport=%u ba_mask=0x%02x plcr=%u\n",
			   i, ctl->woe_stas[i].mac, ctl->woe_stas[i].wcid,
			   ctl->woe_stas[i].hw_vport, ctl->woe_stas[i].ba_mask8,
			   ctl->woe_stas[i].dl_plcr_idx);
	}
	mutex_unlock(&g_nnp_ctl_lock);
	nnp_wifi_dbg_dump(vpriv, m);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_woe);

static int nnp_dbg_usb_show(struct seq_file *m, void *v)
{
	struct nnp_ctl_state *ctl = READ_ONCE(g_nnp_ctl);
	u32 i;

	if (!ctl) {
		seq_puts(m, "usb: uninitialized\n");
		return 0;
	}

	mutex_lock(&g_nnp_ctl_lock);
	seq_printf(m, "ops=%s\n",
		   (ctl->usb_ops && ctl->usb_ops->name) ? ctl->usb_ops->name : "none");
	for (i = 0U; i < NNP_CTL_USB_MAX_DEVS; ++i) {
		if (!ctl->usb_devs[i].active)
			continue;
		seq_printf(m, "  dev[%u]: if=%s\n", i, ctl->usb_devs[i].ifname);
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nnp_dbg_usb);

void nnp_ctl_cdev_register_debugfs(struct nnp_kmod_priv *vpriv,
				   struct dentry *dbg_dir)
{
	if (!vpriv || IS_ERR_OR_NULL(dbg_dir))
		return;

	debugfs_create_file("ext_hooks", 0444, dbg_dir, vpriv,
			    &nnp_dbg_ext_hooks_fops);
	debugfs_create_file("pon_status", 0444, dbg_dir, vpriv,
			    &nnp_dbg_pon_status_fops);
	debugfs_create_file("pon_hw_regs", 0444, dbg_dir, vpriv,
			    &nnp_dbg_pon_hw_regs_fops);
	debugfs_create_file("fttr_fdb", 0444, dbg_dir, vpriv,
			    &nnp_dbg_fttr_fdb_fops);
	debugfs_create_file("l2br", 0444, dbg_dir, vpriv,
			    &nnp_dbg_l2br_fops);
	debugfs_create_file("qos", 0444, dbg_dir, vpriv,
			    &nnp_dbg_qos_fops);
	debugfs_create_file("sqm", 0444, dbg_dir, vpriv,
			    &nnp_dbg_sqm_fops);
	debugfs_create_file("flows", 0444, dbg_dir, vpriv,
			    &nnp_dbg_flows_fops);
	debugfs_create_file("tm", 0444, dbg_dir, vpriv,
			    &nnp_dbg_tm_fops);
	debugfs_create_file("wanid", 0444, dbg_dir, vpriv,
			    &nnp_dbg_wanid_fops);
	debugfs_create_file("woe", 0444, dbg_dir, vpriv,
			    &nnp_dbg_woe_fops);
	debugfs_create_file("usb", 0444, dbg_dir, vpriv,
			    &nnp_dbg_usb_fops);
	debugfs_create_file("xlate_flows", 0444, dbg_dir, vpriv,
			    &nnp_dbg_xlate_flows_fops);
}

#else
void nnp_ctl_cdev_register_debugfs(struct nnp_kmod_priv *vpriv,
				   struct dentry *dbg_dir)
{
}
#endif /* CONFIG_DEBUG_FS */

/* =========================================================================
 * Lifecycle: `nnp_ctl_cdev_init` / `nnp_ctl_cdev_exit`
 * ========================================================================= */
int nnp_ctl_cdev_init(struct nnp_kmod_priv *vpriv)
{
	struct nnp_ctl_state *ctl;
	int ret;

	if (!vpriv)
		return -EINVAL;

	ctl = kzalloc(sizeof(*ctl), GFP_KERNEL);
	if (!ctl)
		return -ENOMEM;

	ctl->vpriv = vpriv;
	ctl->miscdev.minor = MISC_DYNAMIC_MINOR;
	ctl->miscdev.name = "nnp";
	ctl->miscdev.fops = &nnp_ctl_fops;
	ctl->miscdev.mode = 0660;

	if (vpriv->has_pon_hw) {
		u8 pon_p = vpriv->base.pon_hw_port ? vpriv->base.pon_hw_port : 6U;

		strscpy(ctl->wan_ifnames[0], "pon", sizeof(ctl->wan_ifnames[0]));
		ctl->wan_count = 1U;
		ctl->wan_enable = 1U;
		if (pon_p < 64U)
			ctl->wan_mask = BIT_ULL(pon_p);
	}

	mutex_lock(&g_nnp_ctl_lock);
	g_nnp_ctl = ctl;
	mutex_unlock(&g_nnp_ctl_lock);

	ret = misc_register(&ctl->miscdev);
	if (ret) {
		mutex_lock(&g_nnp_ctl_lock);
		if (g_nnp_ctl == ctl)
			g_nnp_ctl = NULL;
		mutex_unlock(&g_nnp_ctl_lock);
		kfree(ctl);
		return ret;
	}
	ctl->misc_registered = true;
	return 0;
}

void nnp_ctl_cdev_exit(struct nnp_kmod_priv *vpriv)
{
	struct nnp_ctl_state *ctl;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl || (vpriv && ctl->vpriv != vpriv)) {
		mutex_unlock(&g_nnp_ctl_lock);
		return;
	}
	g_nnp_ctl = NULL;
	mutex_unlock(&g_nnp_ctl_lock);

	if (ctl->misc_registered)
		misc_deregister(&ctl->miscdev);
	kfree(ctl);
}

/* =========================================================================
 * Level-2 Exported External Module APIs: Wi-Fi WOE (`nnp_ext_api.h`)
 * ========================================================================= */
int zte_npu_woe_register(const struct zte_npu_woe_ops *ops)
{
	struct nnp_ctl_state *ctl;

	if (!ops || !ops->name)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	if (ctl->woe_ops && ctl->woe_ops != ops) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -EBUSY;
	}
	ctl->woe_ops = ops;
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_register);

void zte_npu_woe_unregister(const struct zte_npu_woe_ops *ops)
{
	struct nnp_ctl_state *ctl;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (ctl && ctl->woe_ops == ops)
		ctl->woe_ops = NULL;
	mutex_unlock(&g_nnp_ctl_lock);
}
EXPORT_SYMBOL_GPL(zte_npu_woe_unregister);

int zte_npu_woe_set_enable(bool enable)
{
	struct nnp_ctl_state *ctl;
	struct nnp_kmod_priv *vpriv;
	int ret = 0;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl || !ctl->vpriv) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	vpriv = ctl->vpriv;

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
		u64 port_bmap = nnp_ctl_seeded_port_bmap(vpriv->v2_drv);

		ret = nnp_drv_set_feature_ports(vpriv->v2_drv, port_bmap,
						   NNP_FEAT_WOE, enable);
	} else {
		ret = -ENODEV;
	}
	mutex_unlock(&vpriv->base.datapath_lock);

	if (!ret)
		ctl->woe_enabled = enable;
	mutex_unlock(&g_nnp_ctl_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_set_enable);

int zte_npu_woe_vport_add(struct net_device *dev, u8 bss_idx, u8 band_idx)
{
	struct nnp_ctl_state *ctl;
	int slot = -1, empty = -1;
	u32 i;

	if (!dev)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}

	for (i = 0U; i < NNP_CTL_WOE_MAX_VPORTS; ++i) {
		if (ctl->woe_vports[i].active && ctl->woe_vports[i].dev == dev) {
			slot = (int)i;
			break;
		}
		if (!ctl->woe_vports[i].active && empty < 0)
			empty = (int)i;
	}
	if (slot < 0)
		slot = empty;
	if (slot < 0) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENOSPC;
	}

	ctl->woe_vports[slot].active = true;
	ctl->woe_vports[slot].dev = dev;
	ctl->woe_vports[slot].bss_idx = bss_idx;
	ctl->woe_vports[slot].band_idx = band_idx;
	ctl->woe_vports[slot].hw_vport = (band_idx == 0U) ?
		NNP_WOE_VPORT_2G4 : NNP_WOE_VPORT_5G;
	strscpy(ctl->woe_vports[slot].ifname, dev->name,
		sizeof(ctl->woe_vports[slot].ifname));
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_vport_add);

int zte_npu_woe_vport_del(struct net_device *dev)
{
	struct nnp_ctl_state *ctl;
	u32 i;

	if (!dev)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}

	for (i = 0U; i < NNP_CTL_WOE_MAX_VPORTS; ++i) {
		if (ctl->woe_vports[i].active && ctl->woe_vports[i].dev == dev) {
			memset(&ctl->woe_vports[i], 0, sizeof(ctl->woe_vports[i]));
			mutex_unlock(&g_nnp_ctl_lock);
			return 0;
		}
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_vport_del);

int zte_npu_woe_sta_add(const struct zte_npu_woe_sta_cfg *cfg)
{
	struct nnp_ctl_state *ctl;
	struct nnp_kmod_priv *vpriv;
	struct nnp_woe_sta_spec spec;
	int slot = -1, empty = -1, ret;
	u32 i;

	if (!cfg || is_zero_ether_addr(cfg->mac))
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl || !ctl->vpriv) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	vpriv = ctl->vpriv;

	for (i = 0U; i < NNP_CTL_WOE_MAX_STAS; ++i) {
		if (ctl->woe_stas[i].active &&
		    ether_addr_equal(ctl->woe_stas[i].mac, cfg->mac)) {
			slot = (int)i;
			break;
		}
		if (!ctl->woe_stas[i].active && empty < 0)
			empty = (int)i;
	}
	if (slot < 0)
		slot = empty;
	if (slot < 0) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENOSPC;
	}

	memset(&spec, 0, sizeof(spec));
	ether_addr_copy(spec.sta_dmac, cfg->mac);
	spec.woe_vport6 = (cfg->band_idx == 0U) ? NNP_WOE_VPORT_2G4 :
			  (cfg->band_idx == 1U) ? NNP_WOE_VPORT_5G :
						  NNP_WIFI_VPORT_BAND2;
	spec.authorized_8021x = true;
	spec.use_dscp_tid = true;
	spec.default_tid3 = cfg->tid & 7U;
	spec.wcid12 = cfg->wcid ? cfg->wcid : 1U;
	spec.ba_mask8 = (cfg->win_size > 0U) ? (u8)BIT(cfg->tid & 7U) : 0U;
	spec.bss_idx8 = cfg->bss_idx;
	spec.enable_plcr = (cfg->dl_plcr_idx != 0U);
	spec.plcr_meter12 = cfg->dl_plcr_idx & 0x0fffU;

	if (ctl->woe_ops && ctl->woe_ops->name &&
	    strstr(ctl->woe_ops->name, "qca")) {
		const struct nnp_wifi_accel_ops *wops = nnp_wifi_accel_get_ops(NULL);

		if (wops && wops->sta_upsert) {
			struct nnp_wifi_sta_cfg wcfg;

			memset(&wcfg, 0, sizeof(wcfg));
			ether_addr_copy(wcfg.sta_mac, cfg->mac);
			ether_addr_copy(wcfg.mld_mac, cfg->mac);
			wcfg.wcid12 = spec.wcid12;
			wcfg.band_idx = cfg->band_idx < NNP_WIFI_MAX_BANDS ?
					cfg->band_idx : 1U;
			wcfg.bss_idx = cfg->bss_idx;
			wcfg.chip_gen = NNP_WOE_CHIP_QCA32B;
			wcfg.authorized = 1U;
			wcfg.valid_links_mask = (u8)BIT(wcfg.band_idx);
			wcfg.link_wcids12[wcfg.band_idx] = spec.wcid12;
			ret = wops->sta_upsert(&wcfg);
			goto sta_add_done;
		}
	}

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded)
		ret = nnp_drv_woe_sta_upsert(vpriv->v2_drv, &spec);
	else
		ret = -ENODEV;
	mutex_unlock(&vpriv->base.datapath_lock);

sta_add_done:

	if (!ret) {
		ctl->woe_stas[slot].active = true;
		ether_addr_copy(ctl->woe_stas[slot].mac, cfg->mac);
		ctl->woe_stas[slot].wcid = spec.wcid12;
		ctl->woe_stas[slot].bss_idx = cfg->bss_idx;
		ctl->woe_stas[slot].band_idx = cfg->band_idx;
		ctl->woe_stas[slot].hw_vport = spec.woe_vport6;
		ctl->woe_stas[slot].ba_mask8 = spec.ba_mask8;
		ctl->woe_stas[slot].dl_plcr_idx = spec.plcr_meter12;
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_sta_add);

int zte_npu_woe_sta_del(const u8 mac[6])
{
	struct nnp_ctl_state *ctl;
	struct nnp_kmod_priv *vpriv;
	struct nnp_woe_sta_spec spec;
	u32 i;
	int ret;

	if (!mac || is_zero_ether_addr(mac))
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl || !ctl->vpriv) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	vpriv = ctl->vpriv;

	memset(&spec, 0, sizeof(spec));
	ether_addr_copy(spec.sta_dmac, mac);
	spec.woe_vport6 = NNP_WOE_VPORT_2G4;
	spec.wcid12 = 1U;

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded)
		ret = nnp_drv_woe_sta_del(vpriv->v2_drv, &spec);
	else
		ret = -ENODEV;
	mutex_unlock(&vpriv->base.datapath_lock);

	for (i = 0U; i < NNP_CTL_WOE_MAX_STAS; ++i) {
		if (ctl->woe_stas[i].active &&
		    ether_addr_equal(ctl->woe_stas[i].mac, mac))
			memset(&ctl->woe_stas[i], 0, sizeof(ctl->woe_stas[i]));
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_sta_del);

int zte_npu_woe_sta_ba_update(u16 sta_idx, u8 tid, u16 ssn, u16 win_size)
{
	struct nnp_ctl_state *ctl;
	struct nnp_kmod_priv *vpriv;
	u8 tid_bit = (u8)BIT(tid & 7U);
	u8 new_mask = (win_size > 0U) ? tid_bit : 0U;
	bool updated_any = false;
	u32 i;
	int ret = 0;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl || !ctl->vpriv) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	vpriv = ctl->vpriv;

	for (i = 0U; i < NNP_CTL_WOE_MAX_STAS; ++i) {
		if (ctl->woe_stas[i].active && ctl->woe_stas[i].wcid == sta_idx) {
			if (win_size > 0U)
				ctl->woe_stas[i].ba_mask8 |= tid_bit;
			else
				ctl->woe_stas[i].ba_mask8 &= ~tid_bit;
			new_mask = ctl->woe_stas[i].ba_mask8;
			break;
		}
	}

	mutex_lock(&vpriv->base.datapath_lock);
	if (vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
		struct nnp_driver *drv = vpriv->v2_drv;

		for (i = 1U; i <= NNP_MAX_NH_INDEX; ++i) {
			if (drv->zcam_ledger.nh_slots[i].valid &&
			    drv->zcam_ledger.nh_slots[i].spec.woe_routed &&
			    drv->zcam_ledger.nh_slots[i].spec.woe_wcid12 == sta_idx) {
				u8 mask = drv->zcam_ledger.nh_slots[i].spec.woe_ba_mask8;

				if (win_size > 0U)
					mask |= tid_bit;
				else
					mask &= ~tid_bit;
				ret = nnp_drv_woe_update_nh_ba_mask(drv, (u16)i, mask);
				if (ret)
					break;
				updated_any = true;
			}
		}
		if (!ret && !updated_any && sta_idx > 0U &&
		    sta_idx <= NNP_MAX_NH_INDEX &&
		    drv->zcam_ledger.nh_slots[sta_idx].valid) {
			ret = nnp_drv_woe_update_nh_ba_mask(drv, sta_idx, new_mask);
		}
	} else {
		ret = -ENODEV;
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_nnp_ctl_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(zte_npu_woe_sta_ba_update);

/* =========================================================================
 * Level-2 Exported External Module APIs: USB WAN (`nnp_ext_api.h`)
 * ========================================================================= */
int zte_npu_usb_register(const struct zte_npu_usb_ops *ops)
{
	struct nnp_ctl_state *ctl;

	if (!ops || !ops->name)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}
	if (ctl->usb_ops && ctl->usb_ops != ops) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -EBUSY;
	}
	ctl->usb_ops = ops;
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_npu_usb_register);

void zte_npu_usb_unregister(const struct zte_npu_usb_ops *ops)
{
	struct nnp_ctl_state *ctl;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (ctl && ctl->usb_ops == ops)
		ctl->usb_ops = NULL;
	mutex_unlock(&g_nnp_ctl_lock);
}
EXPORT_SYMBOL_GPL(zte_npu_usb_unregister);

int zte_npu_usb_dev_attach(struct net_device *dev)
{
	struct nnp_ctl_state *ctl;
	int slot = -1, empty = -1;
	u32 i;

	if (!dev)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}

	for (i = 0U; i < NNP_CTL_USB_MAX_DEVS; ++i) {
		if (ctl->usb_devs[i].active && ctl->usb_devs[i].dev == dev) {
			slot = (int)i;
			break;
		}
		if (!ctl->usb_devs[i].active && empty < 0)
			empty = (int)i;
	}
	if (slot < 0)
		slot = empty;
	if (slot < 0) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENOSPC;
	}

	ctl->usb_devs[slot].active = true;
	ctl->usb_devs[slot].dev = dev;
	strscpy(ctl->usb_devs[slot].ifname, dev->name,
		sizeof(ctl->usb_devs[slot].ifname));
	mutex_unlock(&g_nnp_ctl_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(zte_npu_usb_dev_attach);

int zte_npu_usb_dev_detach(struct net_device *dev)
{
	struct nnp_ctl_state *ctl;
	u32 i;

	if (!dev)
		return -EINVAL;

	mutex_lock(&g_nnp_ctl_lock);
	ctl = g_nnp_ctl;
	if (!ctl) {
		mutex_unlock(&g_nnp_ctl_lock);
		return -ENODEV;
	}

	for (i = 0U; i < NNP_CTL_USB_MAX_DEVS; ++i) {
		if (ctl->usb_devs[i].active && ctl->usb_devs[i].dev == dev) {
			memset(&ctl->usb_devs[i], 0, sizeof(ctl->usb_devs[i]));
			mutex_unlock(&g_nnp_ctl_lock);
			return 0;
		}
	}
	mutex_unlock(&g_nnp_ctl_lock);
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(zte_npu_usb_dev_detach);
