// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_wifi_accel.c — Vendor-Neutral NNP NNP Wi-Fi 6 / Wi-Fi 7 (EHT/MLO)
 * Narrow 6-Function Hardware Acceleration Bridge (`nnp` <-> `zte-nnp-wed`).
 *
 * Responsibilities & Silicon Guarantees:
 *   1. Strict 6-function narrow interface (`struct nnp_wifi_accel_ops`):
 *        `register_vport`, `sta_upsert`, `sta_mlo_update`, `tx_ba_set`,
 *        `rx_ba_cmd`, `tm_free_ring_poll` — zero MediaTek/QCA Wi-Fi structs.
 *   2. Full 12-bit `wcid12` (`1..4095`) & 31-bit 0-ERAM MLO extension word
 *      (`SDT 4.w6` = `r38`, `SDT 12.w3` = `r35`, `bit[31] == 0`) with 0-flush
 *      in-place ZCAM Make-Before-Break hot-update on `sta_mlo_update` / `tx_ba_set`.
 *   3. Dual-chip (`ZX279133` & `ZX279132`) ERAM `[23616..31808)` synchronization:
 *        - `SDT 17` (`base_blk = 23616`, `4096 x 16B`): Uplink `WOE_RX_PEER`
 *        - `SDT 18` (`base_blk = 27712`, `4096 x 16B`): Uplink `WOE_RX_BA` (`8 x 16b` TID0..7)
 *   4. OEM `.data`-certified `NPPT+0x18000` Hardware 802.11 RX BA Reorder Engine:
 *        - `0x18004` enable RMW strictly preserves `0x3e` ECO bits (`HAL-10`)
 *        - `0x18008 = 0xff`, `0x18010 = reorder_ddr_phys`, `0x1805c` `30 TU` / `100 TU` MLO
 *        - `0x18038` `BA_CMD`: `cmd2` (`0=SETUP, 1=BAR_SSN, 2=DELETE, 3=FLUSH`),
 *          `win_size` clamped `<= 256` (`win_code 0..5`, `364 KiB` stride), teardown
 *          strictly unbinds `SDT 18` -> `FLUSH(3)` -> `DELETE(2)` (`EQ3`).
 *   5. OEM `.data`-certified `IDM WOE Backpressure` (`IDM+0x0440..0x04dc`) &
 *      `IDM FREE_RING2/3/4` (`0x1a8000 / 0x1e8000 / 0x228000`, `65536` `__be32` entries).
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/slab.h>
#include <linux/seq_file.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/in.h>
#include <net/flow_offload.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/pkt_cls.h>

#include "nnp_kmod.h"
#include "nnp_ext_internal.h"
#include "nnp_ext_api.h"

/* === `SDT 17` & `SDT 18` Dual-Chip Idle ERAM Geometry (`[23616..31808) < 32768`) === */
#define NNP_WIFI_SDT17_NO		17U
#define NNP_WIFI_SDT17_BASE_BLK		23616U
#define NNP_WIFI_SDT17_DEPTH		4096U

#define NNP_WIFI_SDT18_NO		18U
#define NNP_WIFI_SDT18_BASE_BLK		27712U
#define NNP_WIFI_SDT18_DEPTH		4096U

/* ABI 2.3 `SDT 18` 16-bit TID slot (`m11_nnp_sync.rs:2917..2926`) */
#define NNP_WIFI_SDT18_TID_VALID	(1U << 15)
#define NNP_WIFI_SDT18_TID_MLO		(1U << 14)
#define NNP_WIFI_SDT18_WIN_SHIFT	8U
#define NNP_WIFI_SDT18_BAID_MASK	0x003fU

/* ABI 2.3 `SDT 0` `w1[31:16]` (`port_flags_qid16`) WOE flags */
#define NNP_SDT0_W1_FLAG_WOE_WCID_VFY	(1U << 1)  /* w1[17]: Stage-1 RX parse */
#define NNP_SDT0_W1_FLAG_WOE_HW_TXD	(1U << 15) /* w1[31]: Stage-5 NP_SECTION */

/* `ZX279133` NPPT global WOE descriptor mode (`HAL-18`) & SER drop/reset */
#define NNP_NPPT_GLB_EXTEND_MODE_REG	0x00018cU
#define NNP_NPPT_GLB_WOE_DESC_MODE_REG	0x000190U
#define NNP_NPPT_GLB_WOE_TX_BAND_DROP	0x000198U
#define NNP_CRM_IDM_WOE_RST_REG		0x2c0010U /* active-low BIT(25+b)|BIT(28+b) */

/* === `NPPT + 0x18000` Hardware 802.11 RX BA Reorder Engine (`HAL-10..12`) === */
#define NNP_REORDER_BASE		0x018000U
#define NNP_REORDER_EN_REG		(NNP_REORDER_BASE + 0x0004U)
#define NNP_REORDER_EN_ECO_MASK		0x0000003eU
#define NNP_REORDER_EN_BIT		BIT(0)
#define NNP_REORDER_RAM_INIT_REG	(NNP_REORDER_BASE + 0x0008U)
#define NNP_REORDER_RAM_DONE_REG	(NNP_REORDER_BASE + 0x000cU)
#define NNP_REORDER_IND_CMD_REG		(NNP_REORDER_BASE + 0x0010U)
#define NNP_REORDER_IND_STA_REG		(NNP_REORDER_BASE + 0x0014U)
#define NNP_REORDER_IND_DATA0_REG	(NNP_REORDER_BASE + 0x0018U)
#define NNP_REORDER_IND_DATA1_REG	(NNP_REORDER_BASE + 0x001cU)
#define NNP_REORDER_BA_CMD_REG		(NNP_REORDER_BASE + 0x0038U)
#define NNP_REORDER_STA_31_0_REG	(NNP_REORDER_BASE + 0x003cU)
#define NNP_REORDER_LPKT_MISS_REG	(NNP_REORDER_BASE + 0x0044U)
#define NNP_REORDER_FLUSH_ONE_REG	(NNP_REORDER_BASE + 0x0048U)
#define NNP_REORDER_FLUSH_ALL_REG	(NNP_REORDER_BASE + 0x004cU)
#define NNP_REORDER_FPKT_MISS_REG	(NNP_REORDER_BASE + 0x0050U)
#define NNP_REORDER_AMSDU_MISS_EN0_REG	(NNP_REORDER_BASE + 0x0054U)
#define NNP_REORDER_AMSDU_MISS_EN1_REG	(NNP_REORDER_BASE + 0x0058U)
#define NNP_REORDER_TU_TIME_REG		(NNP_REORDER_BASE + 0x005cU)

#define NNP_REORDER_IND_TABLE_DDR_BASE	(4U << 14)
#define NNP_REORDER_IND_READY_BIT	BIT(0)
#define NNP_REORDER_CMD_SETUP		0U
#define NNP_REORDER_CMD_BAR_SSN		1U
#define NNP_REORDER_CMD_DELETE		2U
#define NNP_REORDER_CMD_FLUSH		3U
#define NNP_REORDER_CMD_BUSY		BIT(31)
#define NNP_REORDER_DEF_MAX_AMSDU	0xb1U

/* === `IDM + 0x0440..0x04dc` WOE Backpressure & `FREE_RING2/3/4` (`Catch #2, #3`) === */
#define NNP_IDM_WOE_BP_DEPTH(b)		(0x0440U + 4U * (b))
#define NNP_IDM_WOE_BP_BASE(b)		(0x044cU + 4U * (b))
#define NNP_IDM_WOE_BP_MAX_LEN(b)	(0x0458U + 4U * (b))
#define NNP_IDM_WOE_BP_WR_PTR(b)	(0x0464U + 4U * (b))
#define NNP_IDM_WOE_BP_RD_PTR(b)	(0x0470U + 4U * (b))
#define NNP_IDM_WOE_BP_SER		0x047cU
#define NNP_IDM_WOE_BP_FILL_MAX_LEN	0x04c4U
#define NNP_IDM_WOE_BP_RPTR_RST(b)	(0x04ccU + 4U * (b))
#define NNP_IDM_WOE_BP_FIFO_LEFT(b)	(0x04d8U + 4U * (b))

#define NNP_IDM_FREE23_ACK_REG		0x007cU
#define NNP_IDM_FREE2_CNT_REG		0x008cU
#define NNP_IDM_FREE3_CNT_REG		0x00f8U
#define NNP_IDM_FREE4_ACK_REG		0x0418U
#define NNP_IDM_FREE4_CNT_REG		0x041cU
#define NNP_IDM_FREE_RING_ENTRIES	65536U
#define NNP_IDM_FREE_RING_MASK		(NNP_IDM_FREE_RING_ENTRIES - 1U)

#define NNP_WIFI_MAX_PEERS		512U
#define NNP_WIFI_PEER_NONE		0xffffU
/*
 * Disjoint 128-profile SE PLCR partition (pid = meter_id12 & 0x7f):
 *   0       : reserved
 *   1..64   : wired/wireless client MAC UL/DL limiters (1..64)
 *   65..96  : shared FLOW_ACTION_POLICE flow limiters (705..736, 32 profiles)
 *   97..126 : per-STA Wi-Fi AQL/rate meters (609..638, 30 profiles)
 *   127     : global WAN DL SQM pipe (4095)
 */
#define NNP_WIFI_PLCR_METER_BASE	609U
#define NNP_WIFI_PLCR_METER_COUNT	30U

struct nnp_wifi_vport_state {
	u8  registered;
	u8  rx_offload_en;
	u8  chip_gen;
	u8  hw_port;
	int ifindex;
	u16 free_ring_cons;
	u16 pad0;
	u32 free_ring_zero_skips;
};

#define NNP_WIFI_MAX_VAPS		16U

struct nnp_wifi_vap_entry {
	u8  active;
	u8  band_idx;
	u8  hw_port;
	u8  bss_idx;
	u8  has_bss;
	u8  pad[3];
	int ifindex;
};

struct nnp_wifi_peer_entry {
	u8  occupied;
	u8  sdt12_installed;
	u8  pri_vport6;
	u8  pri_band2;
	u8  pri_bss6;
	u8  chip_gen;
	u8  authorized;
	u8  is_mlo;
	u8  ap_isolation;
	u8  bridge_punt_cpu;
	u8  ba_tx_mask8;
	u8  enable_plcr;
	u8  sec_valid;
	u8  sec_band2;
	u8  sec_bss6;
	u8  tid_steer_mask8;
	u8  valid_links_mask;
	u8  fb_flags;
	u16 pri_wcid12;
	u16 sec_wcid12;
	u16 bss_vid12;
	u16 plcr_meter12;
	u16 mld_group10;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
	u8  sta_mac[ETH_ALEN];
	u8  mld_mac[ETH_ALEN];
	u32 mlo_ext32;
	u8  sdt12_key_rw8[8];
	int vap_ifindex;
};

struct nnp_wifi_ba_slot {
	u8  in_use;
	u8  is_mlo_shared;
	u8  tid3;
	u8  win_code3;
	u8  num_links;
	u8  pad0;
	u16 primary_wcid12;
	u16 ssn12;
	u16 win_size;
	unsigned long last_used_jiffies;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
};

struct nnp_wifi_accel_state {
	struct nnp_wifi_vport_state vports[NNP_WIFI_MAX_BANDS];
	struct nnp_wifi_vap_entry vaps[NNP_WIFI_MAX_VAPS];
	struct nnp_wifi_hw_cfg hw_cfg;
	bool hw_datapath_active;
	spinlock_t free_ring_lock;
	spinlock_t peer_lock;

	struct nnp_wifi_peer_entry peers[NNP_WIFI_MAX_PEERS];
	u16 wcid_to_peer[NNP_WIFI_MAX_WCID];
	u8  wcid_ba_tx_mask[NNP_WIFI_MAX_WCID];
	u16 sdt18_shadow[NNP_WIFI_MAX_WCID][8];
	struct nnp_wifi_ba_slot ba_slots[NNP_WIFI_MAX_HW_BAIDS];
	u8  max_hw_baids;
	bool rx_132_pass2_active;
	u64 rx_punt_ok;
	u64 rx_punt_drops;
	atomic64_t gate_eagain_cnt;
	atomic64_t gate_eopnotsupp_cnt;
	atomic64_t gate_ctrl_udp_cnt;
	atomic64_t ps_demote_events;
	atomic64_t ps_demote_flows;
	atomic64_t rx_port_cnt[64];
	u8  last_nl_q;
	u32 last_nl_w1;
	u32 last_nl_m3;
	u32 last_nl_dw[4];
};

static DEFINE_MUTEX(g_wifi_bind_lock);
static struct nnp_kmod_priv *g_active_vpriv;
static nnp_wifi_rx_punt_cb_t __rcu g_wifi_rx_punt_cb;
static void *g_wifi_rx_punt_ctx;
static nnp_wifi_bridge_event_cb_t __rcu g_wifi_bridge_event_cb;

static inline u8 nnp_wifi_win_size_to_code(u16 win_size, u16 *out_clamped)
{
	if (win_size <= 8U) {
		*out_clamped = 8U;
		return 0U;
	}
	if (win_size <= 16U) {
		*out_clamped = 16U;
		return 1U;
	}
	if (win_size <= 32U) {
		*out_clamped = 32U;
		return 2U;
	}
	if (win_size <= 64U) {
		*out_clamped = 64U;
		return 3U;
	}
	if (win_size <= 128U) {
		*out_clamped = 128U;
		return 4U;
	}
	/* HAL-12 / FG-NNP-WED-19: Clamp Wi-Fi 7 EHT 512/1024 windows to 256 (364 KiB) */
	*out_clamped = 256U;
	return 5U;
}

static bool nnp_wifi_sdt_is_bound(const struct nnp_driver *drv, u8 hw_sdt_no)
{
	if (!drv || !drv->fw_loaded)
		return false;
	if (hw_sdt_no < 64U)
		return (drv->sdts_bound_lo & BIT_ULL(hw_sdt_no)) != 0ULL;
	if (hw_sdt_no < 128U)
		return (drv->sdts_bound_hi & BIT_ULL(hw_sdt_no - 64U)) != 0ULL;
	return false;
}

/* Caller holds `vpriv->base.datapath_lock` (and NOT `np_ind_lock`) */
static void nnp_wifi_ensure_rx_sdts_bound_locked(struct nnp_kmod_priv *vpriv)
{
	struct nnp_driver *drv;
	int rc;

	if (!vpriv || !vpriv->v2_drv || !vpriv->v2_drv->fw_loaded ||
	    vpriv->v2_drv->is_probe_mode)
		return;
	drv = vpriv->v2_drv;
	if (!drv->hw_ops.sdt_bind_eram)
		return;

	if (!nnp_wifi_sdt_is_bound(drv, NNP_WIFI_SDT17_NO)) {
		rc = drv->hw_ops.sdt_bind_eram(drv->hw_ctx, NNP_WIFI_SDT17_NO,
					       NNP_WIFI_SDT17_BASE_BLK,
					       NNP_WIFI_SDT17_DEPTH, 16U);
		if (rc == 0)
			drv->sdts_bound_lo |= BIT_ULL(NNP_WIFI_SDT17_NO);
		else
			pr_warn("nnp-wifi: dynamic SDT17 bind failed rc=%d\n",
				rc);
	}
	if (!nnp_wifi_sdt_is_bound(drv, NNP_WIFI_SDT18_NO)) {
		rc = drv->hw_ops.sdt_bind_eram(drv->hw_ctx, NNP_WIFI_SDT18_NO,
					       NNP_WIFI_SDT18_BASE_BLK,
					       NNP_WIFI_SDT18_DEPTH, 16U);
		if (rc == 0)
			drv->sdts_bound_lo |= BIT_ULL(NNP_WIFI_SDT18_NO);
		else
			pr_warn("nnp-wifi: dynamic SDT18 bind failed rc=%d\n",
				rc);
	}
}

/* Caller holds `vpriv->base.datapath_lock` */
static int nnp_wifi_write_sdt17_row_locked(struct nnp_kmod_priv *vpriv,
					   u16 wcid12,
					   const struct nnp_wifi_peer_entry *pe,
					   u8 link_band2)
{
	struct nnp_driver *drv = vpriv->v2_drv;
	const u8 *mac;
	u8 row16[16];
	u32 w0, w1, w2, w3;
	u8 hw_vport6;

	if (!drv || !drv->hw_ops.eram_write_row16 || wcid12 >= NNP_WIFI_MAX_WCID)
		return 0;
	if (!nnp_wifi_sdt_is_bound(drv, NNP_WIFI_SDT17_NO))
		return 0;

	memset(row16, 0, sizeof(row16));
	if (pe && pe->occupied) {
		mac = pe->is_mlo ? pe->mld_mac : pe->sta_mac;
		/*
		 * Logical ingress vport6 written into `V2_CTX0_SPR[5:0]` by `SDT 17`:
		 * - When Pass 2 `SPA[16..18]` is active (ZX279132 & ZX279133 modular
		 *   Pass 1 WOE RX -> NPPT Reorder), write `vport6 = 16 + band` so
		 *   Pass 2 enters `SPA[16..18]` cleanly without re-entering Pass 1.
		 * - Fallback (no Pass 2 SPA_PROG): canonical `49 + band` (`49/50/51`).
		 */
		if (vpriv->base.is_zx279132 ||
		    nnp_wifi_132_rx_pass2_active(vpriv))
			hw_vport6 = (u8)(NNP_WIFI_132_RX_VPORT_BASE +
					 (vpriv->base.is_zx279132 ?
					  (link_band2 & 1U) :
					  (link_band2 & 0x3U)));
		else
			hw_vport6 = (u8)(NNP_WIFI_VPORT_BAND0 +
					 (link_band2 & 0x3U));
		/* ABI 2.3 `SDT 17` (`m11_nnp_sync.rs:2890..2898`): w0[5:0]=vport6, w0[17:6]=vid12 */
		w0 = 0x80000000U |
		     (pe->authorized ? BIT(30) : 0U) |
		     (pe->ap_isolation ? BIT(29) : 0U) |
		     (pe->bridge_punt_cpu ? BIT(28) : 0U) |
		     (pe->is_mlo ? BIT(27) : 0U) |
		     (((u32)pe->mld_group10 & 0x01ffU) << 18) |
		     (((u32)pe->bss_vid12 & 0x0fffU) << 6) |
		     ((u32)hw_vport6 & 0x3fU);
		w1 = ((u32)mac[0] << 24) | ((u32)mac[1] << 16) |
		     ((u32)mac[2] << 8) | (u32)mac[3];
		w2 = ((u32)mac[4] << 24) | ((u32)mac[5] << 16) |
		     (((u32)pe->chip_gen & 0x3U) << 14) |
		     (((u32)link_band2 & 0x3U) << 12) |
		     (((u32)pe->pri_bss6 & 0x3fU) << 6) |
		     ((u32)hw_vport6 & 0x3fU);
		w3 = (pe->enable_plcr ? BIT(30) : 0U) |
		     (((u32)(pe->enable_plcr ? pe->plcr_meter12 : 0U) &
		       0x0fffU) << 16) |
		     ((u32)pe->pri_wcid12 & 0x0fffU);
		put_unaligned_le32(w0, &row16[0]);
		put_unaligned_le32(w1, &row16[4]);
		put_unaligned_le32(w2, &row16[8]);
		put_unaligned_le32(w3, &row16[12]);
	}
	return drv->hw_ops.eram_write_row16(drv->hw_ctx, NNP_WIFI_SDT17_BASE_BLK,
					    wcid12, row16);
}

