/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zte_nnp_woe_core.h — Internal State, Static DDR Ledger, BAR0 Bus-Address
 * Contract, Token/Slab Conservation Ledgers (`EQ2`, `EQ3`) & Multi-Band Context
 * for `kmod-zte-nnp-wed` (`v3.0`).
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#ifndef _ZTE_NNP_WOE_CORE_H
#define _ZTE_NNP_WOE_CORE_H

#include <linux/atomic.h>
#include <linux/dcache.h>
#include <linux/device.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/soc/mediatek/mtk_wed.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <nnp_ext_api.h>
#include "zte_nnp_woe_provider.h"
#include "zte_nnp_woe_regs.h"

#define ZTE_NNP_WOE_MAX_BANDS		3U
#define ZTE_NNP_WOE_OWNER_TAG_LEN	32U
#define ZTE_WOE_RX_PEND_BATCH		32U
#define ZTE_WOE_RX_PEND_FLUSH_TH	16U
#ifndef ZTE_NNP_WOE_UNMAPPED_BAND
#define ZTE_NNP_WOE_UNMAPPED_BAND	0xffU
#endif

/* 4-State per-token lifecycle (`EQ2`: free + inflight + quarantined == token_count) */
enum zte_nnp_tok_state {
	ZTE_TOK_FREE            = 0,
	ZTE_TOK_INFLIGHT_WFDMA  = 1, /* TKPLA harvested, waiting for Host TXFREE */
	ZTE_TOK_DEFERRED_TXFREE = 2, /* Out-of-order TXFREE arrived before TKPLA */
	ZTE_TOK_QUARANTINED     = 3, /* Isolated during SER recovery */
};

/* 4-State per-RX-slab-slot lifecycle (`EQ3`: in_ring + in_ppu_or_ba + free == 4032) */
enum zte_nnp_rx_slot_state {
	ZTE_RX_SLOT_FREE_POOL   = 0, /* Held in software free stack ready to seed WFDMA */
	ZTE_RX_SLOT_IN_WFDMA    = 1, /* Seeded into WFDMA RX4/RX5 ring */
	ZTE_RX_SLOT_IN_PPU_BA   = 2, /* Consumed by WOE -> PPU / 0x18000 BA reorder */
	ZTE_RX_SLOT_QUARANTINED = 3, /* Chunk marked draining after SER */
};

struct zte_nnp_woe_band_rings {
	u32 tx_pool_pa;
	u32 tx_pool_bytes;
	u32 buf_ring_pa;
	u32 tok_ring_pa;
	u32 cpu_dmad_pa;
	u32 ext_dmad_pa;
	u32 txd_ring_pa;
	u32 txwi_bounce_pa;
	u32 wfdma_tx_dmad_pa;
	u32 wfdma_rx_desc_pa;
	void __iomem *tx_pool_va;
	void __iomem *buf_ring_va;
	void __iomem *tok_ring_va;
	void __iomem *cpu_dmad_va;
	void __iomem *ext_dmad_va;
	void __iomem *txd_ring_va;
	void __iomem *txwi_bounce_va;
	void __iomem *wfdma_tx_dmad_va;
	void __iomem *wfdma_rx_desc_va;
};

struct zte_nnp_woe_ddr_ledger {
	u32 base_pa;
	u32 total_bytes;
	struct zte_nnp_woe_band_rings bands[ZTE_NNP_WOE_MAX_BANDS];
	u32 tkpla_pa;
	u32 tkpla_bytes;
	void __iomem *tkpla_va;
	u32 reorder_pa;
	u32 reorder_stride;
	u32 reorder_bytes;
	void __iomem *reorder_va;
	u32 rx_slab_pa;
	u32 rx_slab_bytes;
	u32 rx_slab_slots;
	void __iomem *rx_slab_va;
};

struct zte_nnp_quar_chunk {
	u8  draining;
	u8  pad0;
	u16 in_flight_slots;
	u32 drain_cycles;
};

