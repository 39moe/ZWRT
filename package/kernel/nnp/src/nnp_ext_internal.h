/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal coordination prototypes between `nnp_kmod.c`,
 * `nnp_ext_hooks.c`, `nnp_ctl_cdev.c`, and `nnp_xlate_offload.c`.
 */
#ifndef __NNP_EXT_INTERNAL_H__
#define __NNP_EXT_INTERNAL_H__

#include <linux/types.h>
#include "nnp_ext_api.h"

#define NNP_HAS_XLATE_OFFLOAD 1

struct dentry;
struct seq_file;
struct nnp_kmod_priv;
struct nnp_ext_hook_req;

#define NNP_PPU_ENC_JMP(target_pc) \
	((0x0108ULL << 48) | (((u64)(target_pc) & 0xffffULL) << 31) | \
	 (((u64)(target_pc) & 0xffffULL) << 15) | 0x0520ULL)

/* nnp_ext_hooks.c */
int nnp_ext_hooks_init(struct nnp_kmod_priv *vpriv);
void nnp_ext_hooks_exit(struct nnp_kmod_priv *vpriv);
int nnp_ext_hooks_sync_manifest(struct nnp_kmod_priv *vpriv);
int nnp_ext_hooks_ioctl(struct nnp_kmod_priv *vpriv,
			struct nnp_ext_hook_req *req);
int nnp_ext_hooks_debugfs_show(struct seq_file *m, void *v);
void nnp_ext_hooks_get_summary(struct nnp_kmod_priv *vpriv,
			       u16 hook_pc[3], u16 hook_ret_pc[3],
			       u16 *pool_start, u16 *pool_end,
			       u16 *free_slots);

/* nnp_ctl_cdev.c */
int nnp_ctl_cdev_init(struct nnp_kmod_priv *vpriv);
void nnp_ctl_cdev_exit(struct nnp_kmod_priv *vpriv);
void nnp_ctl_cdev_register_debugfs(struct nnp_kmod_priv *vpriv,
				   struct dentry *dbg_dir);

/* nnp_wifi_accel.c */
int nnp_wifi_accel_init(struct nnp_kmod_priv *vpriv);
void nnp_wifi_accel_exit(struct nnp_kmod_priv *vpriv);
void nnp_wifi_accel_on_fw_reload(struct nnp_kmod_priv *vpriv);
bool nnp_wifi_vport_rx_offload_enabled(const struct nnp_kmod_priv *vpriv,
				       u8 band_idx, u8 *out_hw_port);
bool nnp_wifi_resolve_netdev_vport(const struct nnp_kmod_priv *vpriv,
				   const struct net_device *dev,
				   u8 *out_band_idx, u8 *out_hw_port,
				   bool *out_rx_offload_en);
int nnp_wifi_ft_setup_tc(struct nnp_kmod_priv *vpriv,
			 struct net_device *dev, u32 tc_type, void *type_data);
void nnp_wifi_notify_bridge_event(int primary_br_ifindex);
void nnp_kmod_sync_l2_bridge_ports_locked(struct nnp_kmod_priv *vpriv);
void nnp_l2_fdb_evict_mac_locked(struct nnp_kmod_priv *vpriv,
				 const u8 *dmac, u16 vid12);
void nnp_wifi_sync_l2_bridge_vports_locked(struct nnp_kmod_priv *vpriv,
					   int primary_br_ifindex);
void nnp_flow_offload_flush_wifi_peer_locked(struct nnp_kmod_priv *vpriv,
					     u16 wcid12, const u8 sta_mac[6],
					     const u8 mld_mac[6], bool is_mlo);
u32 nnp_flow_offload_demote_wifi_peer_locked(struct nnp_kmod_priv *vpriv,
					     u16 wcid12, const u8 sta_mac[6],
					     const u8 mld_mac[6], bool is_mlo);
void nnp_flow_offload_count_wifi_flows_locked(const struct nnp_kmod_priv *vpriv,
					      u32 *out_ul, u32 *out_dl);
int nnp_wifi_check_flow_gate(const struct nnp_kmod_priv *vpriv,
			     const u8 *sta_mac, bool is_egress,
			     u8 fallback_band, u16 req_vid12,
			     u8 l4_proto, u16 sport, u16 dport,
			     u8 *out_pri_vport6, u16 *out_pri_wcid12,
			     u8 *out_pri_bss6, u8 *out_ba_mask8,
			     u32 *out_mlo_ext32);
u16 nnp_wifi_lookup_wcid_by_mac(const struct nnp_kmod_priv *vpriv,
				const u8 sta_mac[6]);
int nnp_wifi_lookup_peer_mlo_ext(const struct nnp_kmod_priv *vpriv,
				 const u8 dmac[6], u16 fallback_wcid12,
				 u8 fallback_band, u8 fallback_bss,
				 u16 req_vid12,
				 u8 *out_pri_vport6, u16 *out_pri_wcid12,
				 u8 *out_pri_bss6, u8 *out_ba_mask8,
				 u32 *out_mlo_ext32);
struct net_device *nnp_wifi_ndev_for_vport_rcu(const struct nnp_kmod_priv *vpriv,
					       u8 hw_port);
struct net_device *nnp_wifi_ndev_for_rx_rcu(const struct nnp_kmod_priv *vpriv,
					    u8 hw_port, const u8 *src_mac);
struct net_device *nnp_wifi_ndev_for_tx_warmup_rcu(const struct nnp_kmod_priv *vpriv,
						   u32 idm_meta3);
int nnp_wifi_rx_punt_deliver(struct nnp_kmod_priv *vpriv, u8 hw_port,
			     struct sk_buff *skb);
bool nnp_wifi_rx_punt_active(const struct nnp_kmod_priv *vpriv);
bool nnp_wifi_132_rx_pass2_active(const struct nnp_kmod_priv *vpriv);
void nnp_wifi_set_132_rx_pass2_active(struct nnp_kmod_priv *vpriv,
				      bool active);
u8 nnp_wifi_132_rx_vport_for_band(const struct nnp_kmod_priv *vpriv,
				  u8 band_idx);
void nnp_wifi_dbg_record_rx(struct nnp_kmod_priv *vpriv, u8 q, u32 w1,
			    u32 m3, const void *pkt, u16 len);
struct seq_file;
void nnp_wifi_accel_get_summary(const struct nnp_kmod_priv *vpriv,
				bool *enabled, u32 *peers);
void nnp_wifi_dbg_dump(const struct nnp_kmod_priv *vpriv, struct seq_file *m);

/* nnp_xlate_offload.c (ABI 2.4 NAT46/NAT64 Cross-AF Control Plane) */
int nnp_xlate_offload_init(struct nnp_kmod_priv *vpriv);
void nnp_xlate_offload_exit(struct nnp_kmod_priv *vpriv);
void nnp_xlate_offload_on_fw_reload(struct nnp_kmod_priv *vpriv);
long nnp_xlate_offload_flow_op_ioctl(struct nnp_kmod_priv *vpriv,
				     void __user *argp);
long nnp_xlate_offload_stats_ioctl(struct nnp_kmod_priv *vpriv,
				   void __user *argp);
int nnp_xlate_offload_debugfs_show(struct seq_file *m, void *v);

#endif /* __NNP_EXT_INTERNAL_H__ */