/* Caller holds `vpriv->base.datapath_lock` */
static int nnp_wifi_write_sdt18_row_locked(struct nnp_kmod_priv *vpriv,
					   u16 wcid12)
{
	struct nnp_wifi_accel_state *st = vpriv->wifi_accel;
	struct nnp_driver *drv = vpriv->v2_drv;
	u8 row16[16];
	unsigned int t;

	if (!st || !drv || !drv->hw_ops.eram_write_row16 ||
	    wcid12 >= NNP_WIFI_MAX_WCID)
		return 0;
	if (!nnp_wifi_sdt_is_bound(drv, NNP_WIFI_SDT18_NO))
		return 0;

	for (t = 0U; t < 8U; ++t)
		put_unaligned_le16(st->sdt18_shadow[wcid12][t], &row16[2U * t]);
	return drv->hw_ops.eram_write_row16(drv->hw_ctx, NNP_WIFI_SDT18_BASE_BLK,
					    wcid12, row16);
}

/*
 * Compile & upsert full 12-bit `wcid12` (`1..4095`) + `woe_mlo_ext32` (`w3`)
 * directly into `SDT 12` (`8B key, 16B val`), bypassing old `ABI 2.1` `543` cap.
 * Caller holds `vpriv->base.datapath_lock`.
 */
static int nnp_wifi_upsert_sdt12_peer_locked(struct nnp_kmod_priv *vpriv,
					     struct nnp_wifi_peer_entry *pe)
{
	struct nnp_driver *drv = vpriv->v2_drv;
	struct nnp_sdt12_woe_sta_key k;
	struct nnp_sdt12_woe_sta_val v;
	u8 rw_tmp[48];
	const u8 *dmac;
	u32 w0, w1;
	int rc;

	if (!drv || !drv->fw_loaded ||
	    !nnp_wifi_sdt_is_bound(drv, NNP_SDT12_WOE_STA_SDT_NO))
		return 0;

	if (pe->bridge_punt_cpu || pe->ap_isolation) {
		if (pe->sdt12_installed) {
			(void)nnp_zcam5120_delete(&drv->zcam_ledger,
						     NNP_SDT12_WOE_STA_SDT_NO,
						     pe->sdt12_key_rw8, 8U,
						     drv->hw_ops.zcam_write_entry,
						     drv->hw_ctx);
			pe->sdt12_installed = 0U;
		}
		return 0;
	}

	dmac = pe->is_mlo ? pe->mld_mac : pe->sta_mac;
	if (!is_valid_ether_addr(dmac) || pe->bss_vid12 >= 0x0fffU ||
	    pe->pri_wcid12 == 0U || pe->pri_wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;

	memset(&k, 0, sizeof(k));
	memcpy(k.sta_dmac, dmac, ETH_ALEN);
	put_unaligned_le16(pe->bss_vid12, &k.bss_vid12);
	rc = nnp_zcam_pack_key_rw((const u8 *)&k, 8U, 16U, rw_tmp);
	if (rc)
		return rc;

	if (pe->sdt12_installed &&
	    memcmp(pe->sdt12_key_rw8, rw_tmp, 8U) != 0) {
		(void)nnp_zcam5120_delete(&drv->zcam_ledger,
					     NNP_SDT12_WOE_STA_SDT_NO,
					     pe->sdt12_key_rw8, 8U,
					     drv->hw_ops.zcam_write_entry,
					     drv->hw_ctx);
		pe->sdt12_installed = 0U;
	}

	w0 = ((u32)pe->pri_vport6 & 0x3fU) |
	     (pe->authorized ? BIT(6) : 0U) |
	     BIT(7) /* use_dscp_tid = 1 */ |
	     (pe->enable_plcr ? BIT(11) : 0U) |
	     (((u32)pe->pri_wcid12 & 0x0fffU) << 16) |
	     NNP_FLOW_W0_SW_VALID;
	w0 &= NNP_ZCAM_W0_HIT_SAFE_MASK;

	w1 = (u32)pe->ba_tx_mask8 |
	     (((u32)pe->pri_bss6 & 0xffU) << 8) |
	     (((u32)(pe->enable_plcr ? pe->plcr_meter12 : 0U) & 0x0fffU) << 16);

	memset(&v, 0, sizeof(v));
	put_unaligned_le32(w0, &v.vport_auth_tid_wcid31);
	put_unaligned_le32(w1, &v.ba_mask8_bss8_plcr12);
	put_unaligned_le32(0U, &v.tx_pkts);
	put_unaligned_le32(pe->mlo_ext32 & 0x7fffffffU, &v.reserved_w3);

	rc = nnp_zcam5120_upsert(&drv->zcam_ledger,
				    NNP_SDT12_WOE_STA_SDT_NO,
				    rw_tmp, 8U, (const u8 *)&v, 16U, false,
				    drv->hw_ops.zcam_write_entry, drv->hw_ctx,
				    NULL);
	if (rc == 0) {
		memcpy(pe->sdt12_key_rw8, rw_tmp, 8U);
		pe->sdt12_installed = 1U;
		/* Evict any stale wired `SDT 1` FDB entry if this STA roamed from wired LAN */
		nnp_l2_fdb_evict_mac_locked(vpriv, dmac, pe->bss_vid12);
	}
	return rc;
}

/*
 * Zero-flush Make-Before-Break in-place update of all active `SDT 4` (`NH_ENCAP`)
 * cells referencing `dmac` (`pe->mld_mac` or `pe->sta_mac`) or `pri_wcid12`.
 * Updates `dst_port6`, `woe_wcid12`, `woe_ba_mask8`, and `w6 = woe_mlo_ext32`
 * in 1 atomic ZCAM cell overwrite without touching `SDT 2 / SDT 3 / SDT 9`!
 * Caller holds `vpriv->base.datapath_lock`.
 */
static void nnp_wifi_sync_sdt4_nhs_for_peer_locked(struct nnp_kmod_priv *vpriv,
						   const struct nnp_wifi_peer_entry *pe)
{
	struct nnp_driver *drv = vpriv->v2_drv;
	struct nnp_zcam5120_ledger *ledger;
	unsigned int idx;

	if (!drv || !drv->fw_loaded || !pe || !pe->occupied)
		return;
	ledger = &drv->zcam_ledger;

	for (idx = 1U; idx <= NNP_MAX_NH_INDEX; ++idx) {
		struct nnp_nh_slot *s = &ledger->nh_slots[idx];
		struct nnp_sdt4_nh_encap_val v;
		u32 w0, w7, mac_w1, mac_w2, mac_w3;
		u16 mtu;

		if (!s->valid || !s->spec.woe_routed)
			continue;
		if (!ether_addr_equal(s->spec.dmac, pe->sta_mac) &&
		    !(pe->is_mlo && ether_addr_equal(s->spec.dmac, pe->mld_mac)) &&
		    s->spec.woe_wcid12 != pe->pri_wcid12)
			continue;

		s->spec.dst_port6 = pe->pri_vport6;
		s->spec.woe_wcid12 = pe->pri_wcid12;
		s->spec.woe_ba_mask8 = pe->ba_tx_mask8;
		s->spec.woe_bss6 = pe->pri_bss6;
		s->spec.woe_use_dscp_tid = 1U;
		s->spec.woe_mlo_ext32 = pe->mlo_ext32 & 0x7fffffffU;

		w0 = ((u32)s->spec.dst_port6 & NNP_NH_W0_PORT_MASK) |
		     (s->spec.rewrite_mac ? NNP_NH_W0_REWRITE_MAC : 0U) |
		     ((s->spec.vlan_op == 1U) ? NNP_NH_W0_VLAN_PUSH : 0U) |
		     ((s->spec.vlan_op == 2U) ? NNP_NH_W0_VLAN_POP : 0U) |
		     ((s->spec.vlan_op == 3U) ? NNP_NH_W0_VLAN_MANGLE : 0U) |
		     (s->spec.pppoe_push ? NNP_NH_W0_PPPOE_PUSH : 0U) |
		     (s->spec.qinq_push ? NNP_NH_W0_QINQ_PUSH : 0U) |
		     NNP_NH_W0_SW_VALID |
		     NNP_NH_W0_WOE_ROUTED |
		     (s->spec.woe_use_dscp_tid ? NNP_NH_W0_WOE_USE_DSCP_TID : 0U) |
		     (((u32)s->spec.woe_default_tid3 & 7U) <<
		      NNP_NH_W0_WOE_DEF_TID3_SHIFT) |
		     ((u32)s->spec.woe_ba_mask8 <<
		      NNP_NH_W0_WOE_BA_MASK8_SHIFT);
		w0 &= NNP_ZCAM_W0_HIT_SAFE_MASK;

		mtu = s->spec.mtu16 ? s->spec.mtu16 :
				      (s->spec.pppoe_push ? 1492U : 1500U);
		memset(&v, 0, sizeof(v));
		put_unaligned_le32(w0, &v.encap_flags_port_pon_or_woe31);

		mac_w1 = ((u32)s->spec.dmac[0] << 24) |
			 ((u32)s->spec.dmac[1] << 16) |
			 ((u32)s->spec.dmac[2] << 8) | (u32)s->spec.dmac[3];
		mac_w2 = ((u32)s->spec.dmac[4] << 24) |
			 ((u32)s->spec.dmac[5] << 16) |
			 ((u32)s->spec.smac[0] << 8) | (u32)s->spec.smac[1];
		mac_w3 = ((u32)s->spec.smac[2] << 24) |
			 ((u32)s->spec.smac[3] << 16) |
			 ((u32)s->spec.smac[4] << 8) | (u32)s->spec.smac[5];
		put_unaligned_le32(mac_w1, &v.dmac[0]);
		put_unaligned_le32(mac_w2, &v.dmac[4]);
		put_unaligned_le32(mac_w3, &v.smac[2]);

		put_unaligned_be16(s->spec.outer_tpid, &v.outer_tpid_be);
		put_unaligned_be16(s->spec.outer_tci, &v.outer_tci_be);
		put_unaligned_be16(s->spec.pppoe_sid, &v.pppoe_sid_be);
		put_unaligned_le16(mtu, &v.mtu16);
		/* ABI 2.3: `SDT 4.w6` (`r38`) carries 31-bit `woe_mlo_ext32` */
		put_unaligned_le32(pe->mlo_ext32 & 0x7fffffffU, &v.refcnt_shadow);
		w7 = (s->spec.qinq_push ? (u32)s->spec.inner_tci :
		      ((u32)pe->pri_bss6 & 0x3fU)) |
		     (((u32)s->spec.woe_wcid12 & 0x0fffU) << 16) |
		     (((u32)pe->pri_bss6 & 0x0fU) << 28);
		put_unaligned_le32(w7, &v.inner_tci16_and_gem_or_wcid16);

		(void)nnp_zcam5120_upsert(ledger, NNP_SDT4_NH_ENCAP_SDT_NO,
					     s->key_rw4, 4U, (const u8 *)&v, 32U,
					     true, drv->hw_ops.zcam_write_entry,
					     drv->hw_ctx, NULL);
	}
}

/* Caller holds `priv->np_ind_lock` */
static int nnp_reorder_write_baid_ddr_locked(struct nnp_priv *priv, u8 baid,
					     u32 slot_ddr_pa)
{
	u32 st;
	int ret;

	/*
	 * Silicon-verified write sequence (`np.ko` / Slot B `zx279133-np.c:7958`):
	 * write `IND_CMD` FIRST to select `(table_sel=4, baid)`, poll `IND_STA BIT(0)`,
	 * THEN write `IND_DATA0` to commit the DDR physical base and poll `IND_STA BIT(0)`.
	 */
	ret = readl_poll_timeout_atomic(priv->nppt_base + NNP_REORDER_IND_STA_REG,
					st, (st & NNP_REORDER_IND_READY_BIT) != 0U,
					1, 2000);
	if (ret)
		return ret;
	writel(NNP_REORDER_IND_TABLE_DDR_BASE | ((u32)baid & 0x3fffU),
	       priv->nppt_base + NNP_REORDER_IND_CMD_REG);
	ret = readl_poll_timeout_atomic(priv->nppt_base + NNP_REORDER_IND_STA_REG,
					st, (st & NNP_REORDER_IND_READY_BIT) != 0U,
					1, 2000);
	if (ret)
		return ret;
	writel(slot_ddr_pa, priv->nppt_base + NNP_REORDER_IND_DATA0_REG);
	return readl_poll_timeout_atomic(priv->nppt_base + NNP_REORDER_IND_STA_REG,
					 st, (st & NNP_REORDER_IND_READY_BIT) != 0U,
					 1, 2000);
}

/* Caller holds `priv->np_ind_lock` */
static int nnp_reorder_exec_ba_cmd_locked(struct nnp_priv *priv, u8 baid,
					  u8 cmd2, u8 max_amsdu8,
					  u8 win_code3, u16 ssn12)
{
	u32 agclk, st, word;
	int ret;

	agclk = nnp_pps_agclk_get(priv, NNP_PPS_AGCLK_PPU_REORDER);
	/*
	 * `FG-NNP-WED-14`: Before `SETUP`, inspect hardware `STA_31_0 (0x1803c)`
	 * and force `FLUSH(3) + DELETE(2)` if the BAID slot is still active!
	 */
	if (cmd2 == NNP_REORDER_CMD_SETUP &&
	    (readl(priv->nppt_base + NNP_REORDER_STA_31_0_REG) &
	     BIT(baid & 0x1fU)) != 0U) {
		(void)readl_poll_timeout_atomic(
			priv->nppt_base + NNP_REORDER_BA_CMD_REG,
			st, !(st & NNP_REORDER_CMD_BUSY), 1, 1000);
		writel(NNP_REORDER_CMD_BUSY | (((u32)baid & 0x1fU) << 25) |
		       (NNP_REORDER_CMD_FLUSH << 23),
		       priv->nppt_base + NNP_REORDER_BA_CMD_REG);
		(void)readl_poll_timeout_atomic(
			priv->nppt_base + NNP_REORDER_BA_CMD_REG,
			st, !(st & NNP_REORDER_CMD_BUSY), 1, 1000);
		writel(NNP_REORDER_CMD_BUSY | (((u32)baid & 0x1fU) << 25) |
		       (NNP_REORDER_CMD_DELETE << 23),
		       priv->nppt_base + NNP_REORDER_BA_CMD_REG);
	}
	ret = readl_poll_timeout_atomic(priv->nppt_base + NNP_REORDER_BA_CMD_REG,
					st, !(st & NNP_REORDER_CMD_BUSY),
					1, 1000);
	if (!ret) {
		word = NNP_REORDER_CMD_BUSY |
		       (((u32)baid & 0x1fU) << 25) |
		       (((u32)cmd2 & 0x3U) << 23) |
		       (((u32)max_amsdu8 & 0xffU) << 15) |
		       (((u32)win_code3 & 0x7U) << 12) |
		       ((u32)ssn12 & 0x0fffU);
		writel(word, priv->nppt_base + NNP_REORDER_BA_CMD_REG);
		ret = readl_poll_timeout_atomic(
			priv->nppt_base + NNP_REORDER_BA_CMD_REG,
			st, !(st & NNP_REORDER_CMD_BUSY), 1, 1000);
		if (!ret && cmd2 == NNP_REORDER_CMD_DELETE)
			(void)readl_poll_timeout_atomic(
				priv->nppt_base + NNP_REORDER_STA_31_0_REG,
				st, !(st & BIT(baid & 0x1fU)), 1, 1000);
	}
	nnp_pps_agclk_put(priv, agclk);
	return ret;
}

/* Caller holds `vpriv->base.datapath_lock` */
static void nnp_reorder_sync_tu_aging_locked(struct nnp_kmod_priv *vpriv)
{
	struct nnp_wifi_accel_state *st = vpriv->wifi_accel;
	struct nnp_priv *priv = &vpriv->base;
	bool any_mlo = false;
	u32 tu, agclk;
	unsigned int i;

	if (!st || !st->hw_datapath_active)
		return;
	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		if (st->ba_slots[i].in_use && st->ba_slots[i].is_mlo_shared) {
			any_mlo = true;
			break;
		}
	}
	tu = any_mlo ? (st->hw_cfg.tu_aging_mlo ? st->hw_cfg.tu_aging_mlo :
			(priv->is_zx279132 ? 0x400U : 100U)) :
		       (st->hw_cfg.tu_aging_single ? st->hw_cfg.tu_aging_single :
			(priv->is_zx279132 ? 0x400U : 30U));