struct zte_nnp_woe_band_ctx {
	struct zte_nnp_woe_dev *parent;
	struct mtk_wed_device *wed;
	u8  band_idx;
	u8  hw_ring_idx;  /* 133: 0, 2, 4; 132: 0, 1 */
	u8  hw_vport;     /* 49, 50, 51 */
	u8  chip_gen;     /* NNP_WOE_CHIP_CONNAC2 / CONNAC3 */
	bool attached;
	bool tx_ring_ready;
	bool rx_ring_ready;
	bool started;
	bool rx_offload_en;
	bool tx_seeded;
	bool rx_seeded;

	u16 token_start;
	u16 token_count;
	u16 tx_ring_depth;
	u16 rx_ring_depth;

	u32 pcie_bar0_bus_base;
	u32 tx_reg_off;
	u32 rx_reg_off;
	u32 wfdma_tx_desc_pa;
	u32 wfdma_tx_wr_bus;
	u32 wfdma_tx_rd_bus;
	void __iomem *wfdma_tx_regs;
	void *wfdma_rx_desc_va;
	u32 wfdma_rx_desc_pa;
	u32 wfdma_rx_wr_bus;
	u32 wfdma_rx_rd_bus;
	void __iomem *wfdma_rx_regs;
	u32 wfdma_txfree_bus;

	u32 irq_mask;
	spinlock_t tx_lock;

	/* M3 Per-Band TX Token Conservation Ledger (`EQ2`) */
	u8  tok_state[ZTE_NNP_WOE_TX_BAND_SLOTS];
	u32 tok_slot_pa[ZTE_NNP_WOE_TX_BAND_SLOTS];
	u16 tok_ring_shadow[ZTE_NNP_WOE_TX_BAND_SLOTS];
	u16 defer_fifo[ZTE_NNP_WOE_TX_BAND_SLOTS];
	u16 defer_head;
	u16 defer_tail;
	u16 defer_pending;

	u16 buf_prod;
	u16 tok_prod;
	u16 zx132_tok_dispatched;
	u16 cpu_dmad_prod;
	u16 cpu_dmad_rd_acked;
	u16 tx_dmad_rd;		/* WFDMA TX DIDX mirrored into TX_DMAD_RD */
	u16 tx_timer_last_rd;	/* previous rx_didx_timer snapshot of tx_dmad_rd */
	bool tx_timer_need_sync;/* set only when TX DIDX lags with stalled tx_dmad_rd */
	u16 woe_txd_rd;		/* 0-CPU TXD entries retired by WFDMA */
	u64 woe_txd_hw_frames;	/* P0-a: cumulative woe_txd_rd advance (0-CPU TX) */
	u32 tx_bad_didx;
	u32 tx_space_wait;
	/*
	 * ZX132 CPU_DMAD multi-in-flight ring (OEM g7615 np.ko lockstep):
	 * SW fills slots `[cpu_txd_done .. cpu_dmad_prod)`; `cpu_dmad_prod` is
	 * the ready WR that is published to CPU_DMAD_WR only while HW RD == WR.
	 * `cpu_txd_done` counts bounce-TXWI slots retired by WFDMA DIDX, so a
	 * slot's TXWI is never overwritten before MT7916 fetched it.
	 */
	u16 cpu_txd_done;
	u16 cpu_dmad_inflight_peak;
	u32 cpu_dmad_full;
	u32 cpu_dmad_kick;
	u32 tx_irq_heals;
	bool tx_irq_disabled;
	struct delayed_work tx_irq_heal_work;
	spinlock_t rx_irq_lock;
	u32 rx_irq_heals;
	bool rx_irq_disabled;
	struct delayed_work rx_irq_heal_work;
	spinlock_t rx_pend_lock;
	u32 rx_pend_pa[ZTE_WOE_RX_PEND_BATCH];
	u16 rx_pend_cnt;
	u16 rx_fill_idx;
	u16 rx_sync_idx;
	u16 rx_woe_wr;
	u16 tx_irq_empty_streak;
	u16 rx_irq_empty_streak;
	u32 rx_irq_last_rd;
	bool tx_irq_throttled;
	bool rx_irq_throttled;
	void (*rx_punt_cb)(struct mtk_wed_device *wed, u8 band_idx,
			   struct sk_buff *skb);
	void (*ba_downgrade_cb)(struct mtk_wed_device *wed, u16 wcid, u8 tid);
	void (*tx_wake_cb)(struct mtk_wed_device *wed);
	bool cpu_dmad_backpressure;
	u64  cpu_dmad_wakeups;
	int  primary_br_ifindex;
	int  primary_vap_ifindex;
	u16  primary_vid12;
	bool primary_br_from_tc;
	bool has_rsv_pair;
	u16 rsv_tok;
	u32 rsv_pa;
	u16 tx_last_dup_tok;
	u8  tx_last_dup_state;

