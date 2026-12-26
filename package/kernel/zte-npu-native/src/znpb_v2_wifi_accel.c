// SPDX-License-Identifier: GPL-2.0-only
/*
 * znpb_v2_wifi_accel.c — Vendor-Neutral NNP V2-SlotA Wi-Fi 6 / Wi-Fi 7 (EHT/MLO)
 * Narrow 6-Function Hardware Acceleration Bridge (`zte-npu-native` <-> `zte-nnp-wed`).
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

#include "znpb_v2_kmod.h"
#include "znpb_v2_ext_internal.h"
#include "zte_npu_ext_api.h"

/* === `SDT 17` & `SDT 18` Dual-Chip Idle ERAM Geometry (`[23616..31808) < 32768`) === */
#define ZV2_WIFI_SDT17_NO		17U
#define ZV2_WIFI_SDT17_BASE_BLK		23616U
#define ZV2_WIFI_SDT17_DEPTH		4096U

#define ZV2_WIFI_SDT18_NO		18U
#define ZV2_WIFI_SDT18_BASE_BLK		27712U
#define ZV2_WIFI_SDT18_DEPTH		4096U

/* ABI 2.3 `SDT 18` 16-bit TID slot (`m11_slota_sync.rs:2917..2926`) */
#define ZV2_WIFI_SDT18_TID_VALID	(1U << 15)
#define ZV2_WIFI_SDT18_TID_MLO		(1U << 14)
#define ZV2_WIFI_SDT18_WIN_SHIFT	8U
#define ZV2_WIFI_SDT18_BAID_MASK	0x003fU

/* ABI 2.3 `SDT 0` `w1[31:16]` (`port_flags_qid16`) WOE flags */
#define ZV2_SDT0_W1_FLAG_WOE_WCID_VFY	(1U << 1)  /* w1[17]: Stage-1 RX parse */
#define ZV2_SDT0_W1_FLAG_WOE_HW_TXD	(1U << 15) /* w1[31]: Stage-5 NP_SECTION */

/* `ZX279133` NPPT global WOE descriptor mode (`HAL-18`) */
#define ZV2_NPPT_GLB_EXTEND_MODE_REG	0x00018cU
#define ZV2_NPPT_GLB_WOE_DESC_MODE_REG	0x000190U

/* === `NPPT + 0x18000` Hardware 802.11 RX BA Reorder Engine (`HAL-10..12`) === */
#define ZV2_REORDER_BASE		0x018000U
#define ZV2_REORDER_EN_REG		(ZV2_REORDER_BASE + 0x0004U)
#define ZV2_REORDER_EN_ECO_MASK		0x0000003eU
#define ZV2_REORDER_EN_BIT		BIT(0)
#define ZV2_REORDER_RAM_INIT_REG	(ZV2_REORDER_BASE + 0x0008U)
#define ZV2_REORDER_RAM_DONE_REG	(ZV2_REORDER_BASE + 0x000cU)
#define ZV2_REORDER_IND_CMD_REG		(ZV2_REORDER_BASE + 0x0010U)
#define ZV2_REORDER_IND_STA_REG		(ZV2_REORDER_BASE + 0x0014U)
#define ZV2_REORDER_IND_DATA0_REG	(ZV2_REORDER_BASE + 0x0018U)
#define ZV2_REORDER_IND_DATA1_REG	(ZV2_REORDER_BASE + 0x001cU)
#define ZV2_REORDER_BA_CMD_REG		(ZV2_REORDER_BASE + 0x0038U)
#define ZV2_REORDER_STA_31_0_REG	(ZV2_REORDER_BASE + 0x003cU)
#define ZV2_REORDER_LPKT_MISS_REG	(ZV2_REORDER_BASE + 0x0044U)
#define ZV2_REORDER_FLUSH_ONE_REG	(ZV2_REORDER_BASE + 0x0048U)
#define ZV2_REORDER_FLUSH_ALL_REG	(ZV2_REORDER_BASE + 0x004cU)
#define ZV2_REORDER_FPKT_MISS_REG	(ZV2_REORDER_BASE + 0x0050U)
#define ZV2_REORDER_AMSDU_MISS_EN0_REG	(ZV2_REORDER_BASE + 0x0054U)
#define ZV2_REORDER_AMSDU_MISS_EN1_REG	(ZV2_REORDER_BASE + 0x0058U)
#define ZV2_REORDER_TU_TIME_REG		(ZV2_REORDER_BASE + 0x005cU)

#define ZV2_REORDER_IND_TABLE_DDR_BASE	(4U << 14)
#define ZV2_REORDER_IND_READY_BIT	BIT(0)
#define ZV2_REORDER_CMD_SETUP		0U
#define ZV2_REORDER_CMD_BAR_SSN		1U
#define ZV2_REORDER_CMD_DELETE		2U
#define ZV2_REORDER_CMD_FLUSH		3U
#define ZV2_REORDER_CMD_BUSY		BIT(31)
#define ZV2_REORDER_DEF_MAX_AMSDU	0xb1U

/* === `IDM + 0x0440..0x04dc` WOE Backpressure & `FREE_RING2/3/4` (`Catch #2, #3`) === */
#define ZV2_IDM_WOE_BP_DEPTH(b)		(0x0440U + 4U * (b))
#define ZV2_IDM_WOE_BP_BASE(b)		(0x044cU + 4U * (b))
#define ZV2_IDM_WOE_BP_MAX_LEN(b)	(0x0458U + 4U * (b))
#define ZV2_IDM_WOE_BP_WR_PTR(b)	(0x0464U + 4U * (b))
#define ZV2_IDM_WOE_BP_RD_PTR(b)	(0x0470U + 4U * (b))
#define ZV2_IDM_WOE_BP_SER		0x047cU
#define ZV2_IDM_WOE_BP_FILL_MAX_LEN	0x04c4U
#define ZV2_IDM_WOE_BP_RPTR_RST(b)	(0x04ccU + 4U * (b))
#define ZV2_IDM_WOE_BP_FIFO_LEFT(b)	(0x04d8U + 4U * (b))

#define ZV2_IDM_FREE23_ACK_REG		0x007cU
#define ZV2_IDM_FREE2_CNT_REG		0x008cU
#define ZV2_IDM_FREE3_CNT_REG		0x00f8U
#define ZV2_IDM_FREE4_ACK_REG		0x0418U
#define ZV2_IDM_FREE4_CNT_REG		0x041cU
#define ZV2_IDM_FREE_RING_ENTRIES	65536U
#define ZV2_IDM_FREE_RING_MASK		(ZV2_IDM_FREE_RING_ENTRIES - 1U)

#define ZV2_WIFI_MAX_PEERS		512U
#define ZV2_WIFI_PEER_NONE		0xffffU
#define ZV2_WIFI_PLCR_METER_BASE	520U
#define ZV2_WIFI_PLCR_METER_COUNT	128U

struct zv2_wifi_vport_state {
	u8  registered;
	u8  rx_offload_en;
	u8  chip_gen;
	u8  hw_port;
	int ifindex;
	u16 free_ring_cons;
	u16 pad0;
};

#define ZV2_WIFI_MAX_VAPS		16U

struct zv2_wifi_vap_entry {
	u8  active;
	u8  band_idx;
	u8  hw_port;
	u8  pad0;
	int ifindex;
};

struct zv2_wifi_peer_entry {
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
	u8  pad0;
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
};

struct zv2_wifi_ba_slot {
	u8  in_use;
	u8  is_mlo_shared;
	u8  tid3;
	u8  win_code3;
	u8  num_links;
	u8  pad0;
	u16 primary_wcid12;
	u16 ssn12;
	u16 win_size;
	u16 link_wcids12[NNP_WIFI_MAX_MLO_LINKS];
};

struct zv2_wifi_accel_state {
	struct zv2_wifi_vport_state vports[NNP_WIFI_MAX_BANDS];
	struct zv2_wifi_vap_entry vaps[ZV2_WIFI_MAX_VAPS];
	struct nnp_wifi_hw_cfg hw_cfg;
	bool hw_datapath_active;
	spinlock_t free_ring_lock;

	struct zv2_wifi_peer_entry peers[ZV2_WIFI_MAX_PEERS];
	u16 wcid_to_peer[NNP_WIFI_MAX_WCID];
	u8  wcid_ba_tx_mask[NNP_WIFI_MAX_WCID];
	u16 sdt18_shadow[NNP_WIFI_MAX_WCID][8];
	struct zv2_wifi_ba_slot ba_slots[NNP_WIFI_MAX_HW_BAIDS];
	u8  max_hw_baids;
	bool rx_132_pass2_active;
	u64 rx_punt_ok;
	u64 rx_punt_drops;
	u64 rx_port_cnt[64];
	u8  last_nl_q;
	u32 last_nl_w1;
	u32 last_nl_m3;
	u32 last_nl_dw[4];
};