	mutex_lock(&priv->np_ind_lock);
	agclk = nnp_pps_agclk_get(priv, NNP_PPS_AGCLK_PPU_REORDER);
	writel(tu, priv->nppt_base + NNP_REORDER_TU_TIME_REG);
	nnp_pps_agclk_put(priv, agclk);
	mutex_unlock(&priv->np_ind_lock);
}

/* Caller holds `vpriv->base.datapath_lock` */
static void nnp_wifi_enable_sdt0_features_locked(struct nnp_kmod_priv *vpriv)
{
	struct nnp_wifi_accel_state *st = vpriv->wifi_accel;
	struct nnp_driver *drv = vpriv->v2_drv;
	u32 sup, uni_feats, woe_feats;
	u64 woe_ports_bmap = 0ULL, wired_bmap = 0x7fULL;
	unsigned int b, p;

	if (!st || !drv || !drv->fw_loaded)
		return;
	sup = drv->manifest.hdr.supported_feature_mask;
	if ((sup & NNP_FEAT_WOE) == 0U)
		return;

	for (b = 0U; b < NNP_WIFI_MAX_BANDS; ++b) {
		if (st->vports[b].registered)
			woe_ports_bmap |= BIT_ULL(st->vports[b].hw_port);
	}
	if (!woe_ports_bmap && !st->hw_datapath_active)
		return;

	if (vpriv->base.has_pon_port && vpriv->base.pon_hw_port < 64U)
		wired_bmap |= BIT_ULL(vpriv->base.pon_hw_port);

	uni_feats = sup & (BIT(0) | BIT(1) | NNP_FEAT_WOE);
	(void)nnp_drv_set_feature_ports(drv, wired_bmap, uni_feats, true);
	for (p = 0U; p < 64U; ++p) {
		if (wired_bmap & BIT_ULL(p))
			(void)nnp_drv_set_port_w1_flag(
				drv, (u8)p, NNP_SDT0_W1_FLAG_WOE_HW_TXD, true);
	}

	if (woe_ports_bmap) {
		int rc_f, rc_t, rc_v, rc_m;
		u64 rx_extra_bmap = 0ULL;
		u8 ref_hp = vpriv->base.primary_hw_port ?
			    vpriv->base.primary_hw_port :
			    NNP_DEFAULT_PRIMARY_HW_PORT;
		u32 sqm_inherit = (ref_hp < NNP_SDT0_MAX_PORTS) ?
			(drv->sdt0_mgr.active_feat_mask[ref_hp] & NNP_FEAT_SQM) :
			0U;

		woe_feats = sup & (GENMASK(5, 0) | sqm_inherit |
				   NNP_FEAT_VXLAN | NNP_FEAT_TUN_FAKEIP |
				   NNP_FEAT_WOE);
		if (vpriv->base.is_zx279132) {
			for (b = 0U; b < 2U; ++b) {
				if (st->vports[b].registered)
					rx_extra_bmap |= BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE + b);
			}
		} else {
			/*
			 * ZX279133: WOE RX Pass 1 enters SPA on ports 49/51/53,
			 * and NPPT HW BA Reorder Pass 2 re-enters on ports 16/17/18.
			 */
			for (b = 0U; b < NNP_WIFI_MAX_BANDS; ++b) {
				if (st->vports[b].registered) {
					rx_extra_bmap |= BIT_ULL(NNP_WIFI_VPORT_BAND0 + 2U * b);
					rx_extra_bmap |= BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE + b);
				}
			}
		}
		rc_f = nnp_drv_set_feature_ports(
			drv, woe_ports_bmap | rx_extra_bmap, woe_feats, true);
		for (b = 0U; b < NNP_WIFI_MAX_BANDS; ++b) {
			u8 hp = st->vports[b].hw_port;
			u8 mode2 = 0U;
			bool rx_en = st->vports[b].registered &&
				     st->vports[b].rx_offload_en;

			if (!st->vports[b].registered)
				continue;
			if (rx_en && !vpriv->base.is_zx279132) {
				if (st->vports[b].chip_gen == NNP_WOE_CHIP_CONNAC2)
					mode2 = 1U; /* +24B Connac2 */
				else if (st->vports[b].chip_gen == NNP_WOE_CHIP_CONNAC3)
					mode2 = 2U; /* +32B Connac3 */
			}
			rc_t = nnp_drv_set_port_w1_flag(
				drv, hp, NNP_SDT0_W1_FLAG_WOE_HW_TXD, true);
			rc_v = nnp_drv_set_port_w1_flag(
				drv, hp, NNP_SDT0_W1_FLAG_WOE_WCID_VFY,
				mode2 != 0U);
			rc_m = nnp_drv_set_port_woe_chip_mode(drv, hp, mode2);
			if (rc_f || rc_t || rc_v || rc_m)
				pr_warn("nnp-wifi: sdt0 sync port=%u mode=%u rc=%d/%d/%d/%d\n",
					hp, mode2, rc_f, rc_t, rc_v, rc_m);
			if (!vpriv->base.is_zx279132) {
				u8 rx_hp = (u8)(NNP_WIFI_VPORT_BAND0 + 2U * b);

				if (rx_hp != hp) {
					(void)nnp_drv_set_port_w1_flag(
						drv, rx_hp,
						NNP_SDT0_W1_FLAG_WOE_HW_TXD,
						true);
					(void)nnp_drv_set_port_w1_flag(
						drv, rx_hp,
						NNP_SDT0_W1_FLAG_WOE_WCID_VFY,
						mode2 != 0U);
					(void)nnp_drv_set_port_woe_chip_mode(
						drv, rx_hp, mode2);
				}
			}
			if (b < (vpriv->base.is_zx279132 ? 2U : NNP_WIFI_MAX_BANDS)) {
				u8 rp = (u8)(NNP_WIFI_132_RX_VPORT_BASE + b);

				/* Pass 2 receives pure 802.3 from NPPT Reorder: WCID_VFY=0, mode=0 */
				(void)nnp_drv_set_port_w1_flag(
					drv, rp, NNP_SDT0_W1_FLAG_WOE_HW_TXD, true);
				(void)nnp_drv_set_port_w1_flag(
					drv, rp, NNP_SDT0_W1_FLAG_WOE_WCID_VFY, false);
				(void)nnp_drv_set_port_woe_chip_mode(drv, rp, 0U);
			}
		}
	}
	nnp_kmod_sync_l2_bridge_ports_locked(vpriv);
}

void nnp_wifi_sync_l2_bridge_vports_locked(struct nnp_kmod_priv *vpriv,
					   int primary_br_ifindex)
{
	struct nnp_wifi_accel_state *st;
	struct nnp_driver *drv;
	unsigned int b;

	if (!vpriv || !vpriv->wifi_accel || !vpriv->v2_drv ||
	    !vpriv->v2_drv->fw_loaded)
		return;
	st = vpriv->wifi_accel;
	drv = vpriv->v2_drv;

	for (b = 0U; b < NNP_WIFI_MAX_BANDS; ++b) {
		struct net_device *ndev;
		bool bridged = false;
		u8 hp, rp;

		hp = st->vports[b].registered ?
		     st->vports[b].hw_port : (u8)(NNP_WIFI_VPORT_BAND0 + b);
		if (st->vports[b].registered) {
			rcu_read_lock();
			ndev = (st->vports[b].ifindex > 0) ?
				dev_get_by_index_rcu(&init_net,
						     st->vports[b].ifindex) : NULL;
			if (ndev && primary_br_ifindex > 0 && netif_is_bridge_port(ndev)) {
				struct net_device *br =
					netdev_master_upper_dev_get_rcu(ndev);

				if (br && br->ifindex == primary_br_ifindex)
					bridged = true;
			}
			if (!bridged && primary_br_ifindex > 0) {
				unsigned int vi;

				for (vi = 0U; vi < NNP_WIFI_MAX_VAPS; ++vi) {
					struct net_device *vndev, *vbr;

					if (!st->vaps[vi].active ||
					    st->vaps[vi].band_idx != b ||
					    st->vaps[vi].ifindex <= 0)
						continue;
					vndev = dev_get_by_index_rcu(
						&init_net, st->vaps[vi].ifindex);
					if (!vndev || !netif_is_bridge_port(vndev))
						continue;
					vbr = netdev_master_upper_dev_get_rcu(vndev);
					if (vbr && vbr->ifindex == primary_br_ifindex) {
						bridged = true;
						break;
					}
				}
				/*
				 * Cold-boot Wi-Fi L2 bridge uplift: whenever the
				 * band has no explicit non-bridged primary netdev
				 * (`vports[b].ifindex <= 0`), check whether the
				 * primary bridge contains wireless AP interfaces
				 * (`ieee80211_ptr`) so same-subnet Wi-Fi -> wired
				 * LAN/SFP traffic gets 0-CPU `SDT 1` offload even
				 * if a guest VAP was registered first (guest STAs
				 * are isolated per-WCID via `SDT 17` `bpunt=1`).
				 */
				if (!bridged && !ndev) {
					struct net_device *pbr =
						dev_get_by_index_rcu(
							&init_net,
							primary_br_ifindex);

					if (pbr && netif_is_bridge_master(pbr)) {
						struct net_device *lower;
						struct list_head *iter;

						netdev_for_each_lower_dev(
							pbr, lower, iter) {
							if (lower->ieee80211_ptr) {
								bridged = true;
								break;
							}
						}
					}
				}
			}
			rcu_read_unlock();
		}

		(void)nnp_drv_set_port_l2_bridge_enable(drv, hp, bridged);
		(void)nnp_drv_set_port_tnl_rss_enable(drv, hp, bridged);
		if (!vpriv->base.is_zx279132) {
			u8 rx_hp = (u8)(NNP_WIFI_VPORT_BAND0 + 2U * b);

			if (rx_hp != hp) {
				(void)nnp_drv_set_port_l2_bridge_enable(
					drv, rx_hp, bridged);
				(void)nnp_drv_set_port_tnl_rss_enable(
					drv, rx_hp, bridged);
			}
		}
		if (b < (vpriv->base.is_zx279132 ? 2U : NNP_WIFI_MAX_BANDS)) {
			rp = (u8)(NNP_WIFI_132_RX_VPORT_BASE + b);
			(void)nnp_drv_set_port_l2_bridge_enable(
				drv, rp, bridged);
			(void)nnp_drv_set_port_tnl_rss_enable(
				drv, rp, bridged);
		}
	}
}

static void nnp_wifi_unbind_peer_wcids(struct nnp_wifi_accel_state *st,
				       u16 peer_idx)
{
	struct nnp_wifi_peer_entry *pe = &st->peers[peer_idx];
	unsigned int i;

	if (pe->pri_wcid12 < NNP_WIFI_MAX_WCID &&
	    st->wcid_to_peer[pe->pri_wcid12] == peer_idx)
		st->wcid_to_peer[pe->pri_wcid12] = NNP_WIFI_PEER_NONE;
	if (pe->sec_wcid12 < NNP_WIFI_MAX_WCID &&
	    st->wcid_to_peer[pe->sec_wcid12] == peer_idx)
		st->wcid_to_peer[pe->sec_wcid12] = NNP_WIFI_PEER_NONE;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if (lw < NNP_WIFI_MAX_WCID && st->wcid_to_peer[lw] == peer_idx)
			st->wcid_to_peer[lw] = NNP_WIFI_PEER_NONE;
	}
}

/*
 * Flush all active 5-tuple hardware flows (`SDT 2 / SDT 3 / SDT 9`) belonging
 * to a disassociating STA (`FG-NNP-WED-16/17`). MLO link switches (`sta_mlo_update`)
 * NEVER call this helper (`FG-NNP-WED-29` 0-flush MBB update).
 * Caller holds `vpriv->base.datapath_lock`.
 */
static void nnp_wifi_flush_peer_flows_locked(struct nnp_kmod_priv *vpriv,
					     const struct nnp_wifi_peer_entry *pe)
{
	if (!vpriv || !pe)
		return;
	nnp_flow_offload_flush_wifi_peer_locked(vpriv, pe->pri_wcid12,
						pe->sta_mac, pe->mld_mac,
						pe->is_mlo != 0U);
}

static void nnp_wifi_bind_vap_locked(struct nnp_wifi_accel_state *st,
				     u8 band_idx, u8 hw_port, int ifindex,
				     u8 bss_idx, bool has_bss)
{
	unsigned int i, free_idx = NNP_WIFI_MAX_VAPS;
	unsigned int stale_idx = NNP_WIFI_MAX_VAPS;
	unsigned int matched_idx = NNP_WIFI_MAX_VAPS;
	u8 bss = bss_idx & 0x3fU;

	if (ifindex <= 0)
		return;
	for (i = 0U; i < NNP_WIFI_MAX_VAPS; ++i) {
		if (!st->vaps[i].active) {
			if (free_idx == NNP_WIFI_MAX_VAPS)
				free_idx = i;
			continue;
		}
		if (st->vaps[i].ifindex == ifindex) {
			if (matched_idx == NNP_WIFI_MAX_VAPS) {
				matched_idx = i;
				st->vaps[i].band_idx = band_idx;
				st->vaps[i].hw_port = hw_port;
				if (has_bss) {
					st->vaps[i].bss_idx = bss;
					st->vaps[i].has_bss = 1U;
				}
			} else {
				WRITE_ONCE(st->vaps[i].active, 0U);
			}
			continue;
		}
		if (has_bss && st->vaps[i].band_idx == band_idx &&
		    st->vaps[i].has_bss && st->vaps[i].bss_idx == bss) {
			/*
			 * Reassigning `(band_idx, bss)` to a newly recreated
			 * VAP netdev: update in place (or drop duplicates) so
			 * dead ifindexes never shadow live VAPs.
			 */
			if (matched_idx == NNP_WIFI_MAX_VAPS) {
				matched_idx = i;
				st->vaps[i].hw_port = hw_port;
				WRITE_ONCE(st->vaps[i].ifindex, ifindex);
			} else {
				WRITE_ONCE(st->vaps[i].active, 0U);
			}
			continue;
		}
		if (stale_idx == NNP_WIFI_MAX_VAPS) {
			rcu_read_lock();
			if (!dev_get_by_index_rcu(&init_net,
						  st->vaps[i].ifindex))
				stale_idx = i;
			rcu_read_unlock();
		}
	}
	if (matched_idx < NNP_WIFI_MAX_VAPS)
		return;
	if (free_idx == NNP_WIFI_MAX_VAPS)
		free_idx = stale_idx;
	if (free_idx < NNP_WIFI_MAX_VAPS) {
		st->vaps[free_idx].band_idx = band_idx;
		st->vaps[free_idx].hw_port = hw_port;
		st->vaps[free_idx].bss_idx = has_bss ? bss : 0U;
		st->vaps[free_idx].has_bss = has_bss ? 1U : 0U;
		WRITE_ONCE(st->vaps[free_idx].ifindex, ifindex);
		smp_wmb();
		WRITE_ONCE(st->vaps[free_idx].active, 1U);
	}
}

static int nnp_wifi_lookup_vap_ifindex_rcu(const struct nnp_wifi_accel_state *st,
					   u8 band_idx, u8 bss_idx)
{
	unsigned int i;

	for (i = 0U; i < NNP_WIFI_MAX_VAPS; ++i) {
		if (!READ_ONCE(st->vaps[i].active))
			continue;
		if (READ_ONCE(st->vaps[i].band_idx) == band_idx &&
		    READ_ONCE(st->vaps[i].has_bss) &&
		    READ_ONCE(st->vaps[i].bss_idx) == (bss_idx & 0x3fU)) {
			int ifidx = READ_ONCE(st->vaps[i].ifindex);

			if (ifidx > 0 && dev_get_by_index_rcu(&init_net, ifidx))
				return ifidx;
		}
	}
	return 0;
}

static void nnp_wifi_teardown_peer_locked(struct nnp_kmod_priv *vpriv,
					  struct nnp_wifi_accel_state *st,
					  u16 slot, u16 *out_clear_plcr_meter)
{
	struct nnp_wifi_peer_entry *pe = &st->peers[slot];
	unsigned int i;

	if (pe->sdt12_installed && vpriv->v2_drv && vpriv->v2_drv->fw_loaded) {
		(void)nnp_zcam5120_delete(
			&vpriv->v2_drv->zcam_ledger,
			NNP_SDT12_WOE_STA_SDT_NO,
			pe->sdt12_key_rw8, 8U,
			vpriv->v2_drv->hw_ops.zcam_write_entry,
			vpriv->v2_drv->hw_ctx);
	}
	(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, NULL, 0U);
	if (pe->sec_valid && pe->sec_wcid12 > 0U &&
	    pe->sec_wcid12 < NNP_WIFI_MAX_WCID &&
	    pe->sec_wcid12 != pe->pri_wcid12)
		(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->sec_wcid12,
						      NULL, 0U);
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if (lw > 0U && lw < NNP_WIFI_MAX_WCID)
			(void)nnp_wifi_write_sdt17_row_locked(
				vpriv, lw, NULL, 0U);
	}
	nnp_wifi_flush_peer_flows_locked(vpriv, pe);
	if (out_clear_plcr_meter && pe->enable_plcr &&
	    pe->plcr_meter12 >= NNP_WIFI_PLCR_METER_BASE &&
	    pe->plcr_meter12 < NNP_WIFI_PLCR_METER_BASE +
			       NNP_WIFI_PLCR_METER_COUNT)
		*out_clear_plcr_meter = pe->plcr_meter12;
	st->wcid_ba_tx_mask[pe->pri_wcid12] = 0U;
	if (pe->sec_valid && pe->sec_wcid12 > 0U &&
	    pe->sec_wcid12 < NNP_WIFI_MAX_WCID)
		st->wcid_ba_tx_mask[pe->sec_wcid12] = 0U;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if (lw > 0U && lw < NNP_WIFI_MAX_WCID)
			st->wcid_ba_tx_mask[lw] = 0U;
	}
	spin_lock_bh(&st->peer_lock);
	nnp_wifi_unbind_peer_wcids(st, slot);
	WRITE_ONCE(pe->occupied, 0U);
	smp_wmb();
	memset(pe, 0, sizeof(*pe));
	spin_unlock_bh(&st->peer_lock);
}