	u32 tok_free;
	u32 tok_inflight;
	u32 tok_quarantined;

	u64 tx_tkpla_harvested;
	u64 tx_host_txfree_ok;
	u64 tx_batch_calls;
	u64 tx_early_txfree_deferred;
	u64 tx_early_txfree_resolved;
	u64 tx_dup_txfree_drops;
	u64 tx_bad_token_drops;
	u64 tx_cpu_dmad_pkts;
	u64 tx_irq_cnt;
	u64 rx_irq_cnt;
	u64 rx_punt_ok;
	u64 rx_punt_drop;
	u64 rx_punt_reason[6];	/* Pass 1 0x62: [0]=0x12 [1]=0x13 [2]=0x14 [3]=0x17 [4]=0x1a [5]=other */
	u64 rx_didx_fwd;
	u64 rx_recycled_slots;
	u64 rx_refilled_descs;
	u64 rx_ddone_wait_cnt;
	u64 rx_ddone_wait_since_ns;
	u32 rx_ddone_max_us;
};

struct zte_nnp_woe_dev {
	struct device *dev;
	bool is_zx279132;
	bool dts_force_32b_ext;
	bool eht_rx_win_clamp_en; /* Default true (`<= 256`); debugfs toggleable */
	bool ser_in_progress;
	u8   max_bands;
	u8   active_num_bands;

	phys_addr_t reg_phys;
	size_t      reg_size;
	void __iomem *regs;

	phys_addr_t ddr_phys;
	size_t      ddr_size;
	void __iomem *ddr_va;
	struct zte_nnp_woe_ddr_ledger ledger;

	int tx_irqs[ZTE_NNP_WOE_MAX_BANDS];
	int rx_irqs[ZTE_NNP_WOE_MAX_BANDS];
	bool tx_irq_requested;

	struct mutex lease_lock;
	enum zte_nnp_woe_profile active_prof;
	char lease_owner[ZTE_NNP_WOE_OWNER_TAG_LEN];
	u8   active_wed_cnt;
	u8   wired_pressure_lvl;
	u64  plcr_updates;
	u64  fdb_touches;
	struct mtk_wed_device *primary_wed;
	struct mtk_wed_device *hif2_wed;
	u8   hif2_base_band;
	u32  ext_pre_egress_handle;
	u32  ext_rx_spa_handle;
	bool ext_rx_spa_active;
	u64  rx_reo_trap_ok;
	u64  rx_reo_bar_drops;
	u64  rx_reo_flag9_downgrades;
	spinlock_t ba_downgrade_lock;
	u8   ba_downgrade_mask[NNP_WIFI_MAX_WCID];
	struct work_struct ba_downgrade_work;
	struct notifier_block netdev_nb;
	bool netdev_nb_registered;
	struct work_struct bridge_resync_work;
	atomic_t bridge_resync_learn;

	spinlock_t mmio_lock;
	spinlock_t tkpla_lock;
	u16 tkpla_cons;

	/* O(1) 16K Global Token -> Band router (`0..2`, or `0xff` unmapped) */
	u8 token_to_band[ZTE_NNP_MAX_TOKEN_SPACE];

	/* M4 / M7 Global `4032 x 2 KiB RX_SLAB` & `32 x 256 KiB` Quarantine Ledger (`EQ3`) */
	spinlock_t rx_slab_lock;
	u8  rx_slot_state[ZTE_NNP_WOE_RX_SLAB_SLOTS];
	u8  rx_slot_band[ZTE_NNP_WOE_RX_SLAB_SLOTS];
	u16 rx_free_stack[ZTE_NNP_WOE_RX_SLAB_SLOTS];
	u32 rx_free_top;
	u32 rx_in_wfdma;
	u32 rx_in_ppu_ba;
	u32 rx_quarantined_slots;
	u64 rx_bad_pa_drops;
	struct zte_nnp_quar_chunk quar_chunks[ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS];