static DEFINE_MUTEX(g_wifi_bind_lock);
static struct znpb_v2_kmod_priv *g_active_vpriv;
static nnp_wifi_rx_punt_cb_t __rcu g_wifi_rx_punt_cb;
static void *g_wifi_rx_punt_ctx;

static inline u8 zv2_wifi_win_size_to_code(u16 win_size, u16 *out_clamped)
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

static bool zv2_wifi_sdt_is_bound(const struct nnp_v2_driver *drv, u8 hw_sdt_no)
{
	if (!drv || !drv->fw_loaded)
		return false;
	if (hw_sdt_no < 64U)
		return (drv->sdts_bound_lo & BIT_ULL(hw_sdt_no)) != 0ULL;
	if (hw_sdt_no < 128U)
		return (drv->sdts_bound_hi & BIT_ULL(hw_sdt_no - 64U)) != 0ULL;
	return false;
}

/* Caller holds `vpriv->base.datapath_lock` */
static int zv2_wifi_write_sdt17_row_locked(struct znpb_v2_kmod_priv *vpriv,
					   u16 wcid12,
					   const struct zv2_wifi_peer_entry *pe,
					   u8 link_band2)
{
	struct nnp_v2_driver *drv = vpriv->v2_drv;
	const u8 *mac;
	u8 row16[16];
	u32 w0, w1, w2, w3;
	u8 hw_vport6;

	if (!drv || !drv->hw_ops.eram_write_row16 || wcid12 >= NNP_WIFI_MAX_WCID)
		return 0;
	if (!zv2_wifi_sdt_is_bound(drv, ZV2_WIFI_SDT17_NO))
		return 0;

	memset(row16, 0, sizeof(row16));
	if (pe && pe->occupied) {
		mac = pe->is_mlo ? pe->mld_mac : pe->sta_mac;
		/*
		 * On ZX279132, Pass 1 submits frames into NPPT HW BA Reorder
		 * with `r17[31:26] = vport6` in `16..47` so Pass 2 enters
		 * `SPA[16..47] -> ad80[68]` without re-entering Pass 1 (`SPA[49..50]`).
		 * DL TX egress keeps `49 + link_band2` via `zv2_wifi_lookup_peer_mlo_ext`.
		 */
		hw_vport6 = vpriv->base.is_zx279132 ?
			    (u8)(NNP_WIFI_132_RX_VPORT_BASE + (link_band2 & 1U)) :
			    (u8)(NNP_WIFI_VPORT_BAND0 + (link_band2 & 0x3U));
		/* ABI 2.3 `SDT 17` (`m11_slota_sync.rs:2890..2898`): w0[5:0]=vport6, w0[17:6]=vid12 */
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
	return drv->hw_ops.eram_write_row16(drv->hw_ctx, ZV2_WIFI_SDT17_BASE_BLK,
					    wcid12, row16);
}

/* Caller holds `vpriv->base.datapath_lock` */
static int zv2_wifi_write_sdt18_row_locked(struct znpb_v2_kmod_priv *vpriv,
					   u16 wcid12)
{
	struct zv2_wifi_accel_state *st = vpriv->wifi_accel;
	struct nnp_v2_driver *drv = vpriv->v2_drv;
	u8 row16[16];
	unsigned int t;

	if (!st || !drv || !drv->hw_ops.eram_write_row16 ||
	    wcid12 >= NNP_WIFI_MAX_WCID)
		return 0;
	if (!zv2_wifi_sdt_is_bound(drv, ZV2_WIFI_SDT18_NO))
		return 0;

	for (t = 0U; t < 8U; ++t)
		put_unaligned_le16(st->sdt18_shadow[wcid12][t], &row16[2U * t]);
	return drv->hw_ops.eram_write_row16(drv->hw_ctx, ZV2_WIFI_SDT18_BASE_BLK,
					    wcid12, row16);
}

/*
 * Compile & upsert full 12-bit `wcid12` (`1..4095`) + `woe_mlo_ext32` (`w3`)
 * directly into `SDT 12` (`8B key, 16B val`), bypassing old `ABI 2.1` `543` cap.
 * Caller holds `vpriv->base.datapath_lock`.
 */
static int zv2_wifi_upsert_sdt12_peer_locked(struct znpb_v2_kmod_priv *vpriv,
					     struct zv2_wifi_peer_entry *pe)
{
	struct nnp_v2_driver *drv = vpriv->v2_drv;
	struct nnp_v2_sdt12_woe_sta_key k;
	struct nnp_v2_sdt12_woe_sta_val v;
	u8 rw_tmp[48];
	const u8 *dmac;
	u32 w0, w1;
	int rc;

	if (!drv || !drv->fw_loaded ||
	    !zv2_wifi_sdt_is_bound(drv, NNP_V2_SDT12_WOE_STA_SDT_NO))
		return 0;

	dmac = pe->is_mlo ? pe->mld_mac : pe->sta_mac;
	if (!is_valid_ether_addr(dmac) || pe->bss_vid12 >= 0x0fffU ||
	    pe->pri_wcid12 == 0U || pe->pri_wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;

	memset(&k, 0, sizeof(k));
	memcpy(k.sta_dmac, dmac, ETH_ALEN);
	put_unaligned_le16(pe->bss_vid12, &k.bss_vid12);
	rc = nnp_v2_zcam_pack_key_rw((const u8 *)&k, 8U, 16U, rw_tmp);
	if (rc)
		return rc;

	if (pe->sdt12_installed &&
	    memcmp(pe->sdt12_key_rw8, rw_tmp, 8U) != 0) {
		(void)nnp_v2_zcam5120_delete(&drv->zcam_ledger,
					     NNP_V2_SDT12_WOE_STA_SDT_NO,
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
	     NNP_V2_FLOW_W0_SW_VALID;
	w0 &= NNP_V2_ZCAM_W0_HIT_SAFE_MASK;

	w1 = (u32)pe->ba_tx_mask8 |
	     (((u32)pe->pri_bss6 & 0xffU) << 8) |
	     (((u32)(pe->enable_plcr ? pe->plcr_meter12 : 0U) & 0x0fffU) << 16);

	memset(&v, 0, sizeof(v));
	put_unaligned_le32(w0, &v.vport_auth_tid_wcid31);
	put_unaligned_le32(w1, &v.ba_mask8_bss8_plcr12);
	put_unaligned_le32(0U, &v.tx_pkts);
	put_unaligned_le32(pe->mlo_ext32 & 0x7fffffffU, &v.reserved_w3);

	rc = nnp_v2_zcam5120_upsert(&drv->zcam_ledger,
				    NNP_V2_SDT12_WOE_STA_SDT_NO,
				    rw_tmp, 8U, (const u8 *)&v, 16U, false,
				    drv->hw_ops.zcam_write_entry, drv->hw_ctx,
				    NULL);
	if (rc == 0) {
		memcpy(pe->sdt12_key_rw8, rw_tmp, 8U);
		pe->sdt12_installed = 1U;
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
static void zv2_wifi_sync_sdt4_nhs_for_peer_locked(struct znpb_v2_kmod_priv *vpriv,
						   const struct zv2_wifi_peer_entry *pe)
{
	struct nnp_v2_driver *drv = vpriv->v2_drv;
	struct nnp_v2_zcam5120_ledger *ledger;
	unsigned int idx;

	if (!drv || !drv->fw_loaded || !pe || !pe->occupied)
		return;
	ledger = &drv->zcam_ledger;

	for (idx = 1U; idx <= NNP_V2_MAX_NH_INDEX; ++idx) {
		struct nnp_v2_nh_slot *s = &ledger->nh_slots[idx];
		struct nnp_v2_sdt4_nh_encap_val v;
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

		w0 = ((u32)s->spec.dst_port6 & NNP_V2_NH_W0_PORT_MASK) |
		     (s->spec.rewrite_mac ? NNP_V2_NH_W0_REWRITE_MAC : 0U) |
		     ((s->spec.vlan_op == 1U) ? NNP_V2_NH_W0_VLAN_PUSH : 0U) |
		     ((s->spec.vlan_op == 2U) ? NNP_V2_NH_W0_VLAN_POP : 0U) |
		     ((s->spec.vlan_op == 3U) ? NNP_V2_NH_W0_VLAN_MANGLE : 0U) |
		     (s->spec.pppoe_push ? NNP_V2_NH_W0_PPPOE_PUSH : 0U) |
		     (s->spec.qinq_push ? NNP_V2_NH_W0_QINQ_PUSH : 0U) |
		     NNP_V2_NH_W0_SW_VALID |
		     NNP_V2_NH_W0_WOE_ROUTED |
		     (s->spec.woe_use_dscp_tid ? NNP_V2_NH_W0_WOE_USE_DSCP_TID : 0U) |
		     (((u32)s->spec.woe_default_tid3 & 7U) <<
		      NNP_V2_NH_W0_WOE_DEF_TID3_SHIFT) |
		     ((u32)s->spec.woe_ba_mask8 <<
		      NNP_V2_NH_W0_WOE_BA_MASK8_SHIFT);
		w0 &= NNP_V2_ZCAM_W0_HIT_SAFE_MASK;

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
		     (((u32)s->spec.woe_wcid12 & 0x0fffU) << 16);
		put_unaligned_le32(w7, &v.inner_tci16_and_gem_or_wcid16);

		(void)nnp_v2_zcam5120_upsert(ledger, NNP_V2_SDT4_NH_ENCAP_SDT_NO,
					     s->key_rw4, 4U, (const u8 *)&v, 32U,
					     true, drv->hw_ops.zcam_write_entry,
					     drv->hw_ctx, NULL);
	}
}

/* Caller holds `priv->np_ind_lock` */
static int zv2_reorder_write_baid_ddr_locked(struct znpb_priv *priv, u8 baid,
					     u32 slot_ddr_pa)
{
	u32 st;
	int ret;

	/*
	 * Silicon-verified write sequence (`np.ko` / Slot B `zx279133-np.c:7958`):
	 * write `IND_CMD` FIRST to select `(table_sel=4, baid)`, poll `IND_STA BIT(0)`,
	 * THEN write `IND_DATA0` to commit the DDR physical base and poll `IND_STA BIT(0)`.
	 */
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZV2_REORDER_IND_STA_REG,
					st, (st & ZV2_REORDER_IND_READY_BIT) != 0U,
					1, 2000);
	if (ret)
		return ret;
	writel(ZV2_REORDER_IND_TABLE_DDR_BASE | ((u32)baid & 0x3fffU),
	       priv->nppt_base + ZV2_REORDER_IND_CMD_REG);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZV2_REORDER_IND_STA_REG,
					st, (st & ZV2_REORDER_IND_READY_BIT) != 0U,
					1, 2000);
	if (ret)
		return ret;
	writel(slot_ddr_pa, priv->nppt_base + ZV2_REORDER_IND_DATA0_REG);
	return readl_poll_timeout_atomic(priv->nppt_base + ZV2_REORDER_IND_STA_REG,
					 st, (st & ZV2_REORDER_IND_READY_BIT) != 0U,
					 1, 2000);
}

/* Caller holds `priv->np_ind_lock` */
static int zv2_reorder_exec_ba_cmd_locked(struct znpb_priv *priv, u8 baid,
					  u8 cmd2, u8 max_amsdu8,
					  u8 win_code3, u16 ssn12)
{
	u32 agclk, st, word;
	int ret;

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_REORDER);
	/*
	 * `FG-NNP-WED-14`: Before `SETUP`, inspect hardware `STA_31_0 (0x1803c)`
	 * and force `FLUSH(3) + DELETE(2)` if the BAID slot is still active!
	 */
	if (cmd2 == ZV2_REORDER_CMD_SETUP &&
	    (readl(priv->nppt_base + ZV2_REORDER_STA_31_0_REG) &
	     BIT(baid & 0x1fU)) != 0U) {
		(void)readl_poll_timeout_atomic(
			priv->nppt_base + ZV2_REORDER_BA_CMD_REG,
			st, !(st & ZV2_REORDER_CMD_BUSY), 1, 1000);
		writel(ZV2_REORDER_CMD_BUSY | (((u32)baid & 0x1fU) << 25) |
		       (ZV2_REORDER_CMD_FLUSH << 23),
		       priv->nppt_base + ZV2_REORDER_BA_CMD_REG);
		(void)readl_poll_timeout_atomic(
			priv->nppt_base + ZV2_REORDER_BA_CMD_REG,
			st, !(st & ZV2_REORDER_CMD_BUSY), 1, 1000);
		writel(ZV2_REORDER_CMD_BUSY | (((u32)baid & 0x1fU) << 25) |
		       (ZV2_REORDER_CMD_DELETE << 23),
		       priv->nppt_base + ZV2_REORDER_BA_CMD_REG);
	}
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZV2_REORDER_BA_CMD_REG,
					st, !(st & ZV2_REORDER_CMD_BUSY),
					1, 1000);
	if (!ret) {
		word = ZV2_REORDER_CMD_BUSY |
		       (((u32)baid & 0x1fU) << 25) |
		       (((u32)cmd2 & 0x3U) << 23) |
		       (((u32)max_amsdu8 & 0xffU) << 15) |
		       (((u32)win_code3 & 0x7U) << 12) |
		       ((u32)ssn12 & 0x0fffU);
		writel(word, priv->nppt_base + ZV2_REORDER_BA_CMD_REG);
		ret = readl_poll_timeout_atomic(
			priv->nppt_base + ZV2_REORDER_BA_CMD_REG,
			st, !(st & ZV2_REORDER_CMD_BUSY), 1, 1000);
		if (!ret && cmd2 == ZV2_REORDER_CMD_DELETE)
			(void)readl_poll_timeout_atomic(
				priv->nppt_base + ZV2_REORDER_STA_31_0_REG,
				st, !(st & BIT(baid & 0x1fU)), 1, 1000);
	}
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

/* Caller holds `vpriv->base.datapath_lock` */
static void zv2_reorder_sync_tu_aging_locked(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_wifi_accel_state *st = vpriv->wifi_accel;
	struct znpb_priv *priv = &vpriv->base;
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
	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_REORDER);
	writel(tu, priv->nppt_base + ZV2_REORDER_TU_TIME_REG);
	znpb_pps_agclk_put(priv, agclk);
	mutex_unlock(&priv->np_ind_lock);
}

/* Caller holds `vpriv->base.datapath_lock` */
static void zv2_wifi_enable_sdt0_features_locked(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_wifi_accel_state *st = vpriv->wifi_accel;
	struct nnp_v2_driver *drv = vpriv->v2_drv;
	u32 sup, uni_feats, woe_feats;
	u64 woe_ports_bmap = 0ULL, wired_bmap = 0x7fULL;
	unsigned int b, p;

	if (!st || !drv || !drv->fw_loaded)
		return;
	sup = drv->manifest.hdr.supported_feature_mask;
	if ((sup & NNP_V2_FEAT_WOE) == 0U)
		return;

	for (b = 0U; b < NNP_WIFI_MAX_BANDS; ++b) {
		if (st->vports[b].registered)
			woe_ports_bmap |= BIT_ULL(st->vports[b].hw_port);
	}
	if (!woe_ports_bmap && !st->hw_datapath_active)
		return;

	if (vpriv->base.has_pon_port && vpriv->base.pon_hw_port < 64U)
		wired_bmap |= BIT_ULL(vpriv->base.pon_hw_port);

	uni_feats = sup & (BIT(0) | BIT(1) | NNP_V2_FEAT_WOE);
	(void)nnp_v2_drv_set_feature_ports(drv, wired_bmap, uni_feats, true);
	for (p = 0U; p < 64U; ++p) {
		if (wired_bmap & BIT_ULL(p))
			(void)nnp_v2_drv_set_port_w1_flag(
				drv, (u8)p, ZV2_SDT0_W1_FLAG_WOE_HW_TXD, true);
	}

	if (woe_ports_bmap) {
		int rc_f, rc_t, rc_v, rc_m;
		u64 rx132_bmap = 0ULL;

		woe_feats = sup & (GENMASK(5, 0) | BIT(7) | NNP_V2_FEAT_WOE);
		if (vpriv->base.is_zx279132) {
			for (b = 0U; b < 2U; ++b) {
				if (st->vports[b].registered)
					rx132_bmap |= BIT_ULL(NNP_WIFI_132_RX_VPORT_BASE + b);
			}
		}
		rc_f = nnp_v2_drv_set_feature_ports(
			drv, woe_ports_bmap | rx132_bmap, woe_feats, true);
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
			rc_t = nnp_v2_drv_set_port_w1_flag(
				drv, hp, ZV2_SDT0_W1_FLAG_WOE_HW_TXD, true);
			rc_v = nnp_v2_drv_set_port_w1_flag(
				drv, hp, ZV2_SDT0_W1_FLAG_WOE_WCID_VFY,
				mode2 != 0U);
			rc_m = nnp_v2_drv_set_port_woe_chip_mode(drv, hp, mode2);
			if (rc_f || rc_t || rc_v || rc_m)
				pr_warn("znpb-wifi: sdt0 sync port=%u mode=%u rc=%d/%d/%d/%d\n",
					hp, mode2, rc_f, rc_t, rc_v, rc_m);
			if (vpriv->base.is_zx279132 && b < 2U) {
				u8 rp = (u8)(NNP_WIFI_132_RX_VPORT_BASE + b);

				/* Pass 2 receives pure 802.3 from NPPT Reorder: WCID_VFY=0, mode=0 */
				(void)nnp_v2_drv_set_port_w1_flag(
					drv, rp, ZV2_SDT0_W1_FLAG_WOE_HW_TXD, true);
				(void)nnp_v2_drv_set_port_w1_flag(
					drv, rp, ZV2_SDT0_W1_FLAG_WOE_WCID_VFY, false);
				(void)nnp_v2_drv_set_port_woe_chip_mode(drv, rp, 0U);
			}
		}
	}
}

static void zv2_wifi_unbind_peer_wcids(struct zv2_wifi_accel_state *st,
				       u16 peer_idx)
{
	struct zv2_wifi_peer_entry *pe = &st->peers[peer_idx];
	unsigned int i;

	if (pe->pri_wcid12 < NNP_WIFI_MAX_WCID &&
	    st->wcid_to_peer[pe->pri_wcid12] == peer_idx)
		st->wcid_to_peer[pe->pri_wcid12] = ZV2_WIFI_PEER_NONE;
	if (pe->sec_wcid12 < NNP_WIFI_MAX_WCID &&
	    st->wcid_to_peer[pe->sec_wcid12] == peer_idx)
		st->wcid_to_peer[pe->sec_wcid12] = ZV2_WIFI_PEER_NONE;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if (lw < NNP_WIFI_MAX_WCID && st->wcid_to_peer[lw] == peer_idx)
			st->wcid_to_peer[lw] = ZV2_WIFI_PEER_NONE;
	}
}