static bool nnp_wifi_peer_matches_cfg_mac(const struct nnp_wifi_peer_entry *pe,
					  const struct nnp_wifi_sta_cfg *cfg)
{
	if (!pe->occupied || !cfg)
		return false;
	if (cfg->is_mlo && pe->is_mlo &&
	    is_valid_ether_addr(cfg->mld_mac) &&
	    ether_addr_equal(pe->mld_mac, cfg->mld_mac))
		return true;
	if (is_valid_ether_addr(cfg->sta_mac) &&
	    ether_addr_equal(pe->sta_mac, cfg->sta_mac))
		return true;
	return false;
}

static bool nnp_wifi_peer_owns_wcid(const struct nnp_wifi_peer_entry *pe,
				    u16 wcid12)
{
	unsigned int i;

	if (!pe->occupied || wcid12 == 0U)
		return false;
	if (pe->pri_wcid12 == wcid12 ||
	    (pe->sec_valid && pe->sec_wcid12 == wcid12))
		return true;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		if ((pe->valid_links_mask & BIT(i)) &&
		    pe->link_wcids12[i] == wcid12)
			return true;
	}
	return false;
}

/* =========================================================================
 * Narrow 6-Function `struct nnp_wifi_accel_ops` Implementation
 * ========================================================================= */

int nnp_wifi_register_vport(u8 band_idx, u8 chip_gen,
			    struct net_device *netdev,
			    bool rx_offload_en, u8 *out_hw_port)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	bool need_flush = false;
	u8 hw_port;

	if (band_idx >= NNP_WIFI_MAX_BANDS || chip_gen > NNP_WOE_CHIP_QCA32B)
		return -EINVAL;
	if (netdev && netdev->reg_state > NETREG_REGISTERED)
		return -ENODEV;
	hw_port = (u8)(NNP_WIFI_VPORT_BAND0 + band_idx);

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	if (vpriv->base.is_zx279132 && band_idx >= 2U) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ERANGE;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	if (netdev) {
		st->vports[band_idx].registered = 1U;
		st->vports[band_idx].rx_offload_en = rx_offload_en ? 1U : 0U;
		st->vports[band_idx].chip_gen = chip_gen;
		st->vports[band_idx].hw_port = hw_port;
		if (st->vports[band_idx].ifindex <= 0) {
			st->vports[band_idx].ifindex = netdev->ifindex;
		} else {
			bool live;

			rcu_read_lock();
			live = dev_get_by_index_rcu(&init_net,
						    st->vports[band_idx].ifindex) != NULL;
			rcu_read_unlock();
			if (!live)
				st->vports[band_idx].ifindex = netdev->ifindex;
		}
		nnp_wifi_bind_vap_locked(st, band_idx, hw_port,
					 netdev->ifindex, 0U, false);
		nnp_wifi_enable_sdt0_features_locked(vpriv);
	} else {
		unsigned int vi;

		for (vi = 0U; vi < NNP_WIFI_MAX_VAPS; ++vi) {
			if (st->vaps[vi].active && st->vaps[vi].band_idx == band_idx)
				memset(&st->vaps[vi], 0, sizeof(st->vaps[vi]));
		}
		st->vports[band_idx].registered = 0U;
		st->vports[band_idx].rx_offload_en = 0U;
		st->vports[band_idx].ifindex = 0;
		nnp_kmod_sync_l2_bridge_ports_locked(vpriv);
		need_flush = true;
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	if (need_flush)
		nnp_flow_offload_flush_port(&vpriv->base, hw_port);
	mutex_unlock(&g_wifi_bind_lock);

	if (out_hw_port)
		*out_hw_port = hw_port;
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_register_vport);

int nnp_wifi_sta_upsert(const struct nnp_wifi_sta_cfg *cfg)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_wifi_peer_entry *pe = NULL;
	const u8 *match_mac;
	u16 slot = NNP_WIFI_PEER_NONE, wcid_slot = NNP_WIFI_PEER_NONE;
	u16 free_slot = NNP_WIFI_PEER_NONE, i;
	u16 clear_plcr_meter = 0U, clear_plcr_meter2 = 0U;
	bool keep_plcr = false, keep_sec = false;
	u16 keep_plcr_meter = 0U, keep_sec_wcid = 0U, keep_mld_group = 0U;
	u8 keep_sec_band = 0U, keep_sec_bss = 0U, keep_tid_steer = 0U;
	int ret = 0;

	if (!cfg || cfg->band_idx >= NNP_WIFI_MAX_BANDS ||
	    cfg->wcid12 == 0U || cfg->wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;
	match_mac = cfg->is_mlo ? cfg->mld_mac : cfg->sta_mac;
	if (!is_valid_ether_addr(match_mac))
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	if (vpriv->base.is_zx279132 && cfg->band_idx >= 2U) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ERANGE;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;

	/*
	 * V1-2 MBB roam protection:
	 *  - On `remove`, match STRICTLY by owned WCID (`pri_wcid12` /
	 *    `sec_wcid12` / `link_wcids12`), never by `sta_mac` alone, so a
	 *    delayed teardown for `wcid_old` never deletes a newly roamed
	 *    active STA holding `wcid_new`.
	 *  - On `upsert`, locate both any MAC-matched slot and any separate
	 *    stale slot reusing `cfg->wcid12`.
	 */
	if (cfg->remove) {
		u16 by_wcid = st->wcid_to_peer[cfg->wcid12];
		bool wcid_owned_by_other = false;

		if (by_wcid < NNP_WIFI_MAX_PEERS &&
		    nnp_wifi_peer_owns_wcid(&st->peers[by_wcid], cfg->wcid12)) {
			if (nnp_wifi_peer_matches_cfg_mac(&st->peers[by_wcid],
							  cfg))
				slot = by_wcid;
			else
				wcid_owned_by_other = true;
		}
		if (slot == NNP_WIFI_PEER_NONE && !wcid_owned_by_other) {
			for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
				if (!nnp_wifi_peer_owns_wcid(&st->peers[i],
							     cfg->wcid12))
					continue;
				if (nnp_wifi_peer_matches_cfg_mac(&st->peers[i],
								  cfg)) {
					slot = i;
					break;
				}
				wcid_owned_by_other = true;
			}
		}

		if (slot != NNP_WIFI_PEER_NONE) {
			pe = &st->peers[slot];
			if (pe->pri_wcid12 == cfg->wcid12) {
				nnp_wifi_teardown_peer_locked(
					vpriv, st, slot, &clear_plcr_meter);
			} else {
				/* Secondary/link WCID removal only; keep primary */
				(void)nnp_wifi_write_sdt17_row_locked(
					vpriv, cfg->wcid12, NULL, 0U);
				st->wcid_ba_tx_mask[cfg->wcid12] = 0U;
				if (st->wcid_to_peer[cfg->wcid12] == slot)
					st->wcid_to_peer[cfg->wcid12] =
						NNP_WIFI_PEER_NONE;
				if (pe->sec_valid &&
				    pe->sec_wcid12 == cfg->wcid12) {
					pe->sec_valid = 0U;
					pe->sec_wcid12 = 0U;
					pe->mlo_ext32 = nnp_woe_pack_mlo_ext32(
						false, pe->chip_gen, 0U, 0U,
						0U, 0U);
					(void)nnp_wifi_upsert_sdt12_peer_locked(
						vpriv, pe);
				}
				for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
					if (pe->link_wcids12[i] == cfg->wcid12) {
						pe->link_wcids12[i] = 0U;
						pe->valid_links_mask &=
							(u8)~BIT(i);
					}
				}
			}
		} else if (!wcid_owned_by_other) {
			(void)nnp_wifi_write_sdt17_row_locked(vpriv, cfg->wcid12,
							      NULL, 0U);
			st->wcid_ba_tx_mask[cfg->wcid12] = 0U;
		}
		goto out_unlock;
	}

	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		if (!st->peers[i].occupied) {
			if (free_slot == NNP_WIFI_PEER_NONE)
				free_slot = i;
			continue;
		}
		if (slot == NNP_WIFI_PEER_NONE &&
		    ((cfg->is_mlo && st->peers[i].is_mlo &&
		      ether_addr_equal(st->peers[i].mld_mac, cfg->mld_mac)) ||
		     ether_addr_equal(st->peers[i].sta_mac, cfg->sta_mac)))
			slot = i;
		if (wcid_slot == NNP_WIFI_PEER_NONE &&
		    nnp_wifi_peer_owns_wcid(&st->peers[i], cfg->wcid12))
			wcid_slot = i;
	}

	/* Evict unrelated stale peer still holding cfg->wcid12 */
	if (wcid_slot != NNP_WIFI_PEER_NONE && wcid_slot != slot) {
		nnp_wifi_teardown_peer_locked(vpriv, st, wcid_slot,
					      &clear_plcr_meter2);
		if (free_slot == NNP_WIFI_PEER_NONE)
			free_slot = wcid_slot;
	}

	if (slot == NNP_WIFI_PEER_NONE) {
		if (free_slot == NNP_WIFI_PEER_NONE) {
			ret = -ENOSPC;
			goto out_unlock;
		}
		slot = free_slot;
		memset(&st->peers[slot], 0, sizeof(st->peers[slot]));
	} else {
		struct nnp_wifi_peer_entry *old = &st->peers[slot];
		bool wcid_changed = (old->pri_wcid12 != cfg->wcid12);
		bool link_changed = wcid_changed ||
				    (old->pri_band2 != cfg->band_idx) ||
				    (old->pri_bss6 != (cfg->bss_idx & 0x3fU)) ||
				    (old->bss_vid12 != (cfg->bss_vid12 & 0x0fffU));
		bool isolate_on = (!old->bridge_punt_cpu &&
				   cfg->bridge_punt_cpu) ||
				  (!old->ap_isolation && cfg->ap_isolation);

		if (wcid_changed) {
			/*
			 * V1-2 MBB roam (`wcid_old -> wcid_new`): synchronously
			 * clear `SDT 17[wcid_old]`, flush flows bound to old
			 * WCID, and clear old PLCR meter state.
			 */
			(void)nnp_wifi_write_sdt17_row_locked(
				vpriv, old->pri_wcid12, NULL, 0U);
			st->wcid_ba_tx_mask[old->pri_wcid12] = 0U;
			if (old->sec_valid && old->sec_wcid12 > 0U &&
			    old->sec_wcid12 < NNP_WIFI_MAX_WCID &&
			    old->sec_wcid12 != cfg->wcid12) {
				(void)nnp_wifi_write_sdt17_row_locked(
					vpriv, old->sec_wcid12, NULL, 0U);
				st->wcid_ba_tx_mask[old->sec_wcid12] = 0U;
			}
			for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
				u16 lw = old->link_wcids12[i];

				if (lw > 0U && lw < NNP_WIFI_MAX_WCID &&
				    lw != cfg->wcid12) {
					(void)nnp_wifi_write_sdt17_row_locked(
						vpriv, lw, NULL, 0U);
					st->wcid_ba_tx_mask[lw] = 0U;
				}
			}
			nnp_wifi_flush_peer_flows_locked(vpriv, old);
			if (old->enable_plcr &&
			    old->plcr_meter12 >= NNP_WIFI_PLCR_METER_BASE &&
			    old->plcr_meter12 < NNP_WIFI_PLCR_METER_BASE +
						NNP_WIFI_PLCR_METER_COUNT &&
			    !(cfg->enable_plcr &&
			      (cfg->plcr_meter12 & 0x0fffU) == old->plcr_meter12))
				clear_plcr_meter = old->plcr_meter12;
		} else {
			keep_plcr = (old->enable_plcr != 0U) &&
				    !cfg->enable_plcr && !cfg->plcr_meter12;
			keep_plcr_meter = old->plcr_meter12;
			keep_sec = cfg->is_mlo && !cfg->sec_valid &&
				   old->is_mlo && (old->sec_valid != 0U) &&
				   old->sec_wcid12 > 0U &&
				   old->sec_wcid12 < NNP_WIFI_MAX_WCID;
			keep_sec_wcid = old->sec_wcid12;
			keep_sec_band = old->sec_band2;
			keep_sec_bss = old->sec_bss6;
			keep_tid_steer = old->tid_steer_mask8;
			keep_mld_group = !cfg->mld_group10 ? old->mld_group10 : 0U;
			if (link_changed || isolate_on)
				nnp_wifi_flush_peer_flows_locked(vpriv, old);
		}
		if (link_changed && cfg->vap_ifindex <= 0)
			WRITE_ONCE(old->vap_ifindex, 0);
		nnp_wifi_unbind_peer_wcids(st, slot);
	}

	pe = &st->peers[slot];
	if (cfg->vap_ifindex > 0) {
		nnp_wifi_bind_vap_locked(
			st, cfg->band_idx,
			(u8)(NNP_WIFI_VPORT_BAND0 + cfg->band_idx),
			cfg->vap_ifindex, cfg->bss_idx, true);
		WRITE_ONCE(pe->vap_ifindex, cfg->vap_ifindex);
		nnp_wifi_sync_l2_bridge_vports_locked(
			vpriv, READ_ONCE(vpriv->l2_br_ifindex));
	} else if (pe->vap_ifindex <= 0) {
		int resolved;

		rcu_read_lock();
		resolved = nnp_wifi_lookup_vap_ifindex_rcu(
			st, cfg->band_idx, cfg->bss_idx);
		rcu_read_unlock();
		if (resolved > 0)
			WRITE_ONCE(pe->vap_ifindex, resolved);
	}
	spin_lock_bh(&st->peer_lock);
	memcpy(pe->sta_mac, cfg->sta_mac, ETH_ALEN);
	memcpy(pe->mld_mac, cfg->is_mlo ? cfg->mld_mac : cfg->sta_mac, ETH_ALEN);
	pe->pri_wcid12 = cfg->wcid12;
	pe->pri_band2 = cfg->band_idx;
	pe->pri_vport6 = (u8)(NNP_WIFI_VPORT_BAND0 + cfg->band_idx);
	pe->pri_bss6 = cfg->bss_idx & 0x3fU;
	pe->bss_vid12 = cfg->bss_vid12 & 0x0fffU;
	pe->chip_gen = cfg->chip_gen;
	pe->authorized = cfg->authorized ? 1U : 0U;
	pe->is_mlo = cfg->is_mlo ? 1U : 0U;
	pe->ap_isolation = cfg->ap_isolation ? 1U : 0U;
	pe->bridge_punt_cpu = cfg->bridge_punt_cpu ? 1U : 0U;
	pe->ba_tx_mask8 = cfg->ba_tx_mask8 | st->wcid_ba_tx_mask[cfg->wcid12];
	st->wcid_ba_tx_mask[cfg->wcid12] = pe->ba_tx_mask8;
	pe->enable_plcr = keep_plcr ? 1U : (cfg->enable_plcr ? 1U : 0U);
	pe->plcr_meter12 = keep_plcr ? keep_plcr_meter :
				       (cfg->plcr_meter12 & 0x0fffU);
	pe->mld_group10 = cfg->mld_group10 ? (cfg->mld_group10 & 0x03ffU) :
			  (keep_mld_group ? keep_mld_group :
					    ((slot + 1U) & 0x03ffU));
	if (keep_sec) {
		pe->sec_valid = 1U;
		pe->sec_band2 = keep_sec_band & 0x3U;
		pe->sec_bss6 = keep_sec_bss & 0x3fU;
		pe->tid_steer_mask8 = keep_tid_steer;
		pe->sec_wcid12 = keep_sec_wcid;
	} else {
		pe->sec_valid = (cfg->is_mlo && cfg->sec_valid &&
				 cfg->sec_wcid12 > 0U &&
				 cfg->sec_wcid12 < NNP_WIFI_MAX_WCID) ? 1U : 0U;
		pe->sec_band2 = cfg->sec_band2 & 0x3U;
		pe->sec_bss6 = cfg->sec_bss6 & 0x3fU;
		pe->tid_steer_mask8 = cfg->tid_steer_mask8;
		pe->sec_wcid12 = pe->sec_valid ? cfg->sec_wcid12 : 0U;
	}
	pe->valid_links_mask = cfg->valid_links_mask;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i)
		pe->link_wcids12[i] = cfg->link_wcids12[i];

	pe->mlo_ext32 = nnp_woe_pack_mlo_ext32(pe->sec_valid != 0U,
					       pe->chip_gen,
					       pe->tid_steer_mask8,
					       pe->sec_bss6,
					       pe->sec_band2,
					       pe->sec_wcid12);
	smp_wmb();
	WRITE_ONCE(pe->occupied, 1U);

	st->wcid_to_peer[pe->pri_wcid12] = slot;
	if (pe->sec_valid)
		st->wcid_to_peer[pe->sec_wcid12] = slot;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if ((pe->valid_links_mask & BIT(i)) &&
		    lw > 0U && lw < NNP_WIFI_MAX_WCID)
			st->wcid_to_peer[lw] = slot;
	}
	spin_unlock_bh(&st->peer_lock);

	ret = nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	if (!ret) {
		(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
						      pe->pri_band2);
		for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
			u16 lw = pe->link_wcids12[i];

			if ((pe->valid_links_mask & BIT(i)) &&
			    lw > 0U && lw < NNP_WIFI_MAX_WCID &&
			    lw != pe->pri_wcid12)
				(void)nnp_wifi_write_sdt17_row_locked(
					vpriv, lw, pe, (u8)i);
		}
		nnp_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	}

out_unlock:
	if (vpriv->v2_drv) {
		if (clear_plcr_meter)
			(void)nnp_drv_plcr_meter_set(vpriv->v2_drv,
						     clear_plcr_meter,
						     0U, 0U, 0U, 0U);
		if (clear_plcr_meter2 && clear_plcr_meter2 != clear_plcr_meter)
			(void)nnp_drv_plcr_meter_set(vpriv->v2_drv,
						     clear_plcr_meter2,
						     0U, 0U, 0U, 0U);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_upsert);