	struct delayed_work rx_recycle_work;
	struct delayed_work ser_quar_gc_work;
	struct net_device *rx_napi_dev;
	struct napi_struct rx_napi;
	bool rx_napi_enabled;
	u64 rx_napi_polls;
	u32 rx_timer_idle_streak;
	struct hrtimer rx_didx_timer;
	bool rx_didx_timer_active;
	unsigned long ser_quar_deadline;
	u64 ser_l1_resets;
	u64 ser_l05_resets;
	u64 ser_quar_chunk_releases;
	u64 ser_quar_timeout_releases;
	u64 eht_win_clamped_cnt;
	u64 mlo_link_steers;

	struct dentry *debugfs_dir;
	const struct nnp_wifi_accel_ops *nnp_ops;
	struct zte_nnp_woe_band_ctx bands[ZTE_NNP_WOE_MAX_BANDS];
};

extern const struct mtk_wed_ops zte_nnp_mtk_wed_ops;

struct zte_nnp_woe_dev *zte_nnp_woe_get_singleton(void);

int zte_nnp_woe_slice_ddr_ledger(phys_addr_t ddr_phys, size_t ddr_size,
				 void __iomem *ddr_va, bool is_zx279132,
				 struct zte_nnp_woe_ddr_ledger *out);

int zte_nnp_woe_resolve_pcie_bar0_bus(struct pci_dev *pdev, bool is_zx279132,
				      u32 *out_bus_addr);

int zte_nnp_woe_alloc_band_tokens(enum zte_nnp_woe_profile prof, u8 band_idx,
				  u16 *out_tok_start, u16 *out_tok_count);

void zte_nnp_woe_hw_program_desc_mode(struct zte_nnp_woe_dev *w, u8 desc_mode);
void zte_nnp_woe_hw_band_apply_rings(struct zte_nnp_woe_band_ctx *b);
void zte_nnp_woe_hw_band_set_enable(struct zte_nnp_woe_band_ctx *b, bool en);

int  zte_nnp_woe132_rx_mcode_register(struct zte_nnp_woe_dev *w);
void zte_nnp_woe132_rx_mcode_unregister(struct zte_nnp_woe_dev *w);
void zte_nnp_wed_ba_downgrade_work_fn(struct work_struct *work);
void zte_nnp_wed_bridge_resync_work_fn(struct work_struct *work);
int  zte_nnp_wed_netdev_event(struct notifier_block *nb,
			      unsigned long event, void *ptr);
void zte_nnp_wed_nnp_bridge_event_cb(int primary_br_ifindex);

/* M3/M7 TX Datapath & Token Conservation (`zte_nnp_woe_tx.c`) */
void zte_nnp_woe_tx_rebuild_token_map(struct zte_nnp_woe_dev *w, u8 num_bands);
void zte_nnp_woe_tx_clear_token_map(struct zte_nnp_woe_dev *w);
int  zte_nnp_woe_tx_band_seed(struct zte_nnp_woe_band_ctx *bc);
void zte_nnp_woe_tx_band_enter_ser(struct zte_nnp_woe_band_ctx *bc);
void zte_nnp_woe_tx_band_quiesce(struct zte_nnp_woe_band_ctx *bc);
u32  zte_nnp_woe_tx_poll_tkpla(struct zte_nnp_woe_dev *w, u32 budget);
int  zte_nnp_woe_txfree_token(struct zte_nnp_woe_dev *w, u16 token_id);
int  zte_nnp_woe_txfree_batch(struct zte_nnp_woe_dev *w, const u16 *tokens,
			      u16 count);
bool zte_nnp_woe_direct_tx_has_space(struct zte_nnp_woe_band_ctx *bc);
bool zte_nnp_woe_sync_tx_done_locked(struct zte_nnp_woe_band_ctx *bc);
void zte_nnp_woe_maybe_wake_tx(struct zte_nnp_woe_band_ctx *bc);
int  zte_nnp_woe_direct_tx_enqueue(struct zte_nnp_woe_band_ctx *bc,
				   const void *txwi, u32 txwi_len,
				   dma_addr_t skb_dma, u32 skb_len);