/*
 * Flush all active 5-tuple hardware flows (`SDT 2 / SDT 3 / SDT 9`) belonging
 * to a disassociating STA (`FG-NNP-WED-16/17`). MLO link switches (`sta_mlo_update`)
 * NEVER call this helper (`FG-NNP-WED-29` 0-flush MBB update).
 * Caller holds `vpriv->base.datapath_lock`.
 */
static void zv2_wifi_flush_peer_flows_locked(struct znpb_v2_kmod_priv *vpriv,
					     const struct zv2_wifi_peer_entry *pe)
{
	if (!vpriv || !pe)
		return;
	zv2_flow_offload_flush_wifi_peer_locked(vpriv, pe->pri_wcid12,
						pe->sta_mac, pe->mld_mac,
						pe->is_mlo != 0U);
}

static void zv2_wifi_bind_vap_locked(struct zv2_wifi_accel_state *st,
				     u8 band_idx, u8 hw_port, int ifindex)
{
	unsigned int i, free_idx = ZV2_WIFI_MAX_VAPS;

	if (ifindex <= 0)
		return;
	for (i = 0U; i < ZV2_WIFI_MAX_VAPS; ++i) {
		if (st->vaps[i].active && st->vaps[i].ifindex == ifindex) {
			st->vaps[i].band_idx = band_idx;
			st->vaps[i].hw_port = hw_port;
			return;
		}
		if (!st->vaps[i].active && free_idx == ZV2_WIFI_MAX_VAPS)
			free_idx = i;
	}
	if (free_idx < ZV2_WIFI_MAX_VAPS) {
		st->vaps[free_idx].active = 1U;
		st->vaps[free_idx].band_idx = band_idx;
		st->vaps[free_idx].hw_port = hw_port;
		st->vaps[free_idx].ifindex = ifindex;
	}
}

