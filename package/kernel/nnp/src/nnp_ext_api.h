/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * ZWRT Unified NNP NPU External Module & Dynamic Hook API (`nnp_ext_api.h`)
 *
 * Level 2 optional packages (`kmod-zte-npu-woe-mt76`, `kmod-zte-npu-woe-qca`,
 * `kmod-zte-npu-usb`, and dynamic PPU mini-function extensions) bind strictly
 * through these exported callbacks, with zero dependency on `patches-7.3/` and
 * zero circular dependency on core `nnp.ko`.
 */
#ifndef _NNP_EXT_API_H
#define _NNP_EXT_API_H

#include <linux/types.h>

struct net_device;
struct sk_buff;

/* =========================================================================
 * 1. Controlled PPU Dynamic Extension Hooks (`PC [4096..8176)`, 5..50 slots)
 * ========================================================================= */
enum zte_npu_ext_hook_id {
	ZTE_NPU_HOOK_INGRESS_RAW = 0,
	ZTE_NPU_HOOK_POST_L3     = 1,
	ZTE_NPU_HOOK_PRE_EGRESS  = 2,
	ZTE_NPU_HOOK_MAX         = 3,
};

#define ZTE_NPU_EXT_MIN_SLOTS          5U
#define ZTE_NPU_EXT_MAX_SLOTS          50U
#define ZTE_NPU_EXT_SPA_PROG_MAX_SLOTS 256U
#define ZTE_NPU_EXT_POOL_START         4096U
#define ZTE_NPU_EXT_POOL_END           8176U

int zte_npu_ext_hook_register(enum zte_npu_ext_hook_id hook_id,
			      const char *name,
			      const u64 *words,
			      u16 slot_count,
			      u32 *out_handle);
int zte_npu_ext_hook_unregister(u32 handle);

struct zte_npu_ext_spa_prog_desc {
	const char *name;
	const u64  *words;
	u16         slot_count;
	u16         pad0;
	u64         pass1_ports_mask; /* restricted to WOE ports 49..54 */
	u64         pass2_ports_mask; /* restricted to RX vports 16..47 */
	u16        *out_alloc_pc;
	u16        *out_pass2_entry_pc;
};

int zte_npu_ext_spa_prog_register(const struct zte_npu_ext_spa_prog_desc *desc,
				  u32 *out_handle);
int zte_npu_ext_spa_prog_unregister(u32 handle);

/* =========================================================================
 * 2. Optional Wi-Fi WOE Layer (`SDT 0` bit 10 gate + `SDT 12` STA/BA)
 * ========================================================================= */
struct zte_npu_woe_sta_cfg {
	u8  mac[6];
	u16 wcid;
	u8  bss_idx;
	u8  band_idx;
	u8  tid;
	u8  flags;
	u16 ssn;
	u16 win_size;
	u16 dl_plcr_idx;
	u16 reserved;
};

struct zte_npu_woe_ops {
	const char *name;
	int (*rx_punt_cb)(struct sk_buff *skb, u8 cpu_q, u32 meta3, void *ctx);
	int (*addba_punt_cb)(const u8 mac[6], u8 tid, u16 ssn, void *ctx);
	void *ctx;
};

int zte_npu_woe_register(const struct zte_npu_woe_ops *ops);
void zte_npu_woe_unregister(const struct zte_npu_woe_ops *ops);
int zte_npu_woe_set_enable(bool enable);
int zte_npu_woe_vport_add(struct net_device *dev, u8 bss_idx, u8 band_idx);
int zte_npu_woe_vport_del(struct net_device *dev);
int zte_npu_woe_sta_add(const struct zte_npu_woe_sta_cfg *cfg);
int zte_npu_woe_sta_del(const u8 mac[6]);
int zte_npu_woe_sta_ba_update(u16 sta_idx, u8 tid, u16 ssn, u16 win_size);

/* =========================================================================
 * 3. Optional USB WAN Offload Layer (`kmod-zte-npu-usb`)
 * ========================================================================= */
struct zte_npu_usb_ops {
	const char *name;
	int (*tx_enqueue_cb)(struct sk_buff *skb, struct net_device *dev, void *ctx);
	void *ctx;
};