irqreturn_t zte_nnp_woe_tx_irq_handler(int irq, void *data);
irqreturn_t zte_nnp_woe_132_tx_irq_handler(int irq, void *data);
void zte_nnp_woe_132_tx_irq_heal_work_fn(struct work_struct *work);
irqreturn_t zte_nnp_woe_132_rx_irq_handler(int irq, void *data);
void zte_nnp_woe_132_rx_irq_heal_work_fn(struct work_struct *work);

#define MTK_WED_MSG_DIRECT_RX_PUNT_CB	0x57525850 /* "WRXP" */
#define MTK_WED_MSG_DIRECT_BA_DOWNGRADE_CB 0x57424144 /* "WBAD" */
#define MTK_WED_MSG_DIRECT_TX_WAKE_CB	0x57545857 /* "WTXW" */
#define MTK_WED_MSG_HOST_TXFREE_BATCH	0x57545846 /* "WTXF" */
#define MTK_WED_MSG_STA_SET_PLCR	0x57504c43 /* "WPLC" */
#define MTK_WED_MSG_STA_FDB_TOUCH	0x57464442 /* "WFDB" */
#define MTK_WED_MSG_WIRED_PRESSURE	0x57505253 /* "WPRS" */
#define MTK_WED_MSG_STA_META		0x57535441 /* "WSTA" */

/* V2-1 dynamic link fallback flags packed in zte_wed_sta_meta_msg.link_flags */
#define ZTE_WED_STA_FLAG_PS		BIT(0)
#define ZTE_WED_STA_FLAG_TWT		BIT(1)
#define ZTE_WED_STA_FLAG_WEAK_LINK	BIT(2)
#define ZTE_WED_STA_FLAG_LINK_UPDATE	BIT(7) /* Update rssi/link_flags only */

struct zte_wed_sta_meta_msg {
	u16 wcid;
	u16 bss_vid12;
	u8  band_idx;
	u8  bss_idx;
	u8  ap_isolation;
	u8  bridge_punt_cpu;
	u8  is_4addr;
	u8  sw_crypto;
	s8  rssi;
	u8  link_flags;
	int vap_ifindex;
};

struct zte_wed_sta_plcr_msg {
	u16 wcid;
	u16 burst_ms;
	u32 kbps;
};

struct zte_wed_sta_fdb_msg {
	u16 wcid;
	u8  mac[ETH_ALEN];
	struct net_device *ndev;
};

struct zte_wed_wired_pressure_msg {
	u32 bmu_free;
	u32 bmu_total;
	u32 qmg_wm;
	u8  tx_pause;
	u8  rx_pause;
	u8  pressure_level;
	u8  tok_pressure;	/* min(255, WOE hw tok_inflight >> 3) */
};

typedef void (*zte_wed_rx_punt_fn_t)(struct mtk_wed_device *wed, u8 band_idx,
				     struct sk_buff *skb);
typedef void (*zte_wed_ba_downgrade_fn_t)(struct mtk_wed_device *wed,
					  u16 wcid, u8 tid);
typedef void (*zte_wed_tx_wake_fn_t)(struct mtk_wed_device *wed);
int zte_nnp_wed_rx_punt_dispatch(u8 hw_vport, struct sk_buff *skb, void *ctx);

/* M4/M7 RX Datapath, `4032 x 2 KiB RX_SLAB` & `256 KiB` Quarantine (`zte_nnp_woe_rx.c`) */
void zte_nnp_woe_rx_slab_init(struct zte_nnp_woe_dev *w);
int  zte_nnp_woe_rx_band_seed(struct zte_nnp_woe_band_ctx *bc);
void zte_nnp_woe_rx_band_quiesce(struct zte_nnp_woe_band_ctx *bc);
void zte_nnp_woe_rx_enter_ser_quarantine(struct zte_nnp_woe_dev *w);
int  zte_nnp_woe_rx_ingest_free_pa_locked(struct zte_nnp_woe_dev *w,
					  u8 band_idx, u32 raw_pa);
void zte_nnp_woe_rx_recycle_direct_pa(struct zte_nnp_woe_dev *w,
				      u8 band_idx, u32 raw_pa);
void zte_nnp_woe_rx_recycle_punt_pa(struct zte_nnp_woe_dev *w,
				    u8 band_idx, u32 raw_pa);