/* =========================================================================
 * Narrow 6-Function `struct nnp_wifi_accel_ops` Implementation
 * ========================================================================= */

int nnp_wifi_register_vport(u8 band_idx, u8 chip_gen,
			    struct net_device *netdev,
			    bool rx_offload_en, u8 *out_hw_port)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	bool need_flush = false;
	u8 hw_port;

	if (band_idx >= NNP_WIFI_MAX_BANDS || chip_gen > NNP_WOE_CHIP_QCA32B)
		return -EINVAL;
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
		st->vports[band_idx].ifindex = netdev->ifindex;
		zv2_wifi_bind_vap_locked(st, band_idx, hw_port, netdev->ifindex);
		zv2_wifi_enable_sdt0_features_locked(vpriv);
	} else {
		unsigned int vi;

		for (vi = 0U; vi < ZV2_WIFI_MAX_VAPS; ++vi) {
			if (st->vaps[vi].active && st->vaps[vi].band_idx == band_idx)
				memset(&st->vaps[vi], 0, sizeof(st->vaps[vi]));
		}
		st->vports[band_idx].registered = 0U;
		st->vports[band_idx].rx_offload_en = 0U;
		st->vports[band_idx].ifindex = 0;
		need_flush = true;
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	if (need_flush)
		znpb_flow_offload_flush_port(&vpriv->base, hw_port);
	mutex_unlock(&g_wifi_bind_lock);

	if (out_hw_port)
		*out_hw_port = hw_port;
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_register_vport);

int nnp_wifi_sta_upsert(const struct nnp_wifi_sta_cfg *cfg)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct zv2_wifi_peer_entry *pe = NULL;
	const u8 *match_mac;
	u16 slot = ZV2_WIFI_PEER_NONE, free_slot = ZV2_WIFI_PEER_NONE, i;
	u16 clear_plcr_meter = 0U;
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
	for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i) {
		if (!st->peers[i].occupied) {
			if (free_slot == ZV2_WIFI_PEER_NONE)
				free_slot = i;
			continue;
		}
		if ((cfg->is_mlo && st->peers[i].is_mlo &&
		     ether_addr_equal(st->peers[i].mld_mac, cfg->mld_mac)) ||
		    ether_addr_equal(st->peers[i].sta_mac, cfg->sta_mac) ||
		    st->peers[i].pri_wcid12 == cfg->wcid12) {
			slot = i;
			break;
		}
	}

	if (cfg->remove) {
		if (slot != ZV2_WIFI_PEER_NONE) {
			pe = &st->peers[slot];
			if (pe->sdt12_installed && vpriv->v2_drv &&
			    vpriv->v2_drv->fw_loaded) {
				(void)nnp_v2_zcam5120_delete(
					&vpriv->v2_drv->zcam_ledger,
					NNP_V2_SDT12_WOE_STA_SDT_NO,
					pe->sdt12_key_rw8, 8U,
					vpriv->v2_drv->hw_ops.zcam_write_entry,
					vpriv->v2_drv->hw_ctx);
			}
			(void)zv2_wifi_write_sdt17_row_locked(vpriv,
							      pe->pri_wcid12,
							      NULL, 0U);
			for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
				u16 lw = pe->link_wcids12[i];

				if (lw > 0U && lw < NNP_WIFI_MAX_WCID)
					(void)zv2_wifi_write_sdt17_row_locked(
						vpriv, lw, NULL, 0U);
			}
			zv2_wifi_flush_peer_flows_locked(vpriv, pe);
			if (pe->enable_plcr &&
			    pe->plcr_meter12 >= ZV2_WIFI_PLCR_METER_BASE &&
			    pe->plcr_meter12 < ZV2_WIFI_PLCR_METER_BASE +
					       ZV2_WIFI_PLCR_METER_COUNT)
				clear_plcr_meter = pe->plcr_meter12;
			st->wcid_ba_tx_mask[pe->pri_wcid12] = 0U;
			zv2_wifi_unbind_peer_wcids(st, slot);
			memset(pe, 0, sizeof(*pe));
		} else {
			(void)zv2_wifi_write_sdt17_row_locked(vpriv, cfg->wcid12,
							      NULL, 0U);
			st->wcid_ba_tx_mask[cfg->wcid12] = 0U;
		}
		goto out_unlock;
	}

	if (slot == ZV2_WIFI_PEER_NONE) {
		if (free_slot == ZV2_WIFI_PEER_NONE) {
			ret = -ENOSPC;
			goto out_unlock;
		}
		slot = free_slot;
		memset(&st->peers[slot], 0, sizeof(st->peers[slot]));
	} else {
		zv2_wifi_unbind_peer_wcids(st, slot);
	}

	pe = &st->peers[slot];
	pe->occupied = 1U;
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
	pe->enable_plcr = cfg->enable_plcr ? 1U : 0U;
	pe->plcr_meter12 = cfg->plcr_meter12 & 0x0fffU;
	pe->mld_group10 = cfg->mld_group10 ? (cfg->mld_group10 & 0x03ffU) :
					     ((slot + 1U) & 0x03ffU);
	pe->sec_valid = (cfg->is_mlo && cfg->sec_valid &&
			 cfg->sec_wcid12 > 0U &&
			 cfg->sec_wcid12 < NNP_WIFI_MAX_WCID) ? 1U : 0U;
	pe->sec_band2 = cfg->sec_band2 & 0x3U;
	pe->sec_bss6 = cfg->sec_bss6 & 0x3fU;
	pe->tid_steer_mask8 = cfg->tid_steer_mask8;
	pe->sec_wcid12 = pe->sec_valid ? cfg->sec_wcid12 : 0U;
	pe->valid_links_mask = cfg->valid_links_mask;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i)
		pe->link_wcids12[i] = cfg->link_wcids12[i];

	pe->mlo_ext32 = nnp_woe_pack_mlo_ext32(pe->sec_valid != 0U,
					       pe->chip_gen,
					       pe->tid_steer_mask8,
					       pe->sec_bss6,
					       pe->sec_band2,
					       pe->sec_wcid12);

	st->wcid_to_peer[pe->pri_wcid12] = slot;
	if (pe->sec_valid)
		st->wcid_to_peer[pe->sec_wcid12] = slot;
	for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
		u16 lw = pe->link_wcids12[i];

		if ((pe->valid_links_mask & BIT(i)) &&
		    lw > 0U && lw < NNP_WIFI_MAX_WCID)
			st->wcid_to_peer[lw] = slot;
	}

	ret = zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	if (!ret) {
		(void)zv2_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
						      pe->pri_band2);
		for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
			u16 lw = pe->link_wcids12[i];

			if ((pe->valid_links_mask & BIT(i)) &&
			    lw > 0U && lw < NNP_WIFI_MAX_WCID &&
			    lw != pe->pri_wcid12)
				(void)zv2_wifi_write_sdt17_row_locked(
					vpriv, lw, pe, (u8)i);
		}
		zv2_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	}