static u32 nnp_wifi_plcr_burst_bytes(u32 kbps, u32 burst_ms)
{
	u32 eff_ms = clamp_t(u32, burst_ms ? burst_ms : 20U, 1U, 1000U);
	u64 bytes = div_u64((u64)kbps * (u64)eff_ms * 1000ULL, 8000ULL);

	return (u32)clamp_t(u64, bytes, 2048ULL, (u64)NNP_PLCR_BURST24_MAX);
}

int nnp_wifi_sta_set_plcr(u16 wcid12, u32 kbps, u32 burst_ms)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_wifi_peer_entry *pe;
	u16 slot, meter_id;
	u32 burst_bytes;
	int ret = 0;

	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel || !vpriv->v2_drv) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	slot = st->wcid_to_peer[wcid12];
	if (slot == NNP_WIFI_PEER_NONE || slot >= NNP_WIFI_PLCR_METER_COUNT ||
	    !st->peers[slot].occupied) {
		mutex_unlock(&vpriv->base.datapath_lock);
		mutex_unlock(&g_wifi_bind_lock);
		return (slot == NNP_WIFI_PEER_NONE) ? -ENOENT : -ENOSPC;
	}
	meter_id = (u16)(NNP_WIFI_PLCR_METER_BASE + slot);
	pe = &st->peers[slot];

	if (kbps == 0U) {
		if (pe->enable_plcr || pe->plcr_meter12) {
			pe->enable_plcr = 0U;
			pe->plcr_meter12 = 0U;
			ret = nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		}
		/*
		 * Break-Before-Release: SDT 12 enable_plcr is cleared first,
		 * then nnp_drv_plcr_meter_set(..., 0, 0, 0, 0) clears Stage-2
		 * bind_w3 BIT(22) (enabled=0 bypass) + releases plcr_shadow
		 * and rebinds SE_STAT SDT 0x1d atomically.
		 */
		(void)nnp_drv_plcr_meter_set(vpriv->v2_drv, meter_id,
					     0U, 0U, 0U, 0U);
		mutex_unlock(&vpriv->base.datapath_lock);
		mutex_unlock(&g_wifi_bind_lock);
		return ret;
	}

	/* Make-Before-Enable: program SE PLCR profile & binding before arming SDT 12 */
	burst_bytes = nnp_wifi_plcr_burst_bytes(kbps, burst_ms);
	ret = nnp_drv_plcr_meter_set(vpriv->v2_drv, meter_id,
				     kbps, burst_bytes, kbps, burst_bytes);
	if (!ret) {
		pe->enable_plcr = 1U;
		pe->plcr_meter12 = meter_id;
		ret = nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_set_plcr);

void nnp_wifi_sta_plcr_reset_all(void)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	u16 clear_mask[4] = {};
	u16 i;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_PLCR_METER_COUNT && i < NNP_WIFI_MAX_PEERS; ++i) {
		struct nnp_wifi_peer_entry *pe = &st->peers[i];

		if (pe->occupied && pe->enable_plcr) {
			pe->enable_plcr = 0U;
			pe->plcr_meter12 = 0U;
			(void)nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
			clear_mask[i >> 4] |= (u16)BIT(i & 15U);
		}
	}
	if (vpriv->v2_drv) {
		for (i = 0U; i < NNP_WIFI_PLCR_METER_COUNT; ++i) {
			if (clear_mask[i >> 4] & BIT(i & 15U))
				(void)nnp_drv_plcr_meter_set(
					vpriv->v2_drv,
					(u16)(NNP_WIFI_PLCR_METER_BASE + i),
					0U, 0U, 0U, 0U);
		}
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_plcr_reset_all);

int nnp_wifi_l2_fdb_touch(const u8 mac[6])
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	u16 i;
	int ret = -ENOENT;

	if (!mac || !is_valid_ether_addr(mac))
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		struct nnp_wifi_peer_entry *pe = &st->peers[i];

		if (!pe->occupied)
			continue;
		if (ether_addr_equal(pe->sta_mac, mac) ||
		    (pe->is_mlo && ether_addr_equal(pe->mld_mac, mac))) {
			if (pe->authorized && !pe->sdt12_installed)
				(void)nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
			ret = 0;
			break;
		}
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_l2_fdb_touch);

int nnp_wifi_get_wired_pressure(struct nnp_wifi_wired_pressure *out)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_priv *priv;
	u32 bmu_free = 0U, bmu_total = 0U, qmg_wm = 0U;
	bool tx_p, rx_p;
	u8 lvl = 0U;

	if (!out)
		return -EINVAL;
	memset(out, 0, sizeof(*out));

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	priv = &vpriv->base;
	if (priv->nppt_base) {
		bmu_free = readl(priv->nppt_base + NNP_BMU_BPPE_CNT) & 0x3fffU;
		qmg_wm = readl(priv->nppt_base + NNP_QMG_WATERMARK);
	}
	bmu_total = priv->bmu_normal_count;
	tx_p = READ_ONCE(priv->xmac_tx_pause);
	rx_p = READ_ONCE(priv->xmac_rx_pause);
	mutex_unlock(&g_wifi_bind_lock);

	if (bmu_total > 0U) {
		if (bmu_free < (bmu_total >> 2) ||
		    (rx_p && bmu_free < (bmu_total >> 1)))
			lvl = 2U;
		else if (bmu_free < (bmu_total >> 1))
			lvl = 1U;
	}

	out->bmu_free = bmu_free;
	out->bmu_total = bmu_total;
	out->qmg_wm = qmg_wm;
	out->tx_pause = tx_p ? 1U : 0U;
	out->rx_pause = rx_p ? 1U : 0U;
	out->pressure_level = lvl;
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_get_wired_pressure);

int nnp_wifi_sta_mlo_update(const u8 mld_mac[6],
			    const struct nnp_wifi_mlo_links *links)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_wifi_peer_entry *pe = NULL;
	unsigned int i;
	int ret = -ENOENT;

	if (!mld_mac || !links || !is_valid_ether_addr(mld_mac) ||
	    links->pri_wcid12 == 0U || links->pri_wcid12 >= NNP_WIFI_MAX_WCID ||
	    links->pri_band2 >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		if (!st->peers[i].occupied)
			continue;
		if (ether_addr_equal(st->peers[i].mld_mac, mld_mac) ||
		    ether_addr_equal(st->peers[i].sta_mac, mld_mac)) {
			pe = &st->peers[i];
			break;
		}
	}
	if (!pe)
		goto out_unlock;

	spin_lock_bh(&st->peer_lock);
	pe->is_mlo = 1U;
	pe->pri_wcid12 = links->pri_wcid12;
	pe->pri_band2 = links->pri_band2;
	pe->pri_vport6 = links->pri_vport6 ? links->pri_vport6 :
			 (u8)(NNP_WIFI_VPORT_BAND0 + links->pri_band2);
	pe->pri_bss6 = links->pri_bss6 & 0x3fU;
	pe->chip_gen = links->chip_gen;
	pe->sec_valid = (links->sec_valid && links->sec_wcid12 > 0U &&
			 links->sec_wcid12 < NNP_WIFI_MAX_WCID) ? 1U : 0U;
	pe->sec_wcid12 = pe->sec_valid ? links->sec_wcid12 : 0U;
	pe->sec_band2 = links->sec_band2 & 0x3U;
	pe->sec_bss6 = links->sec_bss6 & 0x3fU;
	pe->tid_steer_mask8 = links->tid_steer_mask;
	pe->ba_tx_mask8 |= st->wcid_ba_tx_mask[pe->pri_wcid12];
	if (pe->sec_valid)
		pe->ba_tx_mask8 |= st->wcid_ba_tx_mask[pe->sec_wcid12];

	pe->mlo_ext32 = nnp_woe_pack_mlo_ext32(pe->sec_valid != 0U,
					       pe->chip_gen,
					       pe->tid_steer_mask8,
					       pe->sec_bss6,
					       pe->sec_band2,
					       pe->sec_wcid12);
	st->wcid_to_peer[pe->pri_wcid12] = (u16)i;
	if (pe->sec_valid)
		st->wcid_to_peer[pe->sec_wcid12] = (u16)i;
	spin_unlock_bh(&st->peer_lock);

	/* Zero-flush MBB update of `SDT 12` (`w0`, `w3`) & `SDT 4` (`w0`, `w6`, `w7`) */
	ret = nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	nnp_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
					      pe->pri_band2);
	if (pe->sec_valid)
		(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->sec_wcid12, pe,
						      pe->sec_band2);

out_unlock:
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_mlo_update);

int nnp_wifi_tx_ba_set(u16 wcid12, u8 tid3, bool operational)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	u16 peer_idx;
	u8 bit;

	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID || tid3 > 7U)
		return -EINVAL;
	bit = (u8)BIT(tid3);

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	if (operational)
		st->wcid_ba_tx_mask[wcid12] |= bit;
	else
		st->wcid_ba_tx_mask[wcid12] &= (u8)~bit;

	peer_idx = st->wcid_to_peer[wcid12];
	if (peer_idx < NNP_WIFI_MAX_PEERS && st->peers[peer_idx].occupied) {
		struct nnp_wifi_peer_entry *pe = &st->peers[peer_idx];

		spin_lock_bh(&st->peer_lock);
		if (operational)
			pe->ba_tx_mask8 |= bit;
		else
			pe->ba_tx_mask8 &= (u8)~bit;
		spin_unlock_bh(&st->peer_lock);
		(void)nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		nnp_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_tx_ba_set);

static int nnp_find_ba_slot_locked(const struct nnp_wifi_accel_state *st,
				   const struct nnp_wifi_rx_ba_req *req)
{
	unsigned int i, j, k;

	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		const struct nnp_wifi_ba_slot *bs = &st->ba_slots[i];

		if (!bs->in_use || bs->tid3 != req->tid3)
			continue;
		if (bs->primary_wcid12 == req->primary_wcid12)
			return (int)i;
		for (j = 0U; j < bs->num_links; ++j) {
			if (bs->link_wcids12[j] == req->primary_wcid12)
				return (int)i;
			for (k = 0U; k < req->num_links &&
				     k < NNP_WIFI_MAX_MLO_LINKS; ++k) {
				if (req->link_wcids12[k] > 0U &&
				    bs->link_wcids12[j] == req->link_wcids12[k])
					return (int)i;
			}
		}
	}
	return -1;
}

int nnp_wifi_rx_ba_cmd(struct nnp_wifi_rx_ba_req *req)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_wifi_ba_slot *bs;
	int baid;
	unsigned int i;
	int ret = 0;

	if (!req || req->tid3 > 7U || req->primary_wcid12 == 0U ||
	    req->primary_wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	req->evicted = 0U;
	req->evicted_tid3 = 0U;
	req->evicted_wcid12 = 0U;
	baid = nnp_find_ba_slot_locked(st, req);

	if (req->op == NNP_WIFI_RX_BA_SETUP) {
		u16 clamped_win = 64U;
		u8 win_code = nnp_wifi_win_size_to_code(req->win_size,
							&clamped_win);
		u16 slot_val;

		if (baid < 0) {
			u32 max_baids = st->max_hw_baids ?
					min_t(u32, st->max_hw_baids,
					      NNP_WIFI_MAX_HW_BAIDS) :
					NNP_WIFI_MAX_HW_BAIDS;

			for (i = 0U; i < max_baids; ++i) {
				if (!st->ba_slots[i].in_use) {
					baid = (int)i;
					break;
				}
			}
			/* V2-4: 32 HW BAID 30s LRU eviction (downgrade oldest idle) */
			if (baid < 0 && max_baids > 0U) {
				int lru_stale = -1, lru_any = -1;
				unsigned long stale_ts = 0UL, any_ts = 0UL;
				unsigned long now = jiffies;

				for (i = 0U; i < max_baids; ++i) {
					unsigned long ts =
						st->ba_slots[i].last_used_jiffies;

					if (lru_any < 0 || time_before(ts, any_ts)) {
						lru_any = (int)i;
						any_ts = ts;
					}
					if (time_after_eq(now, ts + 30UL * HZ) &&
					    (lru_stale < 0 ||
					     time_before(ts, stale_ts))) {
						lru_stale = (int)i;
						stale_ts = ts;
					}
				}
				baid = (lru_stale >= 0) ? lru_stale : lru_any;
				if (baid >= 0) {
					req->evicted = 1U;
					req->evicted_wcid12 =
						st->ba_slots[baid].primary_wcid12;
					req->evicted_tid3 =
						st->ba_slots[baid].tid3;
				}
			}
		}
		if (baid < 0) {
			ret = -ENOSPC;
			goto out_unlock;
		}
		bs = &st->ba_slots[baid];
		if (bs->in_use) {
			for (i = 0U; i < bs->num_links; ++i) {
				u16 ow = bs->link_wcids12[i];

				if (ow > 0U && ow < NNP_WIFI_MAX_WCID) {
					st->sdt18_shadow[ow][bs->tid3] = 0U;
					(void)nnp_wifi_write_sdt18_row_locked(
						vpriv, ow);
				}
			}
			mutex_lock(&vpriv->base.np_ind_lock);
			(void)nnp_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, NNP_REORDER_CMD_FLUSH,
				0U, 0U, 0U);
			(void)nnp_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, NNP_REORDER_CMD_DELETE,
				0U, 0U, 0U);
			mutex_unlock(&vpriv->base.np_ind_lock);
		}

		memset(bs, 0, sizeof(*bs));
		bs->in_use = 1U;
		bs->is_mlo_shared = req->is_mlo_shared ? 1U : 0U;
		bs->tid3 = req->tid3;
		bs->primary_wcid12 = req->primary_wcid12;
		bs->ssn12 = req->ssn12 & 0x0fffU;
		bs->win_size = clamped_win;
		bs->win_code3 = win_code;
		bs->last_used_jiffies = jiffies;
		if (req->num_links > 0U) {
			bs->num_links = min_t(u8, req->num_links,
					      NNP_WIFI_MAX_MLO_LINKS);
			for (i = 0U; i < bs->num_links; ++i)
				bs->link_wcids12[i] = req->link_wcids12[i];
		} else {
			bs->num_links = 1U;
			bs->link_wcids12[0] = req->primary_wcid12;
		}

		mutex_lock(&vpriv->base.np_ind_lock);
		ret = nnp_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, NNP_REORDER_CMD_SETUP,
			NNP_REORDER_DEF_MAX_AMSDU, win_code, bs->ssn12);
		mutex_unlock(&vpriv->base.np_ind_lock);
		if (ret) {
			memset(bs, 0, sizeof(*bs));
			goto out_unlock;
		}

		slot_val = NNP_WIFI_SDT18_TID_VALID |
			   (bs->is_mlo_shared ? NNP_WIFI_SDT18_TID_MLO : 0U) |
			   ((u16)(win_code & 0x7U) << NNP_WIFI_SDT18_WIN_SHIFT) |
			   ((u16)baid & NNP_WIFI_SDT18_BAID_MASK);
		for (i = 0U; i < bs->num_links; ++i) {
			u16 lw = bs->link_wcids12[i];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID) {
				st->sdt18_shadow[lw][bs->tid3] = slot_val;
				(void)nnp_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		nnp_reorder_sync_tu_aging_locked(vpriv);
		req->out_baid = (u8)baid;
	} else if (req->op == NNP_WIFI_RX_BA_BAR_SSN) {
		if (baid < 0) {
			ret = -ENOENT;
			goto out_unlock;
		}
		bs = &st->ba_slots[baid];
		bs->ssn12 = req->ssn12 & 0x0fffU;
		bs->last_used_jiffies = jiffies;
		mutex_lock(&vpriv->base.np_ind_lock);
		ret = nnp_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, NNP_REORDER_CMD_BAR_SSN,
			0U, bs->win_code3, bs->ssn12);
		mutex_unlock(&vpriv->base.np_ind_lock);
		req->out_baid = (u8)baid;
	} else if (req->op == NNP_WIFI_RX_BA_TEARDOWN) {
		if (baid < 0) {
			ret = 0;
			goto out_unlock;
		}
		bs = &st->ba_slots[baid];
		/* 1. Unbind `SDT 18` FIRST so PPU stops steering frames into `baid` */
		for (i = 0U; i < bs->num_links; ++i) {
			u16 lw = bs->link_wcids12[i];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID) {
				st->sdt18_shadow[lw][bs->tid3] = 0U;
				(void)nnp_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		/* 2. Execute OEM-exact `FLUSH(3)` -> `DELETE(2)` (`Catch #4` / `EQ3`) */
		mutex_lock(&vpriv->base.np_ind_lock);
		ret = nnp_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, NNP_REORDER_CMD_FLUSH,
			0U, 0U, 0U);
		if (!ret)
			ret = nnp_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, NNP_REORDER_CMD_DELETE,
				0U, 0U, 0U);
		mutex_unlock(&vpriv->base.np_ind_lock);
		memset(bs, 0, sizeof(*bs));
		nnp_reorder_sync_tu_aging_locked(vpriv);
		req->out_baid = (u8)baid;
	} else {
		ret = -EINVAL;
	}

out_unlock:
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_rx_ba_cmd);