int zte_npu_usb_register(const struct zte_npu_usb_ops *ops);
void zte_npu_usb_unregister(const struct zte_npu_usb_ops *ops);
int zte_npu_usb_dev_attach(struct net_device *dev);
int zte_npu_usb_dev_detach(struct net_device *dev);

/* =========================================================================
 * 4. Standard Wi-Fi 6 / Wi-Fi 7 (802.11be EHT + MLO) Hardware Acceleration
 *    Narrow 6-Function Datapath Interface (`kmod-zte-nnp-wed` <-> `nnp`)
 *    Zero C bitfields (`FG-030`), full 12-bit `wcid12`, 0-ERAM MLO ext32.
 * ========================================================================= */
#define NNP_WIFI_VPORT_BAND0		49U
#define NNP_WIFI_VPORT_BAND1		50U
#define NNP_WIFI_VPORT_BAND2		51U
#define NNP_WIFI_MAX_BANDS		3U
#define NNP_WIFI_MAX_MLO_LINKS		3U
#define NNP_WIFI_MAX_WCID		4096U
#define NNP_WIFI_MAX_HW_BAIDS		32U

/* Chip generation codes carried in `SPA[49..54]` & `woe_mlo_ext32[29:28]` */
#define NNP_WOE_CHIP_CONNAC2		0U /* MT7915/7916 (+24B MT_RXD, 10b/12b) */
#define NNP_WOE_CHIP_CONNAC3		1U /* MT7993/7992/7996 (+32B MT_RXD, 12b, MLO) */
#define NNP_WOE_CHIP_QCA32B		2U /* Reserved QCN9224/6224 32B TCL3/REO8 */

/*
 * `SDT 4.w6` (`r38`) & `SDT 12.w3` (`r35`) in-place 31-bit MLO extension word
 * (`woe_mlo_ext32`): bit[31] MUST remain 0 (ZCAM valid data-word invariant).
 */
#define NNP_WOE_MLO_SEC_WCID12_MASK	0x00000fffU /* [11:0]  0..4095 */
#define NNP_WOE_MLO_SEC_BAND2_SHIFT	12U         /* [13:12] 0=p49, 1=p50, 2=p51 */
#define NNP_WOE_MLO_SEC_BSS6_SHIFT	14U         /* [19:14] 0..63 */
#define NNP_WOE_MLO_TID_MASK8_SHIFT	20U         /* [27:20] per-TID steer mask */
#define NNP_WOE_CHIP_GEN2_SHIFT		28U         /* [29:28] 0=C2, 1=C3, 2=QCA32B */
#define NNP_WOE_MLO_SEC_VALID_BIT	(1U << 30)  /* [30]    secondary link live */

static inline u32 nnp_woe_pack_mlo_ext32(bool sec_valid, u8 chip_gen2,
					 u8 tid_mask8, u8 sec_bss6,
					 u8 sec_band2, u16 sec_wcid12)
{
	u32 w = ((u32)(chip_gen2 & 0x3U) << NNP_WOE_CHIP_GEN2_SHIFT);

	if (sec_valid) {
		w |= NNP_WOE_MLO_SEC_VALID_BIT |
		     ((u32)tid_mask8 << NNP_WOE_MLO_TID_MASK8_SHIFT) |
		     ((u32)(sec_bss6 & 0x3fU) << NNP_WOE_MLO_SEC_BSS6_SHIFT) |
		     ((u32)(sec_band2 & 0x3U) << NNP_WOE_MLO_SEC_BAND2_SHIFT) |
		     ((u32)sec_wcid12 & NNP_WOE_MLO_SEC_WCID12_MASK);
	}
	return w & 0x7fffffffU;
}