out_unlock:
	mutex_unlock(&vpriv->base.datapath_lock);
	if (clear_plcr_meter)
		(void)znpb_plcr_configure_meter(&vpriv->base, clear_plcr_meter,
						0U, 0U, 0U);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_upsert);

int nnp_wifi_sta_set_plcr(u16 wcid12, u32 kbps, u32 burst_ms)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct zv2_wifi_peer_entry *pe;
	u16 slot, meter_id;
	int ret = 0;

	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID)
		return -EINVAL;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return -ENODEV;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	slot = st->wcid_to_peer[wcid12];
	if (slot == ZV2_WIFI_PEER_NONE || slot >= ZV2_WIFI_PLCR_METER_COUNT ||
	    !st->peers[slot].occupied) {
		mutex_unlock(&vpriv->base.datapath_lock);
		mutex_unlock(&g_wifi_bind_lock);
		return (slot == ZV2_WIFI_PEER_NONE) ? -ENOENT : -ENOSPC;
	}
	meter_id = (u16)(ZV2_WIFI_PLCR_METER_BASE + slot);
	pe = &st->peers[slot];

	if (kbps == 0U) {
		if (pe->enable_plcr || pe->plcr_meter12) {
			pe->enable_plcr = 0U;
			pe->plcr_meter12 = 0U;
			ret = zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		}
		mutex_unlock(&vpriv->base.datapath_lock);
		(void)znpb_plcr_configure_meter(&vpriv->base, meter_id,
						0U, 0U, 0U);
		mutex_unlock(&g_wifi_bind_lock);
		return ret;
	}
	mutex_unlock(&vpriv->base.datapath_lock);

	ret = znpb_plcr_configure_meter(&vpriv->base, meter_id, kbps, kbps,
					burst_ms ? burst_ms : 20U);
	if (ret) {
		mutex_unlock(&g_wifi_bind_lock);
		return ret;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	if (st && slot < ZV2_WIFI_PLCR_METER_COUNT && st->peers[slot].occupied &&
	    st->wcid_to_peer[wcid12] == slot) {
		pe = &st->peers[slot];
		pe->enable_plcr = 1U;
		pe->plcr_meter12 = meter_id;
		ret = zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_set_plcr);

void nnp_wifi_sta_plcr_reset_all(void)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	u16 clear_mask[8] = {};
	u16 i;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	st = vpriv->wifi_accel;
	for (i = 0U; i < ZV2_WIFI_PLCR_METER_COUNT && i < ZV2_WIFI_MAX_PEERS; ++i) {
		struct zv2_wifi_peer_entry *pe = &st->peers[i];

		if (pe->occupied && pe->enable_plcr) {
			pe->enable_plcr = 0U;
			pe->plcr_meter12 = 0U;
			(void)zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
			clear_mask[i >> 4] |= (u16)BIT(i & 15U);
		}
	}
	mutex_unlock(&vpriv->base.datapath_lock);

	for (i = 0U; i < ZV2_WIFI_PLCR_METER_COUNT; ++i) {
		if (clear_mask[i >> 4] & BIT(i & 15U))
			(void)znpb_plcr_configure_meter(
				&vpriv->base,
				(u16)(ZV2_WIFI_PLCR_METER_BASE + i),
				0U, 0U, 0U);
	}
	mutex_unlock(&g_wifi_bind_lock);
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_plcr_reset_all);

int nnp_wifi_l2_fdb_touch(const u8 mac[6])
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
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
	for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i) {
		struct zv2_wifi_peer_entry *pe = &st->peers[i];

		if (!pe->occupied)
			continue;
		if (ether_addr_equal(pe->sta_mac, mac) ||
		    (pe->is_mlo && ether_addr_equal(pe->mld_mac, mac))) {
			if (pe->authorized && !pe->sdt12_installed)
				(void)zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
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
	struct znpb_v2_kmod_priv *vpriv;
	struct znpb_priv *priv;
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
		bmu_free = readl(priv->nppt_base + ZNPB_BMU_BPPE_CNT) & 0x3fffU;
		qmg_wm = readl(priv->nppt_base + ZNPB_QMG_WATERMARK);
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
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct zv2_wifi_peer_entry *pe = NULL;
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
	for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i) {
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

	/* Zero-flush MBB update of `SDT 12` (`w0`, `w3`) & `SDT 4` (`w0`, `w6`, `w7`) */
	ret = zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
	zv2_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	(void)zv2_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
					      pe->pri_band2);
	if (pe->sec_valid)
		(void)zv2_wifi_write_sdt17_row_locked(vpriv, pe->sec_wcid12, pe,
						      pe->sec_band2);

out_unlock:
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_sta_mlo_update);

int nnp_wifi_tx_ba_set(u16 wcid12, u8 tid3, bool operational)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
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
	if (peer_idx < ZV2_WIFI_MAX_PEERS && st->peers[peer_idx].occupied) {
		struct zv2_wifi_peer_entry *pe = &st->peers[peer_idx];

		if (operational)
			pe->ba_tx_mask8 |= bit;
		else
			pe->ba_tx_mask8 &= (u8)~bit;
		(void)zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		zv2_wifi_sync_sdt4_nhs_for_peer_locked(vpriv, pe);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_tx_ba_set);

static int zv2_find_ba_slot_locked(const struct zv2_wifi_accel_state *st,
				   const struct nnp_wifi_rx_ba_req *req)
{
	unsigned int i, j, k;

	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		const struct zv2_wifi_ba_slot *bs = &st->ba_slots[i];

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
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct zv2_wifi_ba_slot *bs;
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
	baid = zv2_find_ba_slot_locked(st, req);

	if (req->op == NNP_WIFI_RX_BA_SETUP) {
		u16 clamped_win = 64U;
		u8 win_code = zv2_wifi_win_size_to_code(req->win_size,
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
					(void)zv2_wifi_write_sdt18_row_locked(
						vpriv, ow);
				}
			}
			mutex_lock(&vpriv->base.np_ind_lock);
			(void)zv2_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, ZV2_REORDER_CMD_FLUSH,
				0U, 0U, 0U);
			(void)zv2_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, ZV2_REORDER_CMD_DELETE,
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
		ret = zv2_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, ZV2_REORDER_CMD_SETUP,
			ZV2_REORDER_DEF_MAX_AMSDU, win_code, bs->ssn12);
		mutex_unlock(&vpriv->base.np_ind_lock);
		if (ret) {
			memset(bs, 0, sizeof(*bs));
			goto out_unlock;
		}

		slot_val = ZV2_WIFI_SDT18_TID_VALID |
			   (bs->is_mlo_shared ? ZV2_WIFI_SDT18_TID_MLO : 0U) |
			   ((u16)(win_code & 0x7U) << ZV2_WIFI_SDT18_WIN_SHIFT) |
			   ((u16)baid & ZV2_WIFI_SDT18_BAID_MASK);
		for (i = 0U; i < bs->num_links; ++i) {
			u16 lw = bs->link_wcids12[i];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID) {
				st->sdt18_shadow[lw][bs->tid3] = slot_val;
				(void)zv2_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		zv2_reorder_sync_tu_aging_locked(vpriv);
		req->out_baid = (u8)baid;
	} else if (req->op == NNP_WIFI_RX_BA_BAR_SSN) {
		if (baid < 0) {
			ret = -ENOENT;
			goto out_unlock;
		}
		bs = &st->ba_slots[baid];
		bs->ssn12 = req->ssn12 & 0x0fffU;
		mutex_lock(&vpriv->base.np_ind_lock);
		ret = zv2_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, ZV2_REORDER_CMD_BAR_SSN,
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
				(void)zv2_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		/* 2. Execute OEM-exact `FLUSH(3)` -> `DELETE(2)` (`Catch #4` / `EQ3`) */
		mutex_lock(&vpriv->base.np_ind_lock);
		ret = zv2_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)baid, ZV2_REORDER_CMD_FLUSH,
			0U, 0U, 0U);
		if (!ret)
			ret = zv2_reorder_exec_ba_cmd_locked(
				&vpriv->base, (u8)baid, ZV2_REORDER_CMD_DELETE,
				0U, 0U, 0U);
		mutex_unlock(&vpriv->base.np_ind_lock);
		memset(bs, 0, sizeof(*bs));
		zv2_reorder_sync_tu_aging_locked(vpriv);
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
		ZNPB_IDM_FREE_RING2, ZNPB_IDM_FREE_RING3, ZNPB_IDM_FREE_RING4,
	};
	static const u32 cnt_regs[NNP_WIFI_MAX_BANDS] = {
		ZV2_IDM_FREE2_CNT_REG, ZV2_IDM_FREE3_CNT_REG,
		ZV2_IDM_FREE4_CNT_REG,
	};
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct znpb_priv *priv;
	void __iomem *idm;
	__be32 __iomem *ring_base;
	unsigned long flags;
	u32 hw_pending, to_pop, popped = 0U;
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
	idm = priv->nppt_base + ZNPB_IDM_BASE;
	ring_base = (__be32 __iomem *)(priv->idm_mem + ring_offs[band_idx]);

	spin_lock_irqsave(&st->free_ring_lock, flags);
	hw_pending = readl(idm + cnt_regs[band_idx]) & 0xffffU;
	to_pop = min_t(u32, hw_pending, budget);
	cons = st->vports[band_idx].free_ring_cons;

	while (popped < to_pop) {
		u32 pa = be32_to_cpu((__force __be32)__raw_readl(&ring_base[cons]));

		if (!pa)
			break;
		__raw_writel(0U, &ring_base[cons]);
		out_pas[popped++] = pa;
		cons = (cons + 1U) & ZV2_IDM_FREE_RING_MASK;
	}
	st->vports[band_idx].free_ring_cons = cons;
	if (popped > 0U) {
		wmb();
		if (band_idx == 0U)
			writel(popped & 0xffffU, idm + ZV2_IDM_FREE23_ACK_REG);
		else if (band_idx == 1U)
			writel((popped & 0xffffU) << 16,
			       idm + ZV2_IDM_FREE23_ACK_REG);
		else
			writel(popped & 0xffffU, idm + ZV2_IDM_FREE4_ACK_REG);
	}
	spin_unlock_irqrestore(&st->free_ring_lock, flags);
	return (int)popped;
}
EXPORT_SYMBOL_GPL(nnp_wifi_tm_free_ring_poll);