int nnp_wifi_tm_free_ring_poll(u8 band_idx, u32 *out_pas, u32 budget)
{
	static const u32 ring_offs[NNP_WIFI_MAX_BANDS] = {
		NNP_IDM_FREE_RING2, NNP_IDM_FREE_RING3, NNP_IDM_FREE_RING4,
	};
	static const u32 cnt_regs[NNP_WIFI_MAX_BANDS] = {
		NNP_IDM_FREE2_CNT_REG, NNP_IDM_FREE3_CNT_REG,
		NNP_IDM_FREE4_CNT_REG,
	};
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_priv *priv;
	void __iomem *idm;
	__be32 __iomem *ring_base;
	unsigned long flags;
	u32 hw_pending, to_pop, consumed = 0U, popped = 0U;
	u16 cons;

	if (!out_pas || band_idx >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;
	if (budget == 0U)
		return 0;

	vpriv = READ_ONCE(g_active_vpriv);
	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	priv = &vpriv->base;
	if (!priv->hw_ready || !priv->idm_mem)
		return 0;
	if (priv->is_zx279132 && band_idx >= 2U)
		return -ERANGE;

	st = vpriv->wifi_accel;
	idm = priv->nppt_base + NNP_IDM_BASE;
	ring_base = (__be32 __iomem *)(priv->idm_mem + ring_offs[band_idx]);

	spin_lock_irqsave(&st->free_ring_lock, flags);
	hw_pending = readl(idm + cnt_regs[band_idx]) & 0xffffU;
	dma_rmb();
	to_pop = min_t(u32, hw_pending, budget);
	cons = st->vports[band_idx].free_ring_cons;

	while (consumed < to_pop) {
		u32 pa = be32_to_cpu((__force __be32)__raw_readl(&ring_base[cons]));

		if (unlikely(!pa)) {
			/*
			 * Guard against transient DMA visibility lag first; if
			 * still 0, hardware emitted a null/non-slab release entry
			 * and we MUST advance & ACK past it so FREE_RING never
			 * head-of-line deadlocks (Slot A zx279133-idm parity).
			 */
			udelay(1);
			dma_rmb();
			pa = be32_to_cpu((__force __be32)__raw_readl(&ring_base[cons]));
			if (!pa) {
				st->vports[band_idx].free_ring_zero_skips++;
				cons = (cons + 1U) & NNP_IDM_FREE_RING_MASK;
				consumed++;
				continue;
			}
		}
		__raw_writel(0U, &ring_base[cons]);
		out_pas[popped++] = pa;
		cons = (cons + 1U) & NNP_IDM_FREE_RING_MASK;
		consumed++;
	}
	st->vports[band_idx].free_ring_cons = cons;
	if (consumed > 0U) {
		wmb();
		if (band_idx == 0U)
			writel(consumed & 0xffffU, idm + NNP_IDM_FREE23_ACK_REG);
		else if (band_idx == 1U)
			writel((consumed & 0xffffU) << 16,
			       idm + NNP_IDM_FREE23_ACK_REG);
		else
			writel(consumed & 0xffffU, idm + NNP_IDM_FREE4_ACK_REG);
	}
	spin_unlock_irqrestore(&st->free_ring_lock, flags);
	return (int)popped;
}
EXPORT_SYMBOL_GPL(nnp_wifi_tm_free_ring_poll);

static const struct nnp_wifi_accel_ops nnp_wifi_accel_ops_table = {
	.register_vport    = nnp_wifi_register_vport,
	.sta_upsert        = nnp_wifi_sta_upsert,
	.sta_mlo_update    = nnp_wifi_sta_mlo_update,
	.tx_ba_set         = nnp_wifi_tx_ba_set,
	.rx_ba_cmd         = nnp_wifi_rx_ba_cmd,
	.tm_free_ring_poll = nnp_wifi_tm_free_ring_poll,
};

const struct nnp_wifi_accel_ops *nnp_wifi_accel_get_ops(bool *out_is_zx279132)
{
	struct nnp_kmod_priv *vpriv;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return NULL;
	}
	if (out_is_zx279132)
		*out_is_zx279132 = vpriv->base.is_zx279132;
	mutex_unlock(&g_wifi_bind_lock);
	return &nnp_wifi_accel_ops_table;
}
EXPORT_SYMBOL_GPL(nnp_wifi_accel_get_ops);

/* =========================================================================
 * Companion NPPT / IDM / `NPPT+0x18000` Reorder Hardware Bridge
 * ========================================================================= */

int nnp_wifi_hw_datapath_config(const struct nnp_wifi_hw_cfg *cfg, bool enable)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_priv *priv;
	void __iomem *idm;
	u32 agclk, en_reg, max_bands, b;

	if (enable && (!cfg || cfg->num_bands == 0U ||
		       cfg->num_bands > NNP_WIFI_MAX_BANDS ||
		       cfg->desc_mode > 1U))
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	priv = &vpriv->base;
	max_bands = priv->is_zx279132 ? 2U : NNP_WIFI_MAX_BANDS;
	if (enable && cfg->num_bands > max_bands) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ERANGE;
	}

	mutex_lock(&priv->datapath_lock);
	st = vpriv->wifi_accel;
	idm = priv->nppt_base + NNP_IDM_BASE;

	mutex_lock(&priv->np_ind_lock);
	if (enable) {
		st->hw_cfg = *cfg;
		st->hw_datapath_active = true;

		/*
		 * `CP-M6-06`: Pre-arm `vports[0 .. cfg->num_bands - 1]` so all
		 * bands (`vport 49..51`) have `SDT 0` (`WOE_HW_TXD`, `WOE_WCID_VFY`,
		 * `+24B/+32B` `mode2`) active immediately for both `SINGLE_WIPHY`
		 * Wi-Fi 7 MLO and pure L2 Bridged AP (`SDT 12`) deployments.
		 */
		for (b = 0U; b < cfg->num_bands; ++b) {
			st->vports[b].registered = 1U;
			st->vports[b].rx_offload_en = cfg->rx_offload_en ? 1U : 0U;
			st->vports[b].chip_gen =
				(cfg->chip_gen <= NNP_WOE_CHIP_QCA32B) ?
				cfg->chip_gen : NNP_WOE_CHIP_CONNAC2;
			st->vports[b].hw_port = (u8)(NNP_WIFI_VPORT_BAND0 + b);
		}

		/* `ZX279133` NPPT global WOE descriptor mode & ring-to-band maps (`HAL-18`) */
		if (!priv->is_zx279132) {
			u32 ext_m = readl(priv->nppt_base +
					  NNP_NPPT_GLB_EXTEND_MODE_REG);
			u32 dsc_m = readl(priv->nppt_base +
					  NNP_NPPT_GLB_WOE_DESC_MODE_REG);
			u32 tx_rmap = readl(priv->nppt_base + 0x000194U);
			u32 rx_bmap = readl(priv->nppt_base + 0x008decU);

			writel(ext_m | BIT(0),
			       priv->nppt_base + NNP_NPPT_GLB_EXTEND_MODE_REG);
			writel((dsc_m & ~0x7U) | (cfg->desc_mode & 0x1U),
			       priv->nppt_base + NNP_NPPT_GLB_WOE_DESC_MODE_REG);
			/* Ring 0->Band 0, Ring 2->Band 1, Ring 4->Band 2 */
			for (b = 0U; b < cfg->num_bands && b < 3U; ++b) {
				u32 r = b * 2U;

				tx_rmap = (tx_rmap & ~(0x3U << (4U * r))) |
					  ((b & 0x3U) << (4U * r));
				rx_bmap = (rx_bmap & ~(0x3U << (2U * r))) |
					  ((b & 0x3U) << (2U * r));
			}
			writel(tx_rmap, priv->nppt_base + 0x000194U);
			writel(rx_bmap, priv->nppt_base + 0x008decU);
			/*
			 * Clear WSCH_SPEND_BYTE[15:8] (woe_spend_byte = 0 for
			 * ZX279133 EXT/TCF queues Q391..Q396, matching OEM/Slot-A).
			 */
			writel(readl(priv->nppt_base + 0x02c440U) &
			       ~GENMASK(15, 8),
			       priv->nppt_base + 0x02c440U);
		}

		/* Program `IDM + 0x0440..0x04c4` WOE Backpressure rings (`ZX279133`-only!) */
		if (!priv->is_zx279132) {
			writel((u32)(cfg->tx_buf_max_len ?
				     cfg->tx_buf_max_len : 2048U),
			       idm + NNP_IDM_WOE_BP_FILL_MAX_LEN);
			for (b = 0U; b < cfg->num_bands; ++b) {
				u32 depth = cfg->tx_buf_ring_depth[b];
				u32 old_d, d_field;

				if (!cfg->tx_buf_ring_phys[b] || !depth)
					continue;
				old_d = readl(idm + NNP_IDM_WOE_BP_DEPTH(b));
				d_field = (depth >= 4096U ?
					   ((depth >> 12) - 1U) : 0U) << 21;
				writel((old_d & ~GENMASK(31, 21)) | d_field,
				       idm + NNP_IDM_WOE_BP_DEPTH(b));
				writel(cfg->tx_buf_ring_phys[b],
				       idm + NNP_IDM_WOE_BP_BASE(b));
				writel((u32)(cfg->tx_buf_max_len ?
					     cfg->tx_buf_max_len : 2048U),
				       idm + NNP_IDM_WOE_BP_MAX_LEN(b));
			}
		}

		/*
		 * Program `NPPT + 0x18000` RX BA Reorder Engine (`HAL-11`):
		 *   1. `RAM_INIT (0x18008) = 0xff` -> poll `RAM_DONE (0x1800c) == 0xff`
		 *   2. Program all 32 BAID DDR slots via `IND_CMD (0x18010)` `table_sel=4`
		 *   3. Program aging & miss timers (`0x18044..0x1805c`)
		 *   4. RMW `EN_REG (0x18004)` strictly preserving `0x3e` ECO bits!
		 */
		agclk = nnp_pps_agclk_get(priv, NNP_PPS_AGCLK_PPU_REORDER);
		if (cfg->rx_offload_en && cfg->reorder_ddr_phys) {
			u32 ram_done = 0U, i;
			u32 def_stride = priv->is_zx279132 ? 0x5a800U : 0x5b000U;
			u32 def_tu = priv->is_zx279132 ? 0x400U : 30U;
			u32 stride = cfg->reorder_ba_stride ?
				     cfg->reorder_ba_stride : def_stride;
			u32 nb = cfg->reorder_num_baids ?
				 min_t(u32, cfg->reorder_num_baids, 32U) : 32U;

			/* Disable Reorder EN (preserving 0x3e ECO bits) before SRAM init */
			en_reg = readl(priv->nppt_base + NNP_REORDER_EN_REG) &
				 NNP_REORDER_EN_ECO_MASK;
			writel(en_reg, priv->nppt_base + NNP_REORDER_EN_REG);

			writel(0xffU, priv->nppt_base + NNP_REORDER_RAM_INIT_REG);
			(void)readl_poll_timeout_atomic(
				priv->nppt_base + NNP_REORDER_RAM_DONE_REG,
				ram_done, (ram_done & 0xffU) == 0xffU,
				1, 20000);
			for (i = 0U; i < nb; ++i) {
				(void)nnp_reorder_write_baid_ddr_locked(
					priv, (u8)i,
					cfg->reorder_ddr_phys + i * stride);
			}
			st->max_hw_baids = (u8)nb;
			writel(10U, priv->nppt_base + NNP_REORDER_LPKT_MISS_REG);
			writel(100U, priv->nppt_base + NNP_REORDER_FLUSH_ONE_REG);
			writel(250U, priv->nppt_base + NNP_REORDER_FLUSH_ALL_REG);
			writel(500U, priv->nppt_base + NNP_REORDER_FPKT_MISS_REG);
			writel(0U, priv->nppt_base + NNP_REORDER_AMSDU_MISS_EN0_REG);
			writel(0U, priv->nppt_base + NNP_REORDER_AMSDU_MISS_EN1_REG);
			writel(cfg->tu_aging_single ? cfg->tu_aging_single : def_tu,
			       priv->nppt_base + NNP_REORDER_TU_TIME_REG);
			en_reg = (readl(priv->nppt_base + NNP_REORDER_EN_REG) &
				  NNP_REORDER_EN_ECO_MASK) |
				 NNP_REORDER_EN_ECO_MASK | NNP_REORDER_EN_BIT;
			writel(en_reg, priv->nppt_base + NNP_REORDER_EN_REG);
		}
		nnp_pps_agclk_put(priv, agclk);
		mutex_unlock(&priv->np_ind_lock);
		if (cfg->rx_offload_en)
			nnp_wifi_ensure_rx_sdts_bound_locked(vpriv);
		nnp_wifi_enable_sdt0_features_locked(vpriv);
	} else {
		agclk = nnp_pps_agclk_get(priv, NNP_PPS_AGCLK_PPU_REORDER);
		en_reg = (readl(priv->nppt_base + NNP_REORDER_EN_REG) &
			  ~NNP_REORDER_EN_BIT) | NNP_REORDER_EN_ECO_MASK;
		writel(en_reg, priv->nppt_base + NNP_REORDER_EN_REG);
		nnp_pps_agclk_put(priv, agclk);
		memset(st->vports, 0, sizeof(st->vports));
		memset(st->vaps, 0, sizeof(st->vaps));
		st->hw_datapath_active = false;
		mutex_unlock(&priv->np_ind_lock);
		nnp_wifi_sync_l2_bridge_vports_locked(vpriv, 0);
	}
	mutex_unlock(&priv->datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_datapath_config);

int nnp_wifi_hw_bp_reset_band(u8 band_idx, u16 rptr_target, u32 refill_count)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_priv *priv;
	void __iomem *idm;

	if (band_idx >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	priv = &vpriv->base;
	if (priv->is_zx279132) {
		mutex_unlock(&g_wifi_bind_lock);
		return -EOPNOTSUPP;
	}
	idm = priv->nppt_base + NNP_IDM_BASE;

	mutex_lock(&priv->np_ind_lock);
	/* Catch #2 + Slot A parity: CRM active-low pulse + FIFO_LEFT drain + RPTR_RST */
	writel(readl(idm + NNP_IDM_WOE_BP_SER) | BIT(band_idx),
	       idm + NNP_IDM_WOE_BP_SER);
	{
		u32 rst_mask = BIT(25U + band_idx) | BIT(28U + band_idx);
		u32 crm = readl(priv->nppt_base + NNP_CRM_IDM_WOE_RST_REG);
		unsigned int poll;

		writel(crm & ~rst_mask,
		       priv->nppt_base + NNP_CRM_IDM_WOE_RST_REG);
		udelay(5);
		writel(crm | rst_mask,
		       priv->nppt_base + NNP_CRM_IDM_WOE_RST_REG);
		udelay(5);
		for (poll = 0U; poll < 50U; ++poll) {
			if ((readl(idm + NNP_IDM_WOE_BP_FIFO_LEFT(band_idx)) &
			     0x1ffU) == 0U)
				break;
			udelay(10);
		}
	}
	writel(BIT(16) | ((u32)rptr_target & 0xffffU),
	       idm + NNP_IDM_WOE_BP_RPTR_RST(band_idx));
	udelay(2);
	writel(0U, idm + NNP_IDM_WOE_BP_RPTR_RST(band_idx));
	writel(readl(idm + NNP_IDM_WOE_BP_SER) & ~BIT(band_idx),
	       idm + NNP_IDM_WOE_BP_SER);
	if (refill_count > 0U)
		writel(refill_count & 0xffffU,
		       idm + NNP_IDM_WOE_BP_WR_PTR(band_idx));
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_bp_reset_band);

int nnp_wifi_hw_tx_band_drop(u8 band_idx, bool drop)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_priv *priv;
	u32 val;

	if (band_idx >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}
	priv = &vpriv->base;
	if (priv->is_zx279132 || !priv->nppt_base) {
		mutex_unlock(&g_wifi_bind_lock);
		return 0;
	}
	mutex_lock(&priv->np_ind_lock);
	val = readl(priv->nppt_base + NNP_NPPT_GLB_WOE_TX_BAND_DROP);
	if (drop)
		val |= BIT(band_idx);
	else
		val &= ~BIT(band_idx);
	writel(val, priv->nppt_base + NNP_NPPT_GLB_WOE_TX_BAND_DROP);
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_tx_band_drop);

/*
 * G100-aligned 9-port control UDP exclusion list (`ctrl_udp` stays on CPU/SW;
 * NEVER exclude `3478` STUN/WebRTC so UDP media/QUIC offloads to NPU).
 */
static inline bool nnp_wifi_is_ctrl_udp_port(u16 port)
{
	switch (port) {
	case 53U:
	case 67U:
	case 68U:
	case 123U:
	case 546U:
	case 547U:
	case 1900U:
	case 5060U:
	case 5353U:
		return true;
	default:
		return false;
	}
}

int nnp_wifi_check_flow_gate(const struct nnp_kmod_priv *vpriv,
			     const u8 *sta_mac, bool is_egress,
			     u8 fallback_band, u16 req_vid12,
			     u8 l4_proto, u16 sport, u16 dport,
			     u8 *out_pri_vport6, u16 *out_pri_wcid12,
			     u8 *out_pri_bss6, u8 *out_ba_mask8,
			     u32 *out_mlo_ext32)
{
	struct nnp_wifi_accel_state *st;
	const struct nnp_wifi_peer_entry *pe = NULL;
	const struct nnp_wifi_peer_entry *pe_mac_fallback = NULL;
	u16 vid12 = req_vid12 & 0x0fffU;
	unsigned int i;
	int ret = 0;

	(void)fallback_band;
	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	st = vpriv->wifi_accel;

	if (l4_proto == IPPROTO_UDP &&
	    (nnp_wifi_is_ctrl_udp_port(sport) ||
	     nnp_wifi_is_ctrl_udp_port(dport))) {
		atomic64_inc(&st->gate_ctrl_udp_cnt);
		atomic64_inc(&st->gate_eopnotsupp_cnt);
		return -EOPNOTSUPP;
	}
	if (!sta_mac || !is_valid_ether_addr(sta_mac)) {
		atomic64_inc(&st->gate_eagain_cnt);
		return -EAGAIN;
	}

	spin_lock_bh(&st->peer_lock);
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		if (!st->peers[i].occupied)
			continue;
		if (ether_addr_equal(st->peers[i].mld_mac, sta_mac) ||
		    ether_addr_equal(st->peers[i].sta_mac, sta_mac)) {
			if (st->peers[i].bss_vid12 == vid12) {
				pe = &st->peers[i];
				break;
			}
			if (!pe_mac_fallback &&
			    (vid12 == 0U || st->peers[i].bss_vid12 == 0U))
				pe_mac_fallback = &st->peers[i];
		}
	}
	if (!pe)
		pe = pe_mac_fallback;

	if (!pe || !pe->authorized || pe->fb_flags != 0U) {
		ret = -EAGAIN;
	} else if (pe->ap_isolation ||
		   (vid12 != 0U && pe->bss_vid12 != 0U &&
		    pe->bss_vid12 != vid12)) {
		ret = -EOPNOTSUPP;
	} else {
		if (is_egress) {
			if (out_pri_vport6)
				*out_pri_vport6 = pe->pri_vport6;
			if (out_pri_bss6)
				*out_pri_bss6 = pe->pri_bss6;
			if (out_ba_mask8)
				*out_ba_mask8 = pe->ba_tx_mask8;
			if (out_mlo_ext32)
				*out_mlo_ext32 = pe->mlo_ext32;
		}
		if (out_pri_wcid12)
			*out_pri_wcid12 = pe->pri_wcid12;
	}
	spin_unlock_bh(&st->peer_lock);

	if (ret == -EAGAIN)
		atomic64_inc(&st->gate_eagain_cnt);
	else if (ret == -EOPNOTSUPP)
		atomic64_inc(&st->gate_eopnotsupp_cnt);
	return ret;
}