u32  zte_nnp_woe_rx_poll_band(struct zte_nnp_woe_band_ctx *bc, u32 budget);
void zte_nnp_woe_rx_recycle_work_fn(struct work_struct *work);
void zte_nnp_woe_ser_quar_gc_work_fn(struct work_struct *work);
int  zte_nnp_woe_rx_napi_init(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_napi_exit(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_napi_enable(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_napi_disable(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_napi_schedule(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_didx_timer_init(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_didx_timer_start(struct zte_nnp_woe_dev *w);
void zte_nnp_woe_rx_didx_timer_stop(struct zte_nnp_woe_dev *w);

/* M7 SER State Machine & L3 Debugfs (`zte_nnp_woe_core.c` / `zte_nnp_wed_debugfs.c`) */
void zte_nnp_woe_ser_reset_exec(struct zte_nnp_woe_dev *w,
				struct mtk_wed_device *wed, bool is_l05);
void zte_nnp_wed_debugfs_init(struct zte_nnp_woe_dev *w);
void zte_nnp_wed_debugfs_exit(struct zte_nnp_woe_dev *w);

/* P0-a Wi-Fi flowtable offload companion (`zte_nnp_wed_flow.c`) */
#define ZTE_NNP_FLOW_AC_DSCP	0xffU	/* AC derived from DSCP->TID by NPU */

/*
 * Future per-STA scheduling hook (MCS / MIMO NSS / retry quota). Filled by a
 * later rate-control feedback stage; carried per flow next to wcid + AC.
 */
struct zte_nnp_flow_sched_hint {
	u8 mcs;
	u8 nss;
	u8 retry_quota;
	u8 weight;
};

struct zte_nnp_flow_meta {
	u8  sta_mac[ETH_ALEN];
	u16 wcid;		/* DEV_PATH_MTK_WDMA.wcid */
	u8  wdma_idx;		/* DEV_PATH_MTK_WDMA.wdma_idx (direct: phy band) */
	u8  bss;
	u8  queue;
	u8  amsdu;
	u8  band;		/* WOE band */
	u8  hw_vport;		/* 49..51 */
	u8  ac;			/* 0..3 or ZTE_NNP_FLOW_AC_DSCP */
	u8  to_wifi;		/* 1 = LAN->WiFi (0-CPU TX), 0 = WiFi->LAN (0-CPU RX) */
	struct zte_nnp_flow_sched_hint sched;
};

struct zte_wed_sta_resync_snap {
	u8  mac[ETH_ALEN];
	u8  mld_mac[ETH_ALEN];
	u8  band_idx;
	u8  bss_idx;
	u8  authorized;
	u8  is_mlo;
	u8  valid_links_mask;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u8  eff_ap_isolation;
	u8  eff_bridge_punt_cpu;
	u16 eff_vid12;
	int eff_vap_ifindex;
	struct zte_wed_sta_meta_msg drv_meta;
};

int  zte_nnp_wed_flow_init(struct zte_nnp_woe_dev *w);
void zte_nnp_wed_flow_exit(struct zte_nnp_woe_dev *w);
bool zte_nnp_wed_flow_sta_event(const struct mtk_wed_sta_info *info, u8 band);
void zte_nnp_wed_flow_sta_meta(const struct zte_wed_sta_meta_msg *meta);
bool zte_nnp_wed_flow_get_sta_meta(u16 wcid, struct zte_wed_sta_meta_msg *out);
void zte_nnp_wed_flow_set_sta_effective(u16 wcid, u16 bss_vid12,
					u8 ap_isolation, u8 bridge_punt_cpu,
					const struct nnp_wifi_sta_cfg *cfg);
u16  zte_nnp_wed_flow_sta_hi(void);
bool zte_nnp_wed_flow_get_resync_snap(u16 wcid, u8 band_idx,
				      struct zte_wed_sta_resync_snap *out);
void zte_nnp_wed_flow_sta_sync_failed(u16 wcid);
void zte_nnp_wed_flow_band_state(u8 band, bool up);
int  zte_nnp_wed_flow_fdb_touch(u16 wcid, const u8 mac[6],
				struct net_device *ndev);

#endif /* _ZTE_NNP_WOE_CORE_H */