static const struct nnp_wifi_accel_ops zv2_wifi_accel_ops_table = {
	.register_vport    = nnp_wifi_register_vport,
	.sta_upsert        = nnp_wifi_sta_upsert,
	.sta_mlo_update    = nnp_wifi_sta_mlo_update,
	.tx_ba_set         = nnp_wifi_tx_ba_set,
	.rx_ba_cmd         = nnp_wifi_rx_ba_cmd,
	.tm_free_ring_poll = nnp_wifi_tm_free_ring_poll,
};

const struct nnp_wifi_accel_ops *nnp_wifi_accel_get_ops(bool *out_is_zx279132)
{
	struct znpb_v2_kmod_priv *vpriv;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->wifi_accel) {
		mutex_unlock(&g_wifi_bind_lock);
		return NULL;
	}
	if (out_is_zx279132)
		*out_is_zx279132 = vpriv->base.is_zx279132;
	mutex_unlock(&g_wifi_bind_lock);
	return &zv2_wifi_accel_ops_table;
}
EXPORT_SYMBOL_GPL(nnp_wifi_accel_get_ops);

/* =========================================================================
 * Companion NPPT / IDM / `NPPT+0x18000` Reorder Hardware Bridge
 * ========================================================================= */

int nnp_wifi_hw_datapath_config(const struct nnp_wifi_hw_cfg *cfg, bool enable)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
	struct znpb_priv *priv;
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
	idm = priv->nppt_base + ZNPB_IDM_BASE;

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

		/* `ZX279133` NPPT global WOE descriptor mode (`HAL-18`) */
		if (!priv->is_zx279132) {
			u32 ext_m = readl(priv->nppt_base +
					  ZV2_NPPT_GLB_EXTEND_MODE_REG);
			u32 dsc_m = readl(priv->nppt_base +
					  ZV2_NPPT_GLB_WOE_DESC_MODE_REG);

			writel(ext_m | BIT(0),
			       priv->nppt_base + ZV2_NPPT_GLB_EXTEND_MODE_REG);
			writel((dsc_m & ~0x7U) | (cfg->desc_mode & 0x1U),
			       priv->nppt_base + ZV2_NPPT_GLB_WOE_DESC_MODE_REG);
		}

		/* Program `IDM + 0x0440..0x04c4` WOE Backpressure rings (`ZX279133`-only!) */
		if (!priv->is_zx279132) {
			writel((u32)(cfg->tx_buf_max_len ?
				     cfg->tx_buf_max_len : 2048U),
			       idm + ZV2_IDM_WOE_BP_FILL_MAX_LEN);
			for (b = 0U; b < cfg->num_bands; ++b) {
				u32 depth = cfg->tx_buf_ring_depth[b];

				if (!cfg->tx_buf_ring_phys[b] || !depth)
					continue;
				writel(cfg->tx_buf_ring_phys[b],
				       idm + ZV2_IDM_WOE_BP_BASE(b));
				writel((u32)(cfg->tx_buf_max_len ?
					     cfg->tx_buf_max_len : 2048U),
				       idm + ZV2_IDM_WOE_BP_MAX_LEN(b));
				writel((depth & 0x7ffU) << 21,
				       idm + ZV2_IDM_WOE_BP_DEPTH(b));
			}
		}

		/*
		 * Program `NPPT + 0x18000` RX BA Reorder Engine (`HAL-11`):
		 *   1. `RAM_INIT (0x18008) = 0xff` -> poll `RAM_DONE (0x1800c) == 0xff`
		 *   2. Program all 32 BAID DDR slots via `IND_CMD (0x18010)` `table_sel=4`
		 *   3. Program aging & miss timers (`0x18044..0x1805c`)
		 *   4. RMW `EN_REG (0x18004)` strictly preserving `0x3e` ECO bits!
		 */
		agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_REORDER);
		if (cfg->rx_offload_en && cfg->reorder_ddr_phys) {
			u32 ram_done = 0U, i;
			u32 def_stride = priv->is_zx279132 ? 0x5a800U : 0x5b000U;
			u32 def_tu = priv->is_zx279132 ? 0x400U : 30U;
			u32 stride = cfg->reorder_ba_stride ?
				     cfg->reorder_ba_stride : def_stride;
			u32 nb = cfg->reorder_num_baids ?
				 min_t(u32, cfg->reorder_num_baids, 32U) : 32U;

			/* Disable Reorder EN (preserving 0x3e ECO bits) before SRAM init */
			en_reg = readl(priv->nppt_base + ZV2_REORDER_EN_REG) &
				 ZV2_REORDER_EN_ECO_MASK;
			writel(en_reg, priv->nppt_base + ZV2_REORDER_EN_REG);

			writel(0xffU, priv->nppt_base + ZV2_REORDER_RAM_INIT_REG);
			(void)readl_poll_timeout_atomic(
				priv->nppt_base + ZV2_REORDER_RAM_DONE_REG,
				ram_done, (ram_done & 0xffU) == 0xffU,
				1, 20000);
			for (i = 0U; i < nb; ++i) {
				(void)zv2_reorder_write_baid_ddr_locked(
					priv, (u8)i,
					cfg->reorder_ddr_phys + i * stride);
			}
			st->max_hw_baids = (u8)nb;
			writel(10U, priv->nppt_base + ZV2_REORDER_LPKT_MISS_REG);
			writel(100U, priv->nppt_base + ZV2_REORDER_FLUSH_ONE_REG);
			writel(250U, priv->nppt_base + ZV2_REORDER_FLUSH_ALL_REG);
			writel(500U, priv->nppt_base + ZV2_REORDER_FPKT_MISS_REG);
			writel(0U, priv->nppt_base + ZV2_REORDER_AMSDU_MISS_EN0_REG);
			writel(0U, priv->nppt_base + ZV2_REORDER_AMSDU_MISS_EN1_REG);
			writel(cfg->tu_aging_single ? cfg->tu_aging_single : def_tu,
			       priv->nppt_base + ZV2_REORDER_TU_TIME_REG);
			en_reg = (readl(priv->nppt_base + ZV2_REORDER_EN_REG) &
				  ZV2_REORDER_EN_ECO_MASK) |
				 ZV2_REORDER_EN_ECO_MASK | ZV2_REORDER_EN_BIT;
			writel(en_reg, priv->nppt_base + ZV2_REORDER_EN_REG);
		}
		znpb_pps_agclk_put(priv, agclk);
		mutex_unlock(&priv->np_ind_lock);
		zv2_wifi_enable_sdt0_features_locked(vpriv);
	} else {
		agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_REORDER);
		en_reg = (readl(priv->nppt_base + ZV2_REORDER_EN_REG) &
			  ~ZV2_REORDER_EN_BIT) | ZV2_REORDER_EN_ECO_MASK;
		writel(en_reg, priv->nppt_base + ZV2_REORDER_EN_REG);
		znpb_pps_agclk_put(priv, agclk);
		memset(st->vports, 0, sizeof(st->vports));
		memset(st->vaps, 0, sizeof(st->vaps));
		st->hw_datapath_active = false;
		mutex_unlock(&priv->np_ind_lock);
	}
	mutex_unlock(&priv->datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_datapath_config);