struct nnp_wifi_sta_cfg {
	u8  sta_mac[6];
	u8  mld_mac[6];
	u16 wcid12;
	u16 bss_vid12;
	u8  band_idx;
	u8  bss_idx;
	u8  chip_gen;
	u8  authorized;
	u8  is_mlo;
	u8  ap_isolation;
	u8  bridge_punt_cpu;
	u8  remove;
	u8  ba_tx_mask8;
	u8  enable_plcr;
	u16 plcr_meter12;
	u16 mld_group10;
	u8  sec_valid;
	u8  sec_band2;
	u8  sec_bss6;
	u8  tid_steer_mask8;
	u16 sec_wcid12;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u8  valid_links_mask;
	u8  pad0;
	int vap_ifindex;
};

struct nnp_wifi_mlo_links {
	u16 pri_wcid12;
	u8  pri_vport6;
	u8  pri_band2;
	u8  pri_bss6;
	u8  sec_valid;
	u16 sec_wcid12;
	u8  sec_band2;
	u8  sec_bss6;
	u8  tid_steer_mask;
	u8  chip_gen;
};

enum nnp_wifi_rx_ba_op {
	NNP_WIFI_RX_BA_SETUP    = 0,
	NNP_WIFI_RX_BA_BAR_SSN  = 1,
	NNP_WIFI_RX_BA_TEARDOWN = 2,
};

struct nnp_wifi_rx_ba_req {
	u32 op; /* enum nnp_wifi_rx_ba_op */
	u16 primary_wcid12;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u8  num_links;
	u8  tid3;
	u16 ssn12;
	u16 win_size;
	u8  is_mlo_shared;
	u8  out_baid;
	u8  evicted;
	u8  evicted_tid3;
	u16 evicted_wcid12;
};

struct nnp_wifi_hw_cfg {
	u8  desc_mode; /* 0 = MTK 76B (Connac2/3), 1 = QCA 32B (TCL3/REO8) */
	u8  num_bands; /* 1..3 */
	u8  rx_offload_en;
	u8  band_ring_idx[NNP_WIFI_MAX_BANDS]; /* 133: {0, 2, 4}; 132: {0, 1, 0} */
	u32 tx_buf_ring_phys[NNP_WIFI_MAX_BANDS];
	u16 tx_buf_ring_depth[NNP_WIFI_MAX_BANDS];
	u16 tx_buf_max_len;
	u32 reorder_ddr_phys;
	u32 reorder_ba_stride;
	u8  reorder_num_baids;
	u8  chip_gen; /* NNP_WOE_CHIP_CONNAC2 / CONNAC3 / QCA32B */
	u16 tu_aging_single;
	u16 tu_aging_mlo;
};

/* Strict 6-function vendor-neutral NNP Wi-Fi acceleration ops table */
struct nnp_wifi_accel_ops {
	int (*register_vport)(u8 band_idx, u8 chip_gen,
			      struct net_device *netdev,
			      bool rx_offload_en, u8 *out_hw_port);
	int (*sta_upsert)(const struct nnp_wifi_sta_cfg *cfg);
	int (*sta_mlo_update)(const u8 mld_mac[6],
			      const struct nnp_wifi_mlo_links *links);
	int (*tx_ba_set)(u16 wcid12, u8 tid3, bool operational);
	int (*rx_ba_cmd)(struct nnp_wifi_rx_ba_req *req);
	int (*tm_free_ring_poll)(u8 band_idx, u32 *out_pas, u32 budget);
};

const struct nnp_wifi_accel_ops *nnp_wifi_accel_get_ops(bool *out_is_zx279132);

int nnp_wifi_register_vport(u8 band_idx, u8 chip_gen,
			    struct net_device *netdev,
			    bool rx_offload_en, u8 *out_hw_port);
int nnp_wifi_sta_upsert(const struct nnp_wifi_sta_cfg *cfg);
int nnp_wifi_sta_mlo_update(const u8 mld_mac[6],
			    const struct nnp_wifi_mlo_links *links);
int nnp_wifi_tx_ba_set(u16 wcid12, u8 tid3, bool operational);
int nnp_wifi_rx_ba_cmd(struct nnp_wifi_rx_ba_req *req);
int nnp_wifi_tm_free_ring_poll(u8 band_idx, u32 *out_pas, u32 budget);

struct nnp_wifi_ba_dump_entry {
	u8  baid;
	u8  in_use;
	u8  is_mlo_shared;
	u8  tid3;
	u8  win_code3;
	u8  num_links;
	u16 primary_wcid12;
	u16 ssn12;
	u16 win_size;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u16 pad0;
};

