/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Internal coordination prototypes between `znpb_v2_kmod.c`,
 * `znpb_v2_ext_hooks.c`, `znpb_v2_ctl_cdev.c`, and `znpb_v2_xlate_offload.c`.
 */
#ifndef __ZNPB_V2_EXT_INTERNAL_H__
#define __ZNPB_V2_EXT_INTERNAL_H__

#include <linux/types.h>
#include "zte_npu_ext_api.h"

#define ZNPB_V2_HAS_XLATE_OFFLOAD 1

struct dentry;
struct seq_file;
struct znpb_v2_kmod_priv;
struct zte_npu_v2_ext_hook_req;

#define ZV2_PPU_ENC_JMP(target_pc) \
	((0x0108ULL << 48) | (((u64)(target_pc) & 0xffffULL) << 31) | \
	 (((u64)(target_pc) & 0xffffULL) << 15) | 0x0520ULL)

/* znpb_v2_ext_hooks.c */
int zv2_ext_hooks_init(struct znpb_v2_kmod_priv *vpriv);
void zv2_ext_hooks_exit(struct znpb_v2_kmod_priv *vpriv);
int zv2_ext_hooks_sync_manifest(struct znpb_v2_kmod_priv *vpriv);
int zv2_ext_hooks_ioctl(struct znpb_v2_kmod_priv *vpriv,
			struct zte_npu_v2_ext_hook_req *req);
int zv2_ext_hooks_debugfs_show(struct seq_file *m, void *v);
void zv2_ext_hooks_get_summary(struct znpb_v2_kmod_priv *vpriv,
			       u16 hook_pc[3], u16 hook_ret_pc[3],
			       u16 *pool_start, u16 *pool_end,
			       u16 *free_slots);

/* znpb_v2_ctl_cdev.c */
int zv2_ctl_cdev_init(struct znpb_v2_kmod_priv *vpriv);
void zv2_ctl_cdev_exit(struct znpb_v2_kmod_priv *vpriv);
void zv2_ctl_cdev_register_debugfs(struct znpb_v2_kmod_priv *vpriv,
				   struct dentry *dbg_dir);

/* znpb_v2_wifi_accel.c */
int zv2_wifi_accel_init(struct znpb_v2_kmod_priv *vpriv);
void zv2_wifi_accel_exit(struct znpb_v2_kmod_priv *vpriv);
void zv2_wifi_accel_on_fw_reload(struct znpb_v2_kmod_priv *vpriv);
bool zv2_wifi_vport_rx_offload_enabled(const struct znpb_v2_kmod_priv *vpriv,
				       u8 band_idx, u8 *out_hw_port);
bool zv2_wifi_resolve_netdev_vport(const struct znpb_v2_kmod_priv *vpriv,
				   const struct net_device *dev,
				   u8 *out_band_idx, u8 *out_hw_port,
				   bool *out_rx_offload_en);
int zv2_wifi_ft_setup_tc(struct znpb_v2_kmod_priv *vpriv,
			 struct net_device *dev, u32 tc_type, void *type_data);
void zv2_flow_offload_flush_wifi_peer_locked(struct znpb_v2_kmod_priv *vpriv,
					     u16 wcid12, const u8 sta_mac[6],
					     const u8 mld_mac[6], bool is_mlo);
int zv2_wifi_lookup_peer_mlo_ext(const struct znpb_v2_kmod_priv *vpriv,
				 const u8 dmac[6], u16 fallback_wcid12,
				 u8 fallback_band, u8 fallback_bss,
				 u8 *out_pri_vport6, u16 *out_pri_wcid12,
				 u8 *out_pri_bss6, u8 *out_ba_mask8,
				 u32 *out_mlo_ext32);
struct net_device *zv2_wifi_ndev_for_vport_rcu(const struct znpb_v2_kmod_priv *vpriv,
					       u8 hw_port);
struct net_device *zv2_wifi_ndev_for_tx_warmup_rcu(const struct znpb_v2_kmod_priv *vpriv,
						   u32 idm_meta3);
int zv2_wifi_rx_punt_deliver(struct znpb_v2_kmod_priv *vpriv, u8 hw_port,
			     struct sk_buff *skb);
bool zv2_wifi_rx_punt_active(const struct znpb_v2_kmod_priv *vpriv);
bool zv2_wifi_132_rx_pass2_active(const struct znpb_v2_kmod_priv *vpriv);
void zv2_wifi_set_132_rx_pass2_active(struct znpb_v2_kmod_priv *vpriv,
				      bool active);
u8 zv2_wifi_132_rx_vport_for_band(const struct znpb_v2_kmod_priv *vpriv,
				  u8 band_idx);
void zv2_wifi_dbg_record_rx(struct znpb_v2_kmod_priv *vpriv, u8 q, u32 w1,
			    u32 m3, const void *pkt, u16 len);
struct seq_file;
void zv2_wifi_dbg_dump(const struct znpb_v2_kmod_priv *vpriv, struct seq_file *m);

/* znpb_v2_xlate_offload.c (ABI 2.4 NAT46/NAT64 Cross-AF Control Plane) */
int zv2_xlate_offload_init(struct znpb_v2_kmod_priv *vpriv);
void zv2_xlate_offload_exit(struct znpb_v2_kmod_priv *vpriv);
void zv2_xlate_offload_on_fw_reload(struct znpb_v2_kmod_priv *vpriv);
long zv2_xlate_offload_flow_op_ioctl(struct znpb_v2_kmod_priv *vpriv,
				     void __user *argp);
long zv2_xlate_offload_stats_ioctl(struct znpb_v2_kmod_priv *vpriv,
				   void __user *argp);
int zv2_xlate_offload_debugfs_show(struct seq_file *m, void *v);

#endif /* __ZNPB_V2_EXT_INTERNAL_H__ */