int nnp_wifi_hw_bp_reset_band(u8 band_idx, u16 rptr_target, u32 refill_count)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct znpb_priv *priv;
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
	idm = priv->nppt_base + ZNPB_IDM_BASE;

	mutex_lock(&priv->np_ind_lock);
	/* Catch #2: Assert `BP_SER`, synchronize `RPTR_RST BIT(16)|target`, release `BP_SER` */
	writel(readl(idm + ZV2_IDM_WOE_BP_SER) | BIT(band_idx),
	       idm + ZV2_IDM_WOE_BP_SER);
	writel(BIT(16) | ((u32)rptr_target & 0xffffU),
	       idm + ZV2_IDM_WOE_BP_RPTR_RST(band_idx));
	udelay(2);
	writel(0U, idm + ZV2_IDM_WOE_BP_RPTR_RST(band_idx));
	writel(readl(idm + ZV2_IDM_WOE_BP_SER) & ~BIT(band_idx),
	       idm + ZV2_IDM_WOE_BP_SER);
	if (refill_count > 0U)
		writel(refill_count & 0xffffU,
		       idm + ZV2_IDM_WOE_BP_WR_PTR(band_idx));
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_bp_reset_band);

int nnp_wifi_hw_bp_push_doorbell(u8 band_idx, u32 pushed_count)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct znpb_priv *priv;

	if (band_idx >= NNP_WIFI_MAX_BANDS)
		return -EINVAL;
	if (pushed_count == 0U)
		return 0;

	vpriv = READ_ONCE(g_active_vpriv);
	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	priv = &vpriv->base;
	if (priv->is_zx279132)
		return -EOPNOTSUPP;
	if (!priv->hw_ready)
		return -ERANGE;

	writel(pushed_count & 0xffffU,
	       priv->nppt_base + ZNPB_IDM_BASE + ZV2_IDM_WOE_BP_WR_PTR(band_idx));
	return 0;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_bp_push_doorbell);

int nnp_wifi_hw_reorder_flush_all(void)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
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
		struct zv2_wifi_ba_slot *bs = &st->ba_slots[i];

		if (!bs->in_use)
			continue;
		for (j = 0U; j < bs->num_links; ++j) {
			u16 lw = bs->link_wcids12[j];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID) {
				st->sdt18_shadow[lw][bs->tid3] = 0U;
				(void)zv2_wifi_write_sdt18_row_locked(vpriv, lw);
			}
		}
		mutex_lock(&vpriv->base.np_ind_lock);
		(void)zv2_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)i, ZV2_REORDER_CMD_FLUSH,
			0U, 0U, 0U);
		(void)zv2_reorder_exec_ba_cmd_locked(
			&vpriv->base, (u8)i, ZV2_REORDER_CMD_DELETE,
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
	struct znpb_v2_kmod_priv *vpriv;
	u32 agclk, val = 0U;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (vpriv && vpriv->base.nppt_base && vpriv->base.pps_base) {
		mutex_lock(&vpriv->base.np_ind_lock);
		agclk = znpb_pps_agclk_get(&vpriv->base,
					   ZNPB_PPS_AGCLK_PPU_REORDER);
		val = readl(vpriv->base.nppt_base + ZV2_REORDER_EN_REG);
		znpb_pps_agclk_put(&vpriv->base, agclk);
		mutex_unlock(&vpriv->base.np_ind_lock);
	}
	mutex_unlock(&g_wifi_bind_lock);
	return val;
}
EXPORT_SYMBOL_GPL(nnp_wifi_hw_reorder_read_en_reg);

int nnp_wifi_dump_ba_table(struct nnp_wifi_ba_dump_entry *out, u32 max_entries,
			   u32 *out_en_reg, u32 *out_tu_reg, u32 *out_sta_bmap)
{
	struct znpb_v2_kmod_priv *vpriv;
	struct zv2_wifi_accel_state *st;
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
		const struct zv2_wifi_ba_slot *bs = &st->ba_slots[i];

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
		agclk = znpb_pps_agclk_get(&vpriv->base,
					   ZNPB_PPS_AGCLK_PPU_REORDER);
		if (out_en_reg)
			*out_en_reg = readl(vpriv->base.nppt_base +
					    ZV2_REORDER_EN_REG);
		if (out_tu_reg)
			*out_tu_reg = readl(vpriv->base.nppt_base +
					    ZV2_REORDER_TU_TIME_REG);
		if (out_sta_bmap)
			*out_sta_bmap = readl(vpriv->base.nppt_base +
					      ZV2_REORDER_STA_31_0_REG);
		znpb_pps_agclk_put(&vpriv->base, agclk);
		mutex_unlock(&vpriv->base.np_ind_lock);
	}
	mutex_unlock(&vpriv->base.datapath_lock);
	mutex_unlock(&g_wifi_bind_lock);
	return (int)cnt;
}
EXPORT_SYMBOL_GPL(nnp_wifi_dump_ba_table);

/* =========================================================================
 * Internal `znpb_v2_kmod.c` & `znpb_v2_flow_offload.c` Hooks
 * ========================================================================= */

bool zv2_wifi_vport_rx_offload_enabled(const struct znpb_v2_kmod_priv *vpriv,
				       u8 band_idx, u8 *out_hw_port)
{
	const struct zv2_wifi_accel_state *st;

	if (!vpriv || !vpriv->wifi_accel || band_idx >= NNP_WIFI_MAX_BANDS)
		return false;
	st = vpriv->wifi_accel;
	if (!st->vports[band_idx].registered)
		return false;
	if (out_hw_port)
		*out_hw_port = st->vports[band_idx].hw_port;
	return st->vports[band_idx].rx_offload_en != 0U;
}