/* Companion NPPT / IDM / TM / 0x18000 Reorder bridge owned by nnp */
int nnp_wifi_hw_datapath_config(const struct nnp_wifi_hw_cfg *cfg, bool enable);
int nnp_wifi_hw_bp_reset_band(u8 band_idx, u16 rptr_target, u32 refill_count);
int nnp_wifi_hw_bp_push_doorbell(u8 band_idx, u32 pushed_count);
int nnp_wifi_hw_tx_band_drop(u8 band_idx, bool drop);
int nnp_wifi_hw_reorder_flush_all(void);
u32 nnp_wifi_hw_reorder_read_en_reg(void);
int nnp_wifi_dump_ba_table(struct nnp_wifi_ba_dump_entry *out, u32 max_entries,
			   u32 *out_en_reg, u32 *out_tu_reg, u32 *out_sta_bmap);
int nnp_wifi_flow_setup_tc(u8 band_idx, u8 chip_gen,
			   struct net_device *netdev, bool rx_offload_en,
			   u32 tc_type, void *type_data);

/* Direct nf_flow_table -> NPU Wi-Fi dynamic PS/TWT/weak-link fallback & telemetry */
#define NNP_WIFI_FB_PS			(1U << 0)
#define NNP_WIFI_FB_TWT			(1U << 1)
#define NNP_WIFI_FB_WEAK_LINK		(1U << 2)

struct nnp_wifi_flow_telemetry {
	u32 active_ul_flows;
	u32 active_dl_flows;
	u64 gate_eagain_cnt;
	u64 gate_eopnotsupp_cnt;
	u64 gate_ctrl_udp_cnt;
	u64 ps_demote_events;
	u64 ps_demote_flows;
};

void nnp_wifi_sta_set_fallback(u16 wcid12, u8 fb_flags);
void nnp_wifi_get_flow_telemetry(struct nnp_wifi_flow_telemetry *out);

/* Raw 802.11 (`WRXE` 0x57525845) & ZX132 0x62/0x63/BIT(29) Q11 RX punt bridge */
#define NNP_WIFI_132_RX_VPORT_BASE	16U
#define NNP_WIFI_RX_PUNT_CB_MAGIC	0x5A57504DU /* "ZWPM" */

struct nnp_wifi_rx_punt_meta {
	u32 magic;
	u32 w1;
	u32 m0;
	u32 m3;
	u8  cpu_q;
	u8  pad[3];
};

typedef int (*nnp_wifi_rx_punt_cb_t)(u8 hw_vport, struct sk_buff *skb, void *ctx);
int nnp_wifi_register_rx_punt_cb(nnp_wifi_rx_punt_cb_t cb, void *ctx);
void nnp_wifi_unregister_rx_punt_cb(nnp_wifi_rx_punt_cb_t cb);
typedef void (*nnp_wifi_bridge_event_cb_t)(int primary_br_ifindex);
int nnp_wifi_register_bridge_event_cb(nnp_wifi_bridge_event_cb_t cb);
void nnp_wifi_unregister_bridge_event_cb(nnp_wifi_bridge_event_cb_t cb);
int nnp_wifi_get_primary_br_ifindex(void);

/* Wave-2 modular WOE PLCR (meters 520..647), L2 FDB touch, wired QoS/Pause pressure */
struct nnp_wifi_wired_pressure {
	u32 bmu_free;
	u32 bmu_total;
	u32 qmg_wm;
	u8  tx_pause;
	u8  rx_pause;
	u8  pressure_level;	/* 0=none, 1=moderate, 2=high */
	u8  pad0;
};

int nnp_wifi_sta_set_plcr(u16 wcid12, u32 kbps, u32 burst_ms);
void nnp_wifi_sta_plcr_reset_all(void);
int nnp_wifi_l2_fdb_touch(const u8 mac[6]);
int nnp_wifi_get_wired_pressure(struct nnp_wifi_wired_pressure *out);

#endif /* _NNP_EXT_API_H */