u16 nnp_wifi_lookup_wcid_by_mac(const struct nnp_kmod_priv *vpriv,
				const u8 sta_mac[ETH_ALEN])
{
	struct nnp_wifi_accel_state *st;
	u16 wcid = 0U;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel || !sta_mac ||
	    !is_valid_ether_addr(sta_mac))
		return 0U;
	st = vpriv->wifi_accel;
	spin_lock_bh(&st->peer_lock);
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		if (!st->peers[i].occupied)
			continue;
		if (ether_addr_equal(st->peers[i].sta_mac, sta_mac) ||
		    (st->peers[i].is_mlo &&
		     ether_addr_equal(st->peers[i].mld_mac, sta_mac))) {
			wcid = st->peers[i].pri_wcid12;
			break;
		}
	}
	spin_unlock_bh(&st->peer_lock);
	return wcid;
}

void nnp_wifi_sta_set_fallback(u16 wcid12, u8 fb_flags)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	struct nnp_wifi_peer_entry *pe;
	bool need_demote = false, need_resync = false;
	u32 demoted_cnt = 0U;
	u16 slot;
	u8 old_fb;

	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID)
		return;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	slot = st->wcid_to_peer[wcid12];
	if (slot < NNP_WIFI_MAX_PEERS && st->peers[slot].occupied) {
		pe = &st->peers[slot];
		spin_lock_bh(&st->peer_lock);
		old_fb = pe->fb_flags;
		pe->fb_flags = fb_flags;
		spin_unlock_bh(&st->peer_lock);
		if (old_fb == 0U && fb_flags != 0U)
			need_demote = true;
		else if (old_fb != 0U && fb_flags == 0U)
			need_resync = true;
		if (need_demote) {
			demoted_cnt = nnp_flow_offload_demote_wifi_peer_locked(
				vpriv, pe->pri_wcid12, pe->sta_mac,
				pe->mld_mac, pe->is_mlo != 0U);

			atomic64_inc(&st->ps_demote_events);
			if (demoted_cnt > 0U)
				atomic64_add((s64)demoted_cnt, &st->ps_demote_flows);
		}
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);

	if (need_resync)
		nf_flow_table_hw_resync(&init_net);
	else if (need_demote && demoted_cnt > 0U)
		nf_flow_table_hw_sync_stats(&init_net);
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_set_fallback);

void nnp_wifi_get_flow_telemetry(struct nnp_wifi_flow_telemetry *out)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return;
	}
	st = vpriv->wifi_accel;
	out->gate_eagain_cnt = (u64)atomic64_read(&st->gate_eagain_cnt);
	out->gate_eopnotsupp_cnt = (u64)atomic64_read(&st->gate_eopnotsupp_cnt);
	out->gate_ctrl_udp_cnt = (u64)atomic64_read(&st->gate_ctrl_udp_cnt);
	out->ps_demote_events = (u64)atomic64_read(&st->ps_demote_events);
	out->ps_demote_flows = (u64)atomic64_read(&st->ps_demote_flows);
	mutex_lock(&vpriv->base.datapath_lock);
	nnp_flow_offload_count_wifi_flows_locked(vpriv, &out->active_ul_flows,
						 &out->active_dl_flows);
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
}
EXPORT_SYMBOL_GPL(nnp_wifi_get_flow_telemetry);

int nnp_wifi_hw_bp_push_doorbell(u8 band_idx, u32 wr_ptr)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_priv *priv;

	if (band_idx >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;

	vpriv = READ_ONCE(g_active_vpriv);
	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	priv = &vpriv->base;
	if (priv->is_zx279132)
		return -EOPNOTSUPP;
	if (!priv->hw_ready)
		return -ERANGE;

	/* ZX279133 IDM_WOE_BP_WR_PTR takes the absolute ring index (0..4095) */
	writel(wr_ptr & 0xffffU,
	       priv->nppt_base + NNP_IDM_BASE + NNP_IDM_WOE_BP_WR_PTR(band_idx));
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_bp_push_doorbell);

int nnp_wifi_hw_reorder_flush_all(void)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	unsigned int i, j;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		struct nnp_wifi_ba_slot *bs = &st->ba_slots[i];

		if (!bs->in_use)
			continue;
		for (j = 0U; j < bs->num_links; ++j) {
			u16 lw = bs->link_wcids12[j];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID) {
				st->sdt18_shadow[lw][bs->tid3] = 0U;
				(void)nnp_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		mutex_lock(&vpriv->base.np_ind_lock);
		(void)nnp_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)i, NNP_REORDER_CMD_FLUSH,
			0U, 0U, 0U);
		(void)nnp_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)i, NNP_REORDER_CMD_DELETE,
			0U, 0U, 0U);
		mutex_unlock(&vpriv->base.np_ind_lock);
		memset(bs, 0, sizeof(*bs));
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_reorder_flush_all);

u32 nnp_wifi_hw_reorder_read_en_reg(void)
{
	struct nnp_kmod_priv *vpriv;
	u32 agclk, val = 0U;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (vpriv && vpriv->base.nppt_base && vpriv->base.pps_base) {
		mutex_lock(&vpriv->base.np_ind_lock);
		agclk = nnp_pps_agclk_get(&vpriv->base,
					   NNP_PPS_AGCLK_PPU_REORDER);
		val = readl(vpriv->base.nppt_base + NNP_REORDER_EN_REG);
		nnp_pps_agclk_put(&vpriv->base, agclk);
		mutex_unlock(&vpriv->base.np_ind_lock);
	}
	mutex_unlock(&g_wifi_bind_lock);
	return val;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_reorder_read_en_reg);

int nnp_wifi_dump_ba_table(struct nnp_wifi_ba_dump_entry *out, u32 max_entries,
			   u32 *out_en_reg, u32 *out_tu_reg, u32 *out_sta_bmap)
{
	struct nnp_kmod_priv *vpriv;
	struct nnp_wifi_accel_state *st;
	u32 cnt, i, j, agclk;

	if (!out || max_entries == 0U)
		return -EINVAL;
	if (out_en_reg)
		*out_en_reg = 0U;
	if (out_tu_reg)
		*out_tu_reg = 0U;
	if (out_sta_bmap)
		*out_sta_bmap = 0U;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	cnt = min_t(u32, max_entries, NNP_WIFI_MAX_HW_BAIDS);
	memset(out, 0, (size_t)cnt * sizeof(*out));
	for (i = 0U; i < cnt; ++i) {
		const struct nnp_wifi_ba_slot *bs = &st->ba_slots[i];

		out[i].baid = (u8)i;
		out[i].in_use = bs->in_use;
		out[i].is_mlo_shared = bs->is_mlo_shared;
		out[i].tid3 = bs->tid3;
		out[i].win_code3 = bs->win_code3;
		out[i].num_links = bs->num_links;
		out[i].primary_wcid12 = bs->primary_wcid12;
		out[i].ssn12 = bs->ssn12;
		out[i].win_size = bs->win_size;
		for (j = 0U; j < NNP_WIFI_MAX_MLO_LINKS; ++j)
			out[i].link_wcids12[j] = bs->link_wcids12[j];
	}
	if (vpriv->base.nppt_base && vpriv->base.pps_base) {
		mutex_lock(&vpriv->base.np_ind_lock);
		agclk = nnp_pps_agclk_get(&vpriv->base,
					   NNP_PPS_AGCLK_PPU_REORDER);
		if (out_en_reg)
			*out_en_reg = readl(vpriv->base.nppt_base +
					    NNP_REORDER_EN_REG);
		if (out_tu_reg)
			*out_tu_reg = readl(vpriv->base.nppt_base +
					    NNP_REORDER_TU_TIME_REG);
		if (out_sta_bmap)
			*out_sta_bmap = readl(vpriv->base.nppt_base +
					      NNP_REORDER_STA_31_0_REG);
		nnp_pps_agclk_put(&vpriv->base, agclk);
		mutex_unlock(&vpriv->base.np_ind_lock);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return (int)cnt;
}
EXPORT_SYMBOL_GPL(nnp_wifi_dump_ba_table);

/* =========================================================================
 * Internal `nnp_kmod.c` & `nnp_flow_offload.c` Hooks
 * ========================================================================= */

bool nnp_wifi_vport_rx_offload_enabled(const struct nnp_kmod_priv *vpriv,
				       u8 band_idx, u8 *out_hw_port)
{
	const struct nnp_wifi_accel_state *st;

	if (!vpriv || !vpriv->wifi_accel || band_idx >= NNP_WIFI_MAX_BANDS)
		return false;
	st = vpriv->wifi_accel;
	if (!st->vports[band_idx].registered)
		return false;
	if (out_hw_port)
		*out_hw_port = st->vports[band_idx].hw_port;
	return st->vports[band_idx].rx_offload_en != 0U;
}

bool nnp_wifi_resolve_netdev_vport(const struct nnp_kmod_priv *vpriv,
				   const struct net_device *dev,
				   u8 *out_band_idx, u8 *out_hw_port,
				   bool *out_rx_offload_en)
{
	const struct nnp_wifi_accel_state *st;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel || !dev || dev->ifindex <= 0)
		return false;
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_VAPS; ++i) {
		u8 b;

		if (!st->vaps[i].active || st->vaps[i].ifindex != dev->ifindex)
			continue;
		b = st->vaps[i].band_idx;
		if (b >= NNP_WIFI_MAX_BANDS || !st->vports[b].registered)
			return false;
		if (out_band_idx)
			*out_band_idx = b;
		if (out_hw_port)
			*out_hw_port = st->vports[b].hw_port;
		if (out_rx_offload_en)
			*out_rx_offload_en = st->vports[b].rx_offload_en != 0U;
		return true;
	}
	for (i = 0U; i < NNP_WIFI_MAX_BANDS; ++i) {
		if (st->vports[i].registered &&
		    st->vports[i].ifindex == dev->ifindex) {
			if (out_band_idx)
				*out_band_idx = (u8)i;
			if (out_hw_port)
				*out_hw_port = st->vports[i].hw_port;
			if (out_rx_offload_en)
				*out_rx_offload_en = st->vports[i].rx_offload_en != 0U;
			return true;
		}
	}
	return false;
}

int nnp_wifi_flow_setup_tc(u8 band_idx, u8 chip_gen,
			   struct net_device *netdev, bool rx_offload_en,
			   u32 tc_type, void *type_data)
{
	const struct flow_block_offload *f =
		((enum tc_setup_type)tc_type == TC_SETUP_FT) ? type_data : NULL;
	struct nnp_kmod_priv *vpriv;
	u8 hw_port = 0U;
	int ret;

	if (!netdev || !type_data)
		return -EINVAL;
	if (!f || f->command == FLOW_BLOCK_BIND) {
		if (netdev->reg_state > NETREG_REGISTERED)
			return -ENODEV;
		ret = nnp_wifi_register_vport(band_idx, chip_gen, netdev,
					      rx_offload_en, &hw_port);
		if (ret)
			return ret;
	}

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->v2_ft) {
		mutex_unlock(&g_wifi_bind_lock);
		return -EOPNOTSUPP;
	}
	ret = nnp_wifi_ft_setup_tc(vpriv, netdev, tc_type, type_data);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_flow_setup_tc);

/* Caller holds `vpriv->base.datapath_lock` */
int nnp_wifi_lookup_peer_mlo_ext(const struct nnp_kmod_priv *vpriv,
				 const u8 dmac[6], u16 fallback_wcid12,
				 u8 fallback_band, u8 fallback_bss,
				 u16 req_vid12,
				 u8 *out_pri_vport6, u16 *out_pri_wcid12,
				 u8 *out_pri_bss6, u8 *out_ba_mask8,
				 u32 *out_mlo_ext32)
{
	const struct nnp_wifi_accel_state *st;
	const struct nnp_wifi_peer_entry *pe = NULL;
	const struct nnp_wifi_peer_entry *pe_mac_fallback = NULL;
	u8 band = (fallback_band < NNP_WIFI_MAX_BANDS) ? fallback_band : 0U;
	u8 chip_gen = NNP_WOE_CHIP_CONNAC2;
	u16 vid12 = req_vid12 & 0x0fffU;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	st = vpriv->wifi_accel;
	if (st->vports[band].registered)
		chip_gen = st->vports[band].chip_gen;

	if (dmac && is_valid_ether_addr(dmac)) {
		for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
			if (!st->peers[i].occupied)
				continue;
			if (ether_addr_equal(st->peers[i].mld_mac, dmac) ||
			    ether_addr_equal(st->peers[i].sta_mac, dmac)) {
				if (st->peers[i].bss_vid12 == vid12) {
					pe = &st->peers[i];
					break;
				}
				if (!pe_mac_fallback &&
				    (vid12 == 0U || st->peers[i].bss_vid12 == 0U))
					pe_mac_fallback = &st->peers[i];
			}
		}
		if (!pe)
			pe = pe_mac_fallback;
	}
	if (!pe && fallback_wcid12 < NNP_WIFI_MAX_WCID) {
		u16 idx = st->wcid_to_peer[fallback_wcid12];

		if (idx < NNP_WIFI_MAX_PEERS && st->peers[idx].occupied)
			pe = &st->peers[idx];
	}

	if (pe) {
		if (!pe->authorized)
			return -EACCES;
		if (pe->ap_isolation)
			return -EOPNOTSUPP;
		if (vid12 != 0U && pe->bss_vid12 != 0U &&
		    pe->bss_vid12 != vid12)
			return -ENOENT;
		if (out_pri_vport6)
			*out_pri_vport6 = pe->pri_vport6;
		if (out_pri_wcid12)
			*out_pri_wcid12 = pe->pri_wcid12;
		if (out_pri_bss6)
			*out_pri_bss6 = pe->pri_bss6;
		if (out_ba_mask8)
			*out_ba_mask8 = pe->ba_tx_mask8;
		if (out_mlo_ext32)
			*out_mlo_ext32 = pe->mlo_ext32;
		return 0;
	}

	if (fallback_wcid12 == 0U || fallback_wcid12 >= NNP_WIFI_MAX_WCID)
		return -ENOENT;
	if (out_pri_vport6)
		*out_pri_vport6 = (u8)(NNP_WIFI_VPORT_BAND0 + band);
	if (out_pri_wcid12)
		*out_pri_wcid12 = fallback_wcid12;
	if (out_pri_bss6)
		*out_pri_bss6 = fallback_bss & 0x3fU;
	if (out_ba_mask8)
		*out_ba_mask8 = st->wcid_ba_tx_mask[fallback_wcid12];
	if (out_mlo_ext32)
		*out_mlo_ext32 = nnp_woe_pack_mlo_ext32(false, chip_gen,
							0U, 0U, 0U, 0U);
	return 0;
}

/* Caller holds `vpriv->base.datapath_lock` */
void nnp_wifi_accel_on_fw_reload(struct nnp_kmod_priv *vpriv)
{
	struct nnp_wifi_accel_state *st;
	unsigned int i, j;

	if (!vpriv || !vpriv->wifi_accel || !vpriv->v2_drv ||
	    !vpriv->v2_drv->fw_loaded || vpriv->v2_drv->is_probe_mode)
		return;
	st = vpriv->wifi_accel;

	if (st->hw_datapath_active)
		nnp_wifi_ensure_rx_sdts_bound_locked(vpriv);
	nnp_wifi_enable_sdt0_features_locked(vpriv);

	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
		struct nnp_wifi_peer_entry *pe = &st->peers[i];

		if (!pe->occupied)
			continue;
		pe->sdt12_installed = 0U;
		(void)nnp_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		(void)nnp_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
						      pe->pri_band2);
		for (j = 0U; j < NNP_WIFI_MAX_MLO_LINKS; ++j) {
			u16 lw = pe->link_wcids12[j];

			if ((pe->valid_links_mask & BIT(j)) &&
			    lw > 0U && lw < NNP_WIFI_MAX_WCID &&
			    lw != pe->pri_wcid12)
				(void)nnp_wifi_write_sdt17_row_locked(
					vpriv, lw, pe, (u8)j);
		}
	}

	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		const struct nnp_wifi_ba_slot *bs = &st->ba_slots[i];

		if (!bs->in_use)
			continue;
		for (j = 0U; j < bs->num_links; ++j) {
			u16 lw = bs->link_wcids12[j];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID)
				(void)nnp_wifi_write_sdt18_row_locked(vpriv, lw);
		}
	}
}

int nnp_wifi_accel_init(struct nnp_kmod_priv *vpriv)
{
	struct nnp_wifi_accel_state *st;
	unsigned int i;

	if (!vpriv)
		return -EINVAL;
	st = vzalloc(sizeof(*st));
	if (!st)
		return -ENOMEM;

	spin_lock_init(&st->free_ring_lock);
	spin_lock_init(&st->peer_lock);
	for (i = 0U; i < NNP_WIFI_MAX_WCID; ++i)
		st->wcid_to_peer[i] = NNP_WIFI_PEER_NONE;

	vpriv->wifi_accel = st;
	mutex_lock(&g_wifi_bind_lock);
	WRITE_ONCE(g_active_vpriv, vpriv);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}