bool zv2_wifi_resolve_netdev_vport(const struct znpb_v2_kmod_priv *vpriv,
				   const struct net_device *dev,
				   u8 *out_band_idx, u8 *out_hw_port,
				   bool *out_rx_offload_en)
{
	const struct zv2_wifi_accel_state *st;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel || !dev || dev->ifindex <= 0)
		return false;
	st = vpriv->wifi_accel;
	for (i = 0U; i < ZV2_WIFI_MAX_VAPS; ++i) {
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
	struct znpb_v2_kmod_priv *vpriv;
	u8 hw_port = 0U;
	int ret;

	if (!netdev || !type_data)
		return -EINVAL;
	ret = nnp_wifi_register_vport(band_idx, chip_gen, netdev,
				      rx_offload_en, &hw_port);
	if (ret)
		return ret;

	mutex_lock(&g_wifi_bind_lock);
	vpriv = g_active_vpriv;
	if (!vpriv || !vpriv->v2_ft) {
		mutex_unlock(&g_wifi_bind_lock);
		return -EOPNOTSUPP;
	}
	ret = zv2_wifi_ft_setup_tc(vpriv, netdev, tc_type, type_data);
	mutex_unlock(&g_wifi_bind_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(nnp_wifi_flow_setup_tc);

/* Caller holds `vpriv->base.datapath_lock` */
int zv2_wifi_lookup_peer_mlo_ext(const struct znpb_v2_kmod_priv *vpriv,
				 const u8 dmac[6], u16 fallback_wcid12,
				 u8 fallback_band, u8 fallback_bss,
				 u8 *out_pri_vport6, u16 *out_pri_wcid12,
				 u8 *out_pri_bss6, u8 *out_ba_mask8,
				 u32 *out_mlo_ext32)
{
	const struct zv2_wifi_accel_state *st;
	const struct zv2_wifi_peer_entry *pe = NULL;
	u8 band = (fallback_band < NNP_WIFI_MAX_BANDS) ? fallback_band : 0U;
	u8 chip_gen = NNP_WOE_CHIP_CONNAC2;
	unsigned int i;

	if (!vpriv || !vpriv->wifi_accel)
		return -ENODEV;
	st = vpriv->wifi_accel;
	if (st->vports[band].registered)
		chip_gen = st->vports[band].chip_gen;

	if (dmac && is_valid_ether_addr(dmac)) {
		for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i) {
			if (!st->peers[i].occupied)
				continue;
			if (ether_addr_equal(st->peers[i].mld_mac, dmac) ||
			    ether_addr_equal(st->peers[i].sta_mac, dmac)) {
				pe = &st->peers[i];
				break;
			}
		}
	}
	if (!pe && fallback_wcid12 < NNP_WIFI_MAX_WCID) {
		u16 idx = st->wcid_to_peer[fallback_wcid12];

		if (idx < ZV2_WIFI_MAX_PEERS && st->peers[idx].occupied)
			pe = &st->peers[idx];
	}

	if (pe) {
		if (!pe->authorized)
			return -EACCES;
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
void zv2_wifi_accel_on_fw_reload(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_wifi_accel_state *st;
	unsigned int i, j;

	if (!vpriv || !vpriv->wifi_accel || !vpriv->v2_drv ||
	    !vpriv->v2_drv->fw_loaded || vpriv->v2_drv->is_probe_mode)
		return;
	st = vpriv->wifi_accel;

	zv2_wifi_enable_sdt0_features_locked(vpriv);

	for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i) {
		struct zv2_wifi_peer_entry *pe = &st->peers[i];

		if (!pe->occupied)
			continue;
		pe->sdt12_installed = 0U;
		(void)zv2_wifi_upsert_sdt12_peer_locked(vpriv, pe);
		(void)zv2_wifi_write_sdt17_row_locked(vpriv, pe->pri_wcid12, pe,
						      pe->pri_band2);
		for (j = 0U; j < NNP_WIFI_MAX_MLO_LINKS; ++j) {
			u16 lw = pe->link_wcids12[j];

			if ((pe->valid_links_mask & BIT(j)) &&
			    lw > 0U && lw < NNP_WIFI_MAX_WCID &&
			    lw != pe->pri_wcid12)
				(void)zv2_wifi_write_sdt17_row_locked(
					vpriv, lw, pe, (u8)j);
		}
	}

	for (i = 0U; i < NNP_WIFI_MAX_HW_BAIDS; ++i) {
		const struct zv2_wifi_ba_slot *bs = &st->ba_slots[i];

		if (!bs->in_use)
			continue;
		for (j = 0U; j < bs->num_links; ++j) {
			u16 lw = bs->link_wcids12[j];

			if (lw > 0U && lw < NNP_WIFI_MAX_WCID)
				(void)zv2_wifi_write_sdt18_row_locked(vpriv, lw);
		}
	}
}

int zv2_wifi_accel_init(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_wifi_accel_state *st;
	unsigned int i;

	if (!vpriv)
		return -EINVAL;
	st = vzalloc(sizeof(*st));
	if (!st)
		return -ENOMEM;

	spin_lock_init(&st->free_ring_lock);
	for (i = 0U; i < NNP_WIFI_MAX_WCID; ++i)
		st->wcid_to_peer[i] = ZV2_WIFI_PEER_NONE;

	vpriv->wifi_accel = st;
	mutex_lock(&g_wifi_bind_lock);
	WRITE_ONCE(g_active_vpriv, vpriv);
	mutex_unlock(&g_wifi_bind_lock);
	return 0;
}

static int zv2_wifi_fallback_vap_ifindex_rcu(const struct zv2_wifi_accel_state *st)
{
	unsigned int i;
	int ifidx = READ_ONCE(st->vports[0].ifindex);

	if (ifidx > 0)
		return ifidx;
	for (i = 0U; i < ZV2_WIFI_MAX_VAPS; ++i) {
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
zv2_wifi_ndev_for_vport_rcu(const struct znpb_v2_kmod_priv *vpriv, u8 hw_port)
{
	const struct zv2_wifi_accel_state *st;
	u8 band_idx;
	int ifidx;

	if (!vpriv || !vpriv->wifi_accel)
		return NULL;
	if (hw_port >= NNP_WIFI_VPORT_BAND0 &&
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
		ifidx = zv2_wifi_fallback_vap_ifindex_rcu(st);
	return (ifidx > 0) ? dev_get_by_index_rcu(&init_net, ifidx) : NULL;
}

/*
 * Resolve Wi-Fi AP `net_device *` for `CPU Q4` ADDBA warm-up punts
 * (`idm_meta3 = 0x574f0000 | (tid3 << 12) | wcid12`).
 * Caller holds RCU read lock.
 */
struct net_device *
zv2_wifi_ndev_for_tx_warmup_rcu(const struct znpb_v2_kmod_priv *vpriv,
				u32 idm_meta3)
{
	const struct zv2_wifi_accel_state *st;
	u16 wcid12, peer_idx;
	u8 band_idx = 0U;
	int ifidx;

	if (!vpriv || !vpriv->wifi_accel || (idm_meta3 >> 16) != 0x574fU)
		return NULL;
	st = vpriv->wifi_accel;
	wcid12 = (u16)(idm_meta3 & 0x0fffU);
	if (wcid12 == 0U || wcid12 >= NNP_WIFI_MAX_WCID)
		return NULL;
	peer_idx = READ_ONCE(st->wcid_to_peer[wcid12]);
	if (peer_idx < ZV2_WIFI_MAX_PEERS &&
	    READ_ONCE(st->peers[peer_idx].occupied))
		band_idx = READ_ONCE(st->peers[peer_idx].pri_band2);
	if (band_idx >= NNP_WIFI_MAX_BANDS ||
	    !READ_ONCE(st->vports[band_idx].registered))
		return NULL;
	ifidx = READ_ONCE(st->vports[band_idx].ifindex);
	if (ifidx <= 0)
		ifidx = zv2_wifi_fallback_vap_ifindex_rcu(st);
	return (ifidx > 0) ? dev_get_by_index_rcu(&init_net, ifidx) : NULL;
}

void zv2_wifi_accel_exit(struct znpb_v2_kmod_priv *vpriv)
{
	struct zv2_wifi_accel_state *st;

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

bool zv2_wifi_rx_punt_active(const struct znpb_v2_kmod_priv *vpriv)
{
	if (!vpriv || !vpriv->wifi_accel)
		return false;
	return rcu_access_pointer(g_wifi_rx_punt_cb) != NULL;
}

bool zv2_wifi_132_rx_pass2_active(const struct znpb_v2_kmod_priv *vpriv)
{
	if (!vpriv || !vpriv->wifi_accel)
		return false;
	return READ_ONCE(vpriv->wifi_accel->rx_132_pass2_active);
}

void zv2_wifi_set_132_rx_pass2_active(struct znpb_v2_kmod_priv *vpriv,
				      bool active)
{
	if (vpriv && vpriv->wifi_accel)
		WRITE_ONCE(vpriv->wifi_accel->rx_132_pass2_active, active);
}

u8 zv2_wifi_132_rx_vport_for_band(const struct znpb_v2_kmod_priv *vpriv,
				  u8 band_idx)
{
	(void)vpriv;
	return (u8)(NNP_WIFI_132_RX_VPORT_BASE + (band_idx & 1U));
}

int zv2_wifi_rx_punt_deliver(struct znpb_v2_kmod_priv *vpriv, u8 hw_port,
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

void zv2_wifi_dbg_record_rx(struct znpb_v2_kmod_priv *vpriv, u8 q, u32 w1,
			    u32 m3, const void *pkt, u16 len)
{
	struct zv2_wifi_accel_state *st;
	u8 rp = (u8)((w1 >> 16) & 0x3fU);

	if (!vpriv || !vpriv->wifi_accel)
		return;
	st = vpriv->wifi_accel;
	st->rx_port_cnt[rp]++;
	if (rp == 0U || rp > 6U || q == 11U) {
		st->last_nl_q = q;
		st->last_nl_w1 = w1;
		st->last_nl_m3 = m3;
		if (pkt && len >= 16U) {
			const u8 *p = pkt;

			st->last_nl_dw[0] = get_unaligned_le32(&p[0]);
			st->last_nl_dw[1] = get_unaligned_le32(&p[4]);
			st->last_nl_dw[2] = get_unaligned_le32(&p[8]);
			st->last_nl_dw[3] = get_unaligned_le32(&p[12]);
		}
	}
}

void zv2_wifi_dbg_dump(const struct znpb_v2_kmod_priv *vpriv, struct seq_file *m)
{
	const struct zv2_wifi_accel_state *st;
	unsigned int i, active_peers = 0U, active_vports = 0U;

	if (!vpriv || !vpriv->wifi_accel || !m)
		return;
	st = vpriv->wifi_accel;
	for (i = 0U; i < NNP_WIFI_MAX_BANDS; ++i)
		if (st->vports[i].registered)
			active_vports++;
	for (i = 0U; i < ZV2_WIFI_MAX_PEERS; ++i)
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
		if (st->rx_port_cnt[i])
			seq_printf(m, " p%u=%llu", i, st->rx_port_cnt[i]);
	}
	seq_printf(m, "\n  last_nonlan: q=%u w1=0x%08x m3=0x%08x dw=%08x %08x %08x %08x\n",
		   st->last_nl_q, st->last_nl_w1, st->last_nl_m3,
		   st->last_nl_dw[0], st->last_nl_dw[1],
		   st->last_nl_dw[2], st->last_nl_dw[3]);
	for (i = 0U; i < NNP_WIFI_MAX_BANDS; ++i) {
		if (!st->vports[i].registered)
			continue;
		seq_printf(m,
			   "  band[%u]: hw_port=%u chip_gen=%u rx_offload=%u ifindex=%d free_cons=%u\n",
			   i, st->vports[i].hw_port, st->vports[i].chip_gen,
			   st->vports[i].rx_offload_en, st->vports[i].ifindex,
			   st->vports[i].free_ring_cons);
	}
}