static int nnp_wifi_fallback_vap_ifindex_rcu(const struct nnp_wifi_accel_state *st)
{
	unsigned int i;
	int ifidx = READ_ONCE(st->vports[0].ifindex);

	if (ifidx > 0)
		return ifidx;
	for (i = 0U; i < NNP_WIFI_MAX_VAPS; ++i) {
		if (READ_ONCE(st->vaps[i].active)) {
			ifidx = READ_ONCE(st->vaps[i].ifindex);
			if (ifidx > 0)
				return ifidx;
		}
	}
	return 0;
}

/* Caller holds RCU read lock */
struct net_device *
nnp_wifi_ndev_for_vport_rcu(const struct nnp_kmod_priv *vpriv, u8 hw_port)
{
	const struct nnp_wifi_accel_state *st;
	u8 band_idx;
	int ifidx;

	if (!vpriv || !vpriv->wifi_accel)
		return NULL;
	if (!vpriv->base.is_zx279132 &&
	    hw_port >= NNP_WIFI_VPORT_BAND0 &&
	    hw_port <= NNP_WIFI_VPORT_BAND0 + 4U) {
		/* ZX279133 WOE RX rings 0/2/4 map to SPA ports 49/51/53 */
		if (hw_port == NNP_WIFI_VPORT_BAND0)
			band_idx = 0U;
		else if (hw_port == NNP_WIFI_VPORT_BAND0 + 2U)
			band_idx = 1U;
		else if (hw_port == NNP_WIFI_VPORT_BAND0 + 4U)
			band_idx = 2U;
		else if (hw_port < NNP_WIFI_VPORT_BAND0 + NNP_WIFI_MAX_BANDS)
			band_idx = (u8)(hw_port - NNP_WIFI_VPORT_BAND0);
		else
			return NULL;
	} else if (hw_port >= NNP_WIFI_VPORT_BAND0 &&
		   hw_port < NNP_WIFI_VPORT_BAND0 + NNP_WIFI_MAX_BANDS) {
		band_idx = (u8)(hw_port - NNP_WIFI_VPORT_BAND0);
	} else if (hw_port >= NNP_WIFI_132_RX_VPORT_BASE &&
		   hw_port < NNP_WIFI_132_RX_VPORT_BASE + 2U) {
		band_idx = (u8)(hw_port - NNP_WIFI_132_RX_VPORT_BASE);
	} else {
		return NULL;
	}
	st = vpriv->wifi_accel;
	if (!READ_ONCE(st->vports[band_idx].registered))
		return NULL;
	ifidx = READ_ONCE(st->vports[band_idx].ifindex);
	if (ifidx <= 0)
		ifidx = nnp_wifi_fallback_vap_ifindex_rcu(st);
	return (ifidx > 0) ? dev_get_by_index_rcu(&init_net, ifidx) : NULL;
}

/*
 * Resolve exact per-BSSID VAP `net_device *` for Pass 2 Wi-Fi RX `CPU Q0`
 * punts by matching source MAC -> `peer->vap_ifindex` (or `(band, bss)` in
 * `vaps[]`), preventing secondary/guest VAP frames from leaking into `br-lan`.
 * Caller holds RCU read lock.
 */
struct net_device *
nnp_wifi_ndev_for_rx_rcu(const struct nnp_kmod_priv *vpriv,
			 u8 hw_port, const u8 *src_mac)
{
	const struct nnp_wifi_accel_state *st;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel)
		return NULL;
	if (!((hw_port >= NNP_WIFI_VPORT_BAND0 &&
	       hw_port <= NNP_WIFI_VPORT_BAND0 + 4U) ||
	      (hw_port >= NNP_WIFI_132_RX_VPORT_BASE &&
	       hw_port < NNP_WIFI_132_RX_VPORT_BASE + NNP_WIFI_MAX_BANDS)))
		return NULL;

	st = vpriv->wifi_accel;
	if (src_mac && is_valid_ether_addr(src_mac)) {
		for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i) {
			const struct nnp_wifi_peer_entry *pe = &st->peers[i];
			int ifidx;
			u8 pband, pbss;

			if (!READ_ONCE(pe->occupied))
				continue;
			smp_rmb();
			if (!ether_addr_equal(pe->sta_mac, src_mac) &&
			    !(READ_ONCE(pe->is_mlo) &&
			      ether_addr_equal(pe->mld_mac, src_mac)))
				continue;
			ifidx = READ_ONCE(pe->vap_ifindex);
			if (ifidx <= 0) {
				pband = READ_ONCE(pe->pri_band2);
				pbss = READ_ONCE(pe->pri_bss6);
				ifidx = nnp_wifi_lookup_vap_ifindex_rcu(
					st, pband, pbss);
			}
			if (ifidx > 0) {
				struct net_device *ndev =
					dev_get_by_index_rcu(&init_net, ifidx);

				if (ndev)
					return ndev;
			}
			break;
		}
	}
	return nnp_wifi_ndev_for_vport_rcu(vpriv, hw_port);
}

/*
 * Resolve Wi-Fi AP `net_device *` for `CPU Q4` ADDBA warm-up punts
 * (`idm_meta3 = 0x574f0000 | (tid3 << 12) | wcid12`) by peer VAP / `(band, bss)`.
 * Caller holds RCU read lock.
 */
struct net_device *
nnp_wifi_ndev_for_tx_warmup_rcu(const struct nnp_kmod_priv *vpriv,
				u32 idm_meta3)
{
	const struct nnp_wifi_accel_state *st;
	u16 wcid12, peer_idx;
	u8 band_idx = 0U, bss_idx = 0U;
	bool have_peer = false;
	int ifidx = 0;

	if (!vpriv || !vpriv->wifi_accel || (idm_meta3 >> 16) != 0x574fU)
		return NULL;
	st = vpriv->wifi_accel;
	wcid12 = (u16)(idm_meta3 & 0x0fffU);
	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID)
		return NULL;
	peer_idx = READ_ONCE(st->wcid_to_peer[wcid12]);
	if (peer_idx < NNP_WIFI_MAX_PEERS &&
	    READ_ONCE(st->peers[peer_idx].occupied)) {
		smp_rmb();
		band_idx = READ_ONCE(st->peers[peer_idx].pri_band2);
		bss_idx = READ_ONCE(st->peers[peer_idx].pri_bss6);
		ifidx = READ_ONCE(st->peers[peer_idx].vap_ifindex);
		have_peer = true;
	}
	if (band_idx >= NNP_WIFI_MAX_BANDS ||
	    !READ_ONCE(st->vports[band_idx].registered))
		return NULL;
	if (ifidx <= 0 && have_peer)
		ifidx = nnp_wifi_lookup_vap_ifindex_rcu(st, band_idx, bss_idx);
	if (ifidx <= 0)
		ifidx = READ_ONCE(st->vports[band_idx].ifindex);
	if (ifidx <= 0)
		ifidx = nnp_wifi_fallback_vap_ifindex_rcu(st);
	return (ifidx > 0) ? dev_get_by_index_rcu(&init_net, ifidx) : NULL;
}

void nnp_wifi_accel_exit(struct nnp_kmod_priv *vpriv)
{
	struct nnp_wifi_accel_state *st;

	if (!vpriv || !vpriv->wifi_accel)
		return;
	mutex_lock(&g_wifi_bind_lock);
	if (g_active_vpriv == vpriv)
		WRITE_ONCE(g_active_vpriv, NULL);
	mutex_unlock(&g_wifi_bind_lock);

	st = vpriv->wifi_accel;
	vpriv->wifi_accel = NULL;
	vfree(st);
}

int nnp_wifi_register_rx_punt_cb(nnp_wifi_rx_punt_cb_t cb, void *ctx)
{
	if (!cb)
		return -EINVAL;
	mutex_lock(&g_wifi_bind_lock);
	WRITE_ONCE(g_wifi_rx_punt_ctx, ctx);
	rcu_assign_pointer(g_wifi_rx_punt_cb, cb);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_register_rx_punt_cb);

void nnp_wifi_unregister_rx_punt_cb(nnp_wifi_rx_punt_cb_t cb)
{
	mutex_lock(&g_wifi_bind_lock);
	if (!cb || rcu_access_pointer(g_wifi_rx_punt_cb) == cb) {
		RCU_INIT_POINTER(g_wifi_rx_punt_cb, NULL);
		WRITE_ONCE(g_wifi_rx_punt_ctx, NULL);
	}
	mutex_unlock(&g_wifi_bind_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(nnp_wifi_unregister_rx_punt_cb);

/* Legacy flow_event_cb observer shim removed in Direct Flowtable-NPU v5.0 */

int nnp_wifi_register_bridge_event_cb(nnp_wifi_bridge_event_cb_t cb)
{
	if (!cb)
		return -EINVAL;
	mutex_lock(&g_wifi_bind_lock);
	rcu_assign_pointer(g_wifi_bridge_event_cb, cb);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_register_bridge_event_cb);

void nnp_wifi_unregister_bridge_event_cb(nnp_wifi_bridge_event_cb_t cb)
{
	mutex_lock(&g_wifi_bind_lock);
	if (!cb || rcu_access_pointer(g_wifi_bridge_event_cb) == cb)
		RCU_INIT_POINTER(g_wifi_bridge_event_cb, NULL);
	mutex_unlock(&g_wifi_bind_lock);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(nnp_wifi_unregister_bridge_event_cb);

void nnp_wifi_notify_bridge_event(int primary_br_ifindex)
{
	nnp_wifi_bridge_event_cb_t cb;

	rcu_read_lock();
	cb = rcu_dereference(g_wifi_bridge_event_cb);
	if (cb)
		cb(primary_br_ifindex);
	rcu_read_unlock();
}

int nnp_wifi_get_primary_br_ifindex(void)
{
	struct nnp_kmod_priv *vpriv;
	int br_ifidx = 0;

	vpriv = READ_ONCE(g_active_vpriv);
	if (vpriv)
		br_ifidx = READ_ONCE(vpriv->l2_br_ifindex);
	return br_ifidx;
}
EXPORT_SYMBOL_GPL(nnp_wifi_get_primary_br_ifindex);

bool nnp_wifi_rx_punt_active(const struct nnp_kmod_priv *vpriv)
{
	if (!vpriv || !vpriv->wifi_accel)
		return false;
	return rcu_access_pointer(g_wifi_rx_punt_cb) != NULL;
}

bool nnp_wifi_132_rx_pass2_active(const struct nnp_kmod_priv *vpriv)
{
	if (!vpriv || !vpriv->wifi_accel)
		return false;
	return READ_ONCE(vpriv->wifi_accel->rx_132_pass2_active);
}

void nnp_wifi_set_132_rx_pass2_active(struct nnp_kmod_priv *vpriv,
				      bool active)
{
	if (vpriv && vpriv->wifi_accel)
		WRITE_ONCE(vpriv->wifi_accel->rx_132_pass2_active, active);
}

u8 nnp_wifi_132_rx_vport_for_band(const struct nnp_kmod_priv *vpriv,
				  u8 band_idx)
{
	u8 mask = (vpriv && vpriv->base.is_zx279132) ? 1U : 3U;

	return (u8)(NNP_WIFI_132_RX_VPORT_BASE + (band_idx & mask));
}

int nnp_wifi_rx_punt_deliver(struct nnp_kmod_priv *vpriv, u8 hw_port,
			     struct sk_buff *skb)
{
	nnp_wifi_rx_punt_cb_t cb;
	void *ctx;
	int ret = -ENODEV;

	if (!skb)
		return -EINVAL;
	rcu_read_lock();
	cb = rcu_dereference(g_wifi_rx_punt_cb);
	ctx = READ_ONCE(g_wifi_rx_punt_ctx);
	if (cb)
		ret = cb(hw_port, skb, ctx);
	rcu_read_unlock();

	if (vpriv && vpriv->wifi_accel) {
		if (ret == 0)
			vpriv->wifi_accel->rx_punt_ok++;
		else
			vpriv->wifi_accel->rx_punt_drops++;
	}
	return ret;
}

void nnp_wifi_dbg_record_rx(struct nnp_kmod_priv *vpriv, u8 q, u32 w1,
			    u32 m3, const void *pkt, u16 len)
{
	struct nnp_wifi_accel_state *st;
	u8 rp = (u8)((w1 >> 16) & 0x3fU);

	if (!vpriv || !vpriv->wifi_accel)
		return;
	st = vpriv->wifi_accel;
	atomic64_inc(&st->rx_port_cnt[rp]);
	if (rp == 0U || rp > 6U || q == 11U) {
		WRITE_ONCE(st->last_nl_q, q);
		WRITE_ONCE(st->last_nl_w1, w1);
		WRITE_ONCE(st->last_nl_m3, m3);
		if (pkt && len >= 16U) {
			const u8 *p = pkt;

			WRITE_ONCE(st->last_nl_dw[0], get_unaligned_le32(&p[0]));
			WRITE_ONCE(st->last_nl_dw[1], get_unaligned_le32(&p[4]));
			WRITE_ONCE(st->last_nl_dw[2], get_unaligned_le32(&p[8]));
			WRITE_ONCE(st->last_nl_dw[3], get_unaligned_le32(&p[12]));
		}
	}
}

void nnp_wifi_accel_get_summary(const struct nnp_kmod_priv *vpriv,
				bool *enabled, u32 *peers)
{
	const struct nnp_wifi_accel_state *st;
	unsigned int i;
	u32 cnt = 0U;

	if (enabled)
		*enabled = false;
	if (peers)
		*peers = 0U;
	if (!vpriv || !vpriv->wifi_accel)
		return;
	st = vpriv->wifi_accel;
	if (enabled)
		*enabled = st->hw_datapath_active;
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i)
		if (st->peers[i].occupied)
			cnt++;
	if (peers)
		*peers = cnt;
}

void nnp_wifi_dbg_dump(const struct nnp_kmod_priv *vpriv, struct seq_file *m)
{
	const struct nnp_wifi_accel_state *st;
	unsigned int i, active_peers = 0U, active_vports = 0U;

	if (!vpriv || !vpriv->wifi_accel || !m)
		return;
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_BANDS; ++i)
		if (st->vports[i].registered)
			active_vports++;
	for (i = 0U; i < NNP_WIFI_MAX_PEERS; ++i)
		if (st->peers[i].occupied)
			active_peers++;
	seq_printf(m,
		   "wifi_accel: datapath=%u vports=%u peers=%u rx_punt_cb=%u rx_punt_ok=%llu rx_punt_drops=%llu\n",
		   st->hw_datapath_active ? 1U : 0U,
		   active_vports, active_peers,
		   rcu_access_pointer(g_wifi_rx_punt_cb) ? 1U : 0U,
		   st->rx_punt_ok, st->rx_punt_drops);
	seq_puts(m, "  rx_raw_ports:");
	for (i = 0U; i < 64U; ++i) {
		s64 cnt = atomic64_read(&st->rx_port_cnt[i]);

		if (cnt)
			seq_printf(m, " p%u=%lld", i, cnt);
	}
	seq_printf(m, "\n  last_nonlan: q=%u w1=0x%08x m3=0x%08x dw=%08x %08x %08x %08x\n",
		   READ_ONCE(st->last_nl_q), READ_ONCE(st->last_nl_w1),
		   READ_ONCE(st->last_nl_m3), READ_ONCE(st->last_nl_dw[0]),
		   READ_ONCE(st->last_nl_dw[1]), READ_ONCE(st->last_nl_dw[2]),
		   READ_ONCE(st->last_nl_dw[3]));
	for (i = 0U; i < NNP_WIFI_MAX_BANDS; ++i) {
		static const u32 cnt_regs[NNP_WIFI_MAX_BANDS] = {
			NNP_IDM_FREE2_CNT_REG, NNP_IDM_FREE3_CNT_REG,
			NNP_IDM_FREE4_CNT_REG,
		};
		u32 free_cnt = 0U;

		if (!st->vports[i].registered)
			continue;
		if (vpriv->base.nppt_base && (!vpriv->base.is_zx279132 || i < 2U))
			free_cnt = readl(vpriv->base.nppt_base + NNP_IDM_BASE +
					 cnt_regs[i]) & 0xffffU;
		seq_printf(m,
			   "  band[%u]: hw_port=%u chip_gen=%u rx_offload=%u ifindex=%d free_cons=%u free_cnt=%u zero_skips=%u\n",
			   i, st->vports[i].hw_port, st->vports[i].chip_gen,
			   st->vports[i].rx_offload_en, st->vports[i].ifindex,
			   st->vports[i].free_ring_cons, free_cnt,
			   st->vports[i].free_ring_zero_skips);
	}
	if (!vpriv->base.is_zx279132 && vpriv->base.nppt_base) {
		void __iomem *nppt = vpriv->base.nppt_base;
		void __iomem *idm = nppt + NNP_IDM_BASE;

		seq_printf(m,
			   "  hw133: ext=0x%08x dsc=0x%08x tmap=0x%08x rmap=0x%08x wspend=0x%08x red84=0x%08x red88=0x%08x bp_fmax=%u\n",
			   readl(nppt + NNP_NPPT_GLB_EXTEND_MODE_REG),
			   readl(nppt + NNP_NPPT_GLB_WOE_DESC_MODE_REG),
			   readl(nppt + 0x000194U),
			   readl(nppt + 0x008decU),
			   readl(nppt + 0x02c440U),
			   readl(nppt + NNP_RED_DESC_WATERMARK),
			   readl(nppt + NNP_QMG_WOE_RED_WATERMARK),
			   readl(idm + NNP_IDM_WOE_BP_FILL_MAX_LEN));
		for (i = 0U; i < 2U; ++i) {
			seq_printf(m,
				   "  idm_bp[%u]: depth=0x%08x base=0x%08x max=%u wr=%u rd=%u fifo=%u\n",
				   i,
				   readl(idm + NNP_IDM_WOE_BP_DEPTH(i)),
				   readl(idm + NNP_IDM_WOE_BP_BASE(i)),
				   readl(idm + NNP_IDM_WOE_BP_MAX_LEN(i)),
				   readl(idm + NNP_IDM_WOE_BP_WR_PTR(i)),
				   readl(idm + NNP_IDM_WOE_BP_RD_PTR(i)),
				   readl(idm + NNP_IDM_WOE_BP_FIFO_LEFT(i)));
		}
	}
}
