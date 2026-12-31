// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_pon_hw.c — Native NPU (`nnp.ko`) Integrated ZX279133 / ZX279132
 * `pon0` (`hw_port=6`) Subdriver, 6-Mode SerDes & XGMAC/GPON/EPON MAC Engine,
 * O1-O5 PLOAM & Dual-MSK Auto-Lock, T-CONT/DGEM/UGEM/UOPC Provisioning,
 * Pre-Runt 48B OMCI / EPON OAM Ingest, 3-Mode VLAN Fixup & AXI-Safe Quiesce.
 */
#include <linux/clk/zx279133-pll.h>
#include <linux/delay.h>
#include <linux/hex.h>
#include <linux/if_bridge.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/random.h>

#include "nnp_pon_hw.h"

static const char *nnp_pon_mode_name(u8 mode);

bool nnp_pon_serdes_hw_ready(const struct nnp_pon_ctx *pon)
{
	return pon && pon->serdes_base && pon->topcrm_base &&
	       (readl(pon->topcrm_base + 0x44U) & BIT(0)) &&
	       (readl(pon->topcrm_base + 0x70U) & GENMASK(1, 0)) == GENMASK(1, 0);
}

bool nnp_pon_los_detected(struct nnp_pon_ctx *pon)
{
	if (!pon)
		return true;
	if (nnp_pon_serdes_hw_ready(pon))
		return !!(readl(pon->serdes_base + 0xe4U) & BIT(0));
	if (pon->opsd_gpio)
		return gpiod_get_value(pon->opsd_gpio) <= 0;
	return false;
}

void nnp_pon_sync_carrier(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	bool ready;

	if (!pon || !pon->ndev)
		return;
	spin_lock_irqsave(&pon->lock, flags);
	ready = pon->data_tx_enabled &&
		pon->active_data_meta4 != NNP_PON_TX_IDLE_META4 &&
		pon->onu_state == 5U &&
		(!nnp_pon_mode_is_epon(pon->pon_mode) || pon->service_ready);
	spin_unlock_irqrestore(&pon->lock, flags);

	if (netif_running(pon->ndev) && ready)
		netif_carrier_on(pon->ndev);
	else
		netif_carrier_off(pon->ndev);
	nnp_zx279132_sync_xmac1_up_mux(
		((struct nnp_netdev_priv *)netdev_priv(pon->ndev))->core);
}

void nnp_pon_read_ugem_tx_cnt(struct nnp_pon_ctx *pon, u32 *out_pkts)
{
	if (!out_pkts)
		return;
	if (!pon || !pon->pon_base || !pon->mac_initialized) {
		*out_pkts = 0U;
		return;
	}
	if (pon->pon_mode == NNP_PON_MODE_GPON) {
		*out_pkts = readl(pon->pon_base + 0x9c0a4U);
	} else {
		u16 omcc = pon->onu_id < 0x3feU ? pon->onu_id : pon->omcc_gem_id;

		if (omcc < 0x3feU &&
		    (readl(pon->pon_base + 0x5a25cU) & 0xffffU) != omcc)
			writel(omcc, pon->pon_base + 0x5a25cU);
		*out_pkts = readl(pon->pon_base + 0x5a488U);
	}
}

static void nnp_pon_hw_write_tcont(struct nnp_pon_ctx *pon,
				    u8 tcont_idx, u16 alloc_id, bool enable)
{
	u32 off, entry, val;

	if (!pon || !pon->pon_base || tcont_idx > NNP_PON_MAX_UOPC_DATA_TCONTS)
		return;

	if (pon->pon_mode == NNP_PON_MODE_GPON) {
		u32 bw_off = 0x94180U + 4U * (tcont_idx / 5U);
		u32 bw_shift = (tcont_idx % 5U) * 6U;
		u32 slot_tc = (enable || tcont_idx == 0U) ?
			      (tcont_idx & 0x3fU) : 0x28U;
		u32 bw_val = readl(pon->pon_base + bw_off);

		bw_val = (bw_val & ~(0x3fU << bw_shift)) | (slot_tc << bw_shift);
		writel(bw_val, pon->pon_base + bw_off);

		entry = (alloc_id & 0x0fffU) | (enable ? BIT(12) : 0U);
		if (tcont_idx == 0U) {
			writel(entry, pon->pon_base + 0x9407cU);
			return;
		}
		off = 0x94080U + 4U * ((tcont_idx - 1U) >> 1);
		val = readl(pon->pon_base + off);
		if (tcont_idx & 1U)
			val = (val & 0xffff0000U) | entry;
		else
			val = (val & 0x0000ffffU) | (entry << 16);
		writel(val, pon->pon_base + off);
		return;
	}
	if (!nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	off = 0x5943cU + 4U * (((u32)tcont_idx + 1U) >> 1);
	entry = (alloc_id & 0x3fffU) | (enable ? BIT(14) : 0U);
	val = readl(pon->pon_base + off);
	if (tcont_idx == 0U || (((tcont_idx + 1U) & 1U) == 0U))
		val = (val & 0xffff0000U) | entry;
	else
		val = (val & 0x0000ffffU) | (entry << 16);
	writel(val, pon->pon_base + off);
}

static void nnp_pon_hw_write_dgem(struct nnp_pon_ctx *pon,
				   u16 gem_port, u32 attr)
{
	u32 cur, next;
	int i;

	if (!pon || !pon->pon_base)
		return;
	if (pon->pon_mode == NNP_PON_MODE_GPON) {
		if (gem_port >= 4096U)
			return;
		cur = readl(pon->pon_base + 0x8c000U + 4U * gem_port);
		next = attr ?
		       (((cur & BIT(1)) |
			 (test_bit(gem_port, pon->gpon_aes_ports) ? BIT(1) : 0U)) |
			BIT(0)) : 0U;
		writel(next, pon->pon_base + 0x8c000U + 4U * gem_port);
		return;
	}
	if (!nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	writel((gem_port & 0xffffU) | BIT(27), pon->pon_base + 0x58814U);
	for (i = 0; i < 100; ++i) {
		if (readl(pon->pon_base + 0x58818U))
			break;
		udelay(10);
	}
	cur = readl(pon->pon_base + 0x5881cU);
	next = attr ? ((cur & ~0x3U) | (attr & 0x3U)) : (cur & ~0x3U);
	writel(gem_port & 0xffffU, pon->pon_base + 0x58814U);
	writel(next, pon->pon_base + 0x5881cU);
	for (i = 0; i < 100; ++i) {
		if (readl(pon->pon_base + 0x58818U))
			break;
		udelay(10);
	}
}

static void nnp_pon_hw_write_ugem(struct nnp_pon_ctx *pon,
				   u16 gem_port, bool aes_en)
{
	int i;

	if (!pon || !pon->pon_base)
		return;
	if (pon->pon_mode == NNP_PON_MODE_GPON) {
		u32 cur;

		if (gem_port >= 4096U)
			return;
		cur = readl(pon->pon_base + 0x8c000U + 4U * gem_port);
		if (cur & BIT(0))
			writel((cur & ~BIT(1)) | (aes_en ? BIT(1) : 0U),
			       pon->pon_base + 0x8c000U + 4U * gem_port);
		return;
	}
	if (!nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	writel(gem_port & 0xffffU, pon->pon_base + 0x5a014U);
	writel(aes_en ? 1U : 0U, pon->pon_base + 0x5a01cU);
	for (i = 0; i < 100; ++i) {
		if (readl(pon->pon_base + 0x5a018U))
			break;
		udelay(10);
	}
}

static void nnp_pon_hw_write_uc_and_ugem_key(struct nnp_pon_ctx *pon,
					      u8 key_idx, const u8 key16[16])
{
	static const u32 ugem_offs[4] = {
		0x5a0acU, 0x5a0a8U, 0x5a0a4U, 0x5a0a0U
	};
	unsigned int i;
	u32 ctrl = 0U;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	(void)readl_poll_timeout_atomic(pon->pon_base + 0x58c60U, ctrl,
					!(ctrl & BIT(29)), 2, 200);
	for (i = 0; i < 4U; ++i)
		writel(get_unaligned_be32(&key16[4U * i]),
		       pon->pon_base + 0x58c50U + 4U * i);
	ctrl = (ctrl & ~GENMASK(31, 30)) |
	       (((u32)(key_idx & 0x3U)) << 30) | BIT(29);
	writel(ctrl, pon->pon_base + 0x58c60U);
	(void)readl_poll_timeout_atomic(pon->pon_base + 0x58c60U, ctrl,
					!(ctrl & (BIT(29) | BIT(0))), 2, 200);

	ctrl = readl(pon->pon_base + 0x5a040U) & ~BIT(2);
	writel(ctrl, pon->pon_base + 0x5a040U);
	for (i = 0; i < 4U; ++i)
		writel(get_unaligned_be32(&key16[4U * i]),
		       pon->pon_base + ugem_offs[i]);
	ctrl = (ctrl & ~0x3U) | BIT(2) | (key_idx & 0x3U);
	writel(ctrl, pon->pon_base + 0x5a040U);
}

static void nnp_pon_hw_send_ploam48(struct nnp_pon_ctx *pon,
				     const u8 msg48[48])
{
	unsigned int i;
	u32 busy = 0U;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	if (readl_poll_timeout_atomic(pon->pon_base + 0x59908U, busy,
				      !(busy & BIT(0)), 2, 200))
		return;
	for (i = 0; i < 12U; ++i)
		writel(get_unaligned_be32(&msg48[4U * i]),
		       pon->pon_base + 0x59b08U + 4U * i);
	writel(1U, pon->pon_base + 0x59908U);
	pon->ploam_tx_cnt++;
}

int nnp_pon_provision_tcont(struct nnp_pon_ctx *pon, u8 tcont_idx,
			     u16 alloc_id, bool enable)
{
	unsigned long flags;

	if (!pon || tcont_idx > NNP_PON_MAX_UOPC_DATA_TCONTS)
		return -EINVAL;
	if (enable && tcont_idx > 0U && alloc_id < 256U)
		return -EINVAL;

	nnp_pon_hw_write_tcont(pon, tcont_idx, alloc_id, enable);

	spin_lock_irqsave(&pon->lock, flags);
	pon->tconts[tcont_idx].valid = enable;
	pon->tconts[tcont_idx].alloc_id = enable ? alloc_id : 0U;
	if (tcont_idx >= 1U && tcont_idx <= NNP_PON_MAX_UOPC_DATA_TCONTS)
		pon->ploam_fsm.data_alloc_ids[tcont_idx - 1U] =
			enable ? alloc_id : 0U;
	if (enable && tcont_idx > 0U && pon->default_tcont == 0U)
		pon->default_tcont = tcont_idx;
	spin_unlock_irqrestore(&pon->lock, flags);
	return 0;
}

int nnp_pon_provision_gem(struct nnp_pon_ctx *pon, u16 gem_id,
			   u8 tcont_idx, u8 prio_qid,
			   bool ds_en, bool us_en, bool aes_en)
{
	unsigned long flags;
	u32 meta4 = NNP_PON_TX_IDLE_META4;
	unsigned int slot, free_slot = NNP_PON_MAX_GEMS;

	if (!pon || tcont_idx > NNP_PON_MAX_UOPC_DATA_TCONTS || prio_qid > 7U)
		return -EINVAL;
	if (pon->pon_mode == NNP_PON_MODE_GPON && gem_id >= 4096U)
		return -EINVAL;

	/*
	 * XGMAC DGEM CAM (`0x5881c`): BIT(1)=valid/enable, BIT(0)=multicast.
	 * Unicast GEM writes `2U`, multicast-only GEM writes `3U`, disable `0U`.
	 * UGEM AES (`0x5a01c`) is gated by active XGMAC key bit (`0x5a040 BIT(2)`).
	 */
	nnp_pon_hw_write_dgem(pon, gem_id,
			       ds_en ? (us_en ? 2U : 3U) : 0U);
	if (us_en) {
		bool eff_aes = aes_en;

		if (nnp_pon_mode_is_xgmac(pon->pon_mode) && pon->pon_base)
			eff_aes = aes_en &&
				  !!(readl(pon->pon_base + 0x5a040U) & BIT(2));
		else if (pon->pon_mode == NNP_PON_MODE_GPON)
			eff_aes = aes_en && (pon->ploam_fsm.keys_derived != 0U);
		nnp_pon_hw_write_ugem(pon, gem_id, eff_aes);
	} else if (ds_en && pon->pon_mode == NNP_PON_MODE_GPON) {
		nnp_pon_hw_write_ugem(pon, gem_id, false);
	}

	spin_lock_irqsave(&pon->lock, flags);
	for (slot = 0; slot < NNP_PON_MAX_GEMS; ++slot) {
		if (pon->gems[slot].valid &&
		    pon->gems[slot].gem_port_id == gem_id) {
			free_slot = slot;
			break;
		}
		if (free_slot == NNP_PON_MAX_GEMS && !pon->gems[slot].valid)
			free_slot = slot;
	}
	if (free_slot < NNP_PON_MAX_GEMS) {
		pon->gems[free_slot].valid = ds_en || us_en;
		pon->gems[free_slot].downstream_en = ds_en;
		pon->gems[free_slot].upstream_en = us_en;
		pon->gems[free_slot].encrypted = aes_en;
		pon->gems[free_slot].tcont_idx = tcont_idx;
		pon->gems[free_slot].prio_qid = prio_qid;
		pon->gems[free_slot].gem_port_id = gem_id;
	}
	if (us_en && tcont_idx > 0U && gem_id != pon->omcc_gem_id) {
		if (!nnp_pon_encode_itu_tx_meta4(tcont_idx, prio_qid, gem_id,
						 &meta4)) {
			pon->default_tcont = tcont_idx;
			pon->default_qid = prio_qid;
			pon->default_data_gem = gem_id;
			pon->active_data_meta4 = meta4;
			pon->data_tx_enabled = true;
		}
	}
	spin_unlock_irqrestore(&pon->lock, flags);

	nnp_pon_sync_carrier(pon);
	return 0;
}

void nnp_pon_clear_stale_data_hw(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	unsigned int slot;
	u8 tc;

	if (!pon)
		return;

	for (tc = 1U; tc <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++tc) {
		if (pon->tconts[tc].valid)
			nnp_pon_hw_write_tcont(pon, tc, 0U, false);
	}
	for (slot = 0U; slot < NNP_PON_MAX_GEMS; ++slot) {
		u16 gid = pon->gems[slot].gem_port_id;

		if (!pon->gems[slot].valid ||
		    gid == pon->omcc_gem_id || gid == pon->onu_id)
			continue;
		nnp_pon_hw_write_ugem(pon, gid, false);
		nnp_pon_hw_write_dgem(pon, gid, 0U);
	}

	spin_lock_irqsave(&pon->lock, flags);
	for (tc = 1U; tc <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++tc) {
		pon->tconts[tc].valid = false;
		pon->tconts[tc].alloc_id = 0U;
		pon->ploam_fsm.data_alloc_ids[tc - 1U] = 0U;
	}
	for (slot = 0U; slot < NNP_PON_MAX_GEMS; ++slot) {
		u16 gid = pon->gems[slot].gem_port_id;

		if (gid == pon->omcc_gem_id || gid == pon->onu_id)
			continue;
		memset(&pon->gems[slot], 0, sizeof(pon->gems[slot]));
	}
	pon->flow_count = 0U;
	pon->default_tcont = 0U;
	pon->default_data_gem = 0U;
	pon->data_tx_enabled = false;
	pon->untagged_bridge_pass = false;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	spin_unlock_irqrestore(&pon->lock, flags);

	spin_lock_bh(&pon->echo_lock);
	memset(pon->echo_ring, 0, sizeof(pon->echo_ring));
	memset(pon->echo_repl, 0, sizeof(pon->echo_repl));
	spin_unlock_bh(&pon->echo_lock);
}

static void nnp_pon_clk_enable(struct nnp_pon_ctx *pon)
{
	u32 val;
	bool changed = false;

	if (!pon || !pon->topcrm_base)
		return;

	if (pon->core && pon->core->is_zx279132) {
		/*
		 * Initialize TOPCRM 0x04[5:4] (cci_aclk) and 0x0c (pon_tm/pon_core/woe0/1)
		 * once during bring-up. Periodic PON polling must NOT clobber them
		 * afterwards, otherwise it overwrites zte-oc mux selections and races
		 * with 0x10e100a0 PLL parking/relock.
		 */
		if (!pon->topcrm_mux_inited) {
			if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x04U,
							0x30U, 0x30U, false))
				changed = true;
			if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x0cU,
							0x07700033U, 0x07700033U,
							false))
				changed = true;
			pon->topcrm_mux_inited = true;
		}
	} else {
		if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x0cU,
						0x00000077U, 0x00000077U, false))
			changed = true;
	}

	if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x44U,
					BIT(0), BIT(0), false))
		changed = true;
	if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x48U,
					0x1fd7U, 0x1fd7U, false))
		changed = true;
	if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x60U,
					BIT(9), BIT(9), false))
		changed = true;
	if (zx279133_topcrm_update_bits(pon->topcrm_base + 0x70U,
					BIT(0) | BIT(1), BIT(0) | BIT(1), false))
		changed = true;
	if (changed)
		udelay(20);

	/* Ungate all internal PON MAC sub-block clocks (0x17240000 bits 0..22) */
	if (pon->pon_base) {
		val = readl(pon->pon_base + 0x240000U);
		if ((val & 0x7fffffU) != 0x7fffffU) {
			writel(val | 0x7fffffU, pon->pon_base + 0x240000U);
			(void)readl(pon->pon_base + 0x240000U);
			udelay(10);
		}
	}
}

static bool nnp_pon_activation_allowed(const struct nnp_pon_ctx *pon)
{
	if (!pon)
		return false;
	return !pon->defer_tx_until_configured || pon->configured_by_uapi;
}

static bool nnp_pon_mode_uses_aux_bob(const struct nnp_pon_ctx *pon, u8 mode)
{
	if (!pon || !pon->has_aux_gpon_bob)
		return false;
	if (mode == NNP_PON_MODE_GPON)
		return true;
	return pon->aux_bob_epon && nnp_pon_mode_is_epon(mode);
}

static u16 nnp_pon_gpon_get_omcc_port(const struct nnp_pon_ctx *pon)
{
	if (pon->pon_mode == NNP_PON_MODE_GPON && pon->gpon_omcc_port < 4096U)
		return pon->gpon_omcc_port;
	return pon->onu_id;
}

static void nnp_pon_gpon_reset_preamble_defaults(struct nnp_pon_ctx *pon)
{
	pon->gpon_guard_bits = 32U;
	pon->gpon_t1_bits = 0U;
	pon->gpon_t2_bits = 0U;
	pon->gpon_t3_pat = 0xaaU;
	pon->gpon_t3_sync_bytes = 3U;
	pon->gpon_t3_oper_bytes = 3U;
	pon->gpon_delim = 0xab5983U;
	pon->gpon_delim_len = 3U;
}

static void nnp_pon_gpon_apply_preamble(struct nnp_pon_ctx *pon, u8 state)
{
	u32 t3_bytes = (state < 3U) ? 0U :
		       ((state <= 4U) ? pon->gpon_t3_sync_bytes :
					pon->gpon_t3_oper_bytes);
	u32 pre_cfg = (((u32)pon->gpon_t1_bits & 0xffU) << 18) |
		      (((u32)pon->gpon_t2_bits & 0xffU) << 10) |
		      ((t3_bytes << 3) & 0x3ffU);

	if (!pon || !pon->pon_base)
		return;
	writel(pon->gpon_t3_pat, pon->pon_base + 0x980d8U);
	writel(pre_cfg, pon->pon_base + 0x980d4U);
	writel(pon->gpon_delim, pon->pon_base + 0x980e0U);
	writel(pon->gpon_delim_len, pon->pon_base + 0x980dcU);
	writel(1U, pon->pon_base + 0x980e4U);
}

static void nnp_pon_gpon_set_sn_alloc_en(struct nnp_pon_ctx *pon, bool enable)
{
	if (!pon || !pon->pon_base)
		return;
	/* BWmap slot 40 (0x940cc high 16b): ITU-T G.984.3 broadcast SN grants */
	writel(enable ? 0x10fe0000U : 0U, pon->pon_base + 0x940ccU);
}

void nnp_pon_gpon_set_tx_enable(struct nnp_pon_ctx *pon, bool enable)
{
	u32 val;

	if (!pon || !pon->pon_base)
		return;

	if (enable) {
		bool is_132 = pon->core && pon->core->is_zx279132;
		u32 tx_cfg = ((is_132 ? 0x11U : 0x12U) << 8) | 0x01U;

		/*
		 * GPON laser/optical control register bit definitions:
		 *  - 0x98000 BIT(0) = OnuLongShine (1 forces Rogue CW!)
		 *  - 0x98000 BIT(1) = OnuLaserTxForceClose (1 = forced OFF, 0 = TDMA)
		 *  - 0x00068 BIT(1) = Rogue ONU detector, BIT(2) = GPON BEN,
		 *            BIT(3) = Optical power disable (0 = normal)
		 */
		val = readl(pon->pon_base + 0x980ecU);
		if (pon->gpon_ben_polarity_high)
			writel(val | BIT(0), pon->pon_base + 0x980ecU);
		else
			writel(val & ~BIT(0), pon->pon_base + 0x980ecU);

		val = readl(pon->pon_base + 0x980e8U);
		writel((val & ~0xffffU) | tx_cfg, pon->pon_base + 0x980e8U);

		val = readl(pon->pon_base + 0x980fcU);
		writel((val & ~0x7fU) | 0x01U, pon->pon_base + 0x980fcU);

		val = readl(pon->pon_base + NNP_PON_TOP_MUX68);
		writel((val & ~BIT(3)) | BIT(2) | BIT(1),
		       pon->pon_base + NNP_PON_TOP_MUX68);

		val = readl(pon->pon_base + NNP_PON_GPON_TX_CTRL);
		writel(val & ~0x3U, pon->pon_base + NNP_PON_GPON_TX_CTRL);

		writel(readl(pon->pon_base + 0x98004U) | BIT(0),
		       pon->pon_base + 0x98004U);
		writel(readl(pon->pon_base + 0x9800cU) | BIT(0),
		       pon->pon_base + 0x9800cU);
		writel(readl(pon->pon_base + 0x980f4U) | BIT(0),
		       pon->pon_base + 0x980f4U);
	} else {
		writel(readl(pon->pon_base + 0x980e8U) & ~0xffffU,
		       pon->pon_base + 0x980e8U);
		writel(readl(pon->pon_base + 0x980fcU) & ~0x7fU,
		       pon->pon_base + 0x980fcU);
		writel(readl(pon->pon_base + NNP_PON_TOP_MUX68) & ~BIT(2),
		       pon->pon_base + NNP_PON_TOP_MUX68);
		writel(readl(pon->pon_base + 0x98004U) & ~BIT(0),
		       pon->pon_base + 0x98004U);
		/* Clear OnuLongShine BIT(0) and assert ForceClose BIT(1) */
		val = readl(pon->pon_base + NNP_PON_GPON_TX_CTRL);
		writel((val & ~0x3U) | BIT(1),
		       pon->pon_base + NNP_PON_GPON_TX_CTRL);
		writel(readl(pon->pon_base + 0x9800cU) & ~BIT(0),
		       pon->pon_base + 0x9800cU);
	}
}

static struct i2c_adapter *nnp_pon_get_aux_i2c(struct nnp_pon_ctx *pon)
{
	if (!pon->gpon_i2c_np)
		return NULL;
	if (!pon->gpon_i2c_adap)
		pon->gpon_i2c_adap =
			of_find_i2c_adapter_by_node(pon->gpon_i2c_np);
	return pon->gpon_i2c_adap;
}

static struct i2c_adapter *nnp_pon_get_pri_i2c(struct nnp_pon_ctx *pon)
{
	if (!pon->pri_i2c_np)
		return NULL;
	if (!pon->pri_i2c_adap)
		pon->pri_i2c_adap =
			of_find_i2c_adapter_by_node(pon->pri_i2c_np);
	return pon->pri_i2c_adap;
}

static void nnp_pon_release_i2c(void *data)
{
	struct nnp_pon_ctx *pon = data;

	if (pon->pri_i2c_adap) {
		i2c_put_adapter(pon->pri_i2c_adap);
		pon->pri_i2c_adap = NULL;
	}
	if (pon->gpon_i2c_adap) {
		i2c_put_adapter(pon->gpon_i2c_adap);
		pon->gpon_i2c_adap = NULL;
	}
	of_node_put(pon->pri_i2c_np);
	pon->pri_i2c_np = NULL;
	of_node_put(pon->gpon_i2c_np);
	pon->gpon_i2c_np = NULL;
}

static bool nnp_pon_pri_bob_rx_dark(struct nnp_pon_ctx *pon, u8 *reg6e_out)
{
	struct i2c_adapter *adap = nnp_pon_get_pri_i2c(pon);
	u8 reg = 0x68U, buf[7] = {};
	struct i2c_msg msgs[2] = {
		{ .addr = 0x51, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x51, .flags = I2C_M_RD, .len = sizeof(buf), .buf = buf },
	};

	if (!adap || i2c_transfer(adap, msgs, 2) != 2)
		return false;
	if (reg6e_out)
		*reg6e_out = buf[6];
	return buf[0] == 0U && buf[1] == 0U && !!(buf[6] & BIT(1));
}

static bool nnp_pon_aux_bob_read_reg(struct i2c_adapter *adap, u8 reg,
				      u8 *val_out)
{
	struct i2c_msg msgs[2] = {
		{ .addr = 0x51, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x51, .flags = I2C_M_RD, .len = 1, .buf = val_out },
	};

	return i2c_transfer(adap, msgs, 2) == 2;
}

static bool nnp_pon_aux_bob_rx_dark(struct nnp_pon_ctx *pon, u8 *reg6e_out)
{
	struct i2c_adapter *adap = nnp_pon_get_aux_i2c(pon);
	u8 rx_hi = 0U, rx_lo = 0U, reg6e = 0U;

	if (!adap ||
	    !nnp_pon_aux_bob_read_reg(adap, 0x68U, &rx_hi) ||
	    !nnp_pon_aux_bob_read_reg(adap, 0x69U, &rx_lo) ||
	    !nnp_pon_aux_bob_read_reg(adap, 0x6eU, &reg6e))
		return false;
	if (reg6e_out)
		*reg6e_out = reg6e;
	return rx_hi == 0U && rx_lo == 0U && !!(reg6e & BIT(1));
}

void nnp_pon_release_xgpon_apd(struct nnp_pon_ctx *pon)
{
	if (!pon)
		return;
	if (pon->xgpon_apd_gpio) {
		gpiod_direction_input(pon->xgpon_apd_gpio);
		devm_gpiod_put(pon->dev, pon->xgpon_apd_gpio);
		pon->xgpon_apd_gpio = NULL;
		pon->xgpon_apd_high = false;
		if ((!pon->core || !pon->core->is_zx279132) &&
		    pon->pinctrl_base && !(pon->xgpon_apd_orig_mux & BIT(9))) {
			u32 mux = readl(pon->pinctrl_base + 0x08U);

			if (mux & BIT(9))
				writel(mux & ~BIT(9), pon->pinctrl_base + 0x08U);
		}
	}
	pon->xgpon_apd_los_since = 0;
	pon->xgpon_apd_dark_logged = false;
}

static void nnp_pon_check_xgpon_apd(struct nnp_pon_ctx *pon, u32 rx_stat)
{
	bool use_aux_gpon = nnp_pon_mode_uses_aux_bob(pon, pon->pon_mode) &&
			    !!pon->gpon_i2c_np;
	const char *mode_tag = nnp_pon_mode_is_epon(pon->pon_mode) ?
			       "EPON" : (use_aux_gpon ? "GPON" : "XG-PON");
	unsigned long now, wait_ms;
	u8 reg6e = 0U;

	if (!pon->has_xgpon_apd_prop || pon->disabled || pon->emergency_stop)
		return;
	if (!use_aux_gpon && !pon->pri_i2c_np)
		return;
	if (!(rx_stat & BIT(0)) || (rx_stat & BIT(1))) {
		if (pon->xgpon_apd_high && pon->xgpon_apd_dark_logged)
			dev_info(pon->dev,
				 "pon: %s APD boost -> active-high (optical signal detected)\n",
				 mode_tag);
		pon->xgpon_apd_los_since = 0;
		pon->xgpon_apd_dark_logged = false;
		return;
	}
	now = jiffies;
	if (!now)
		now = 1;
	if (!pon->xgpon_apd_los_since) {
		pon->xgpon_apd_los_since = now;
		return;
	}
	wait_ms = pon->xgpon_apd_gpio ? 2000UL : 3000UL;
	if (pon->xgpon_apd_gpio && nnp_pon_mode_is_epon(pon->pon_mode))
		wait_ms = 15000UL;
	if (time_before(now, pon->xgpon_apd_los_since + msecs_to_jiffies(wait_ms)))
		return;
	pon->xgpon_apd_los_since = now;
	if (!(use_aux_gpon ? nnp_pon_aux_bob_rx_dark(pon, &reg6e) :
	      nnp_pon_pri_bob_rx_dark(pon, &reg6e)))
		return;

	if (!pon->xgpon_apd_gpio) {
		struct gpio_desc *gpiod;

		pon->xgpon_apd_orig_mux =
			((!pon->core || !pon->core->is_zx279132) &&
			 pon->pinctrl_base) ?
			readl(pon->pinctrl_base + 0x08U) : 0U;
		gpiod = devm_gpiod_get_optional(pon->dev, "xgpon-apd",
						GPIOD_OUT_HIGH);
		if (IS_ERR_OR_NULL(gpiod))
			return;
		pon->xgpon_apd_gpio = gpiod;
		pon->xgpon_apd_high = true;
		if (!pon->xgpon_apd_dark_logged)
			dev_info(pon->dev,
				 "pon: %s APD boost -> high (lazy probe, rx=0x0000, 0x6e=0x%02x)\n",
				 mode_tag, reg6e);
	} else {
		bool was_logged = pon->xgpon_apd_dark_logged;

		nnp_pon_release_xgpon_apd(pon);
		pon->xgpon_apd_los_since = now + msecs_to_jiffies(7000);
		pon->xgpon_apd_dark_logged = true;
		if (!was_logged)
			dev_info(pon->dev,
				 "pon: %s APD boost -> released (still dark, rx=0x0000, 0x6e=0x%02x)\n",
				 mode_tag, reg6e);
	}
}

static bool nnp_pon_aux_bob_write_6e(struct nnp_pon_ctx *pon, bool aux_enable)
{
	struct i2c_adapter *adap = nnp_pon_get_aux_i2c(pon);
	u8 reg = 0x6eU, cur = 0U, next, wr[2];
	struct i2c_msg rd_msgs[2] = {
		{ .addr = 0x51, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x51, .flags = I2C_M_RD, .len = 1, .buf = &cur },
	};
	struct i2c_msg wr_msg = {
		.addr = 0x51, .flags = 0, .len = 2, .buf = wr,
	};

	if (!adap || i2c_transfer(adap, rd_msgs, 2) != 2)
		return false;
	next = aux_enable ? (u8)(cur & ~BIT(6)) : (u8)(cur | BIT(6));
	if (next != cur) {
		wr[0] = 0x6eU;
		wr[1] = next;
		if (i2c_transfer(adap, &wr_msg, 1) != 1)
			return false;
	}
	pon->aux_bob_reg6e = next;
	pon->aux_bob_reg6e_valid = true;
	return true;
}

static void nnp_pon_select_aux_mux(struct nnp_pon_ctx *pon, bool use_aux_gpon)
{
	if (pon->gpon_mux_gpio)
		gpiod_set_value_cansleep(pon->gpon_mux_gpio, use_aux_gpon ? 1 : 0);
	if (pon->gpon_los_mux_gpio)
		gpiod_set_value_cansleep(pon->gpon_los_mux_gpio,
					 use_aux_gpon ? 1 : 0);
}

static bool nnp_pon_sync_aux_gpon_bob(struct nnp_pon_ctx *pon,
				       bool use_aux_gpon, bool aux_enable)
{
	bool i2c_ok = true;

	nnp_pon_select_aux_mux(pon, use_aux_gpon);
	if (pon->gpon_txp_gpio)
		gpiod_set_value_cansleep(pon->gpon_txp_gpio, aux_enable ? 1 : 0);
	if (pon->gpon_i2c_np)
		i2c_ok = nnp_pon_aux_bob_write_6e(pon, aux_enable);
	if (aux_enable)
		usleep_range(2000, 3000);
	return i2c_ok;
}

void nnp_pon_set_tx_power(struct nnp_pon_ctx *pon, bool enable)
{
	bool use_aux_gpon, pri_enable, aux_enable;
	u32 val, next;

	if (!pon)
		return;
	use_aux_gpon = nnp_pon_mode_uses_aux_bob(pon, pon->pon_mode);
	if (pon->disabled || pon->emergency_stop ||
	    (pon->defer_tx_until_configured && !nnp_pon_activation_allowed(pon)))
		enable = false;
	if (use_aux_gpon && enable && !pon->mac_initialized)
		enable = false;

	pri_enable = enable && !use_aux_gpon;
	aux_enable = enable && use_aux_gpon;

	if (pon->tx_power_configured && pon->tx_laser_enabled == enable &&
	    pon->tx_power_mode == pon->pon_mode &&
	    (!pon->has_aux_gpon_bob || pon->aux_gpon_tx_synced))
		return;

	if (pon->pinctrl_base) {
		if (pon->core && pon->core->is_zx279132) {
			/* ZX279132: NEVER touch +0x00 [22:19] (gpio0.9 PWM0)! */
			val = readl(pon->pinctrl_base + 0x08U);
			next = (val & ~(BIT(4) | BIT(5))) | BIT(7);
			if (pon->opsd_gpio)
				next |= BIT(11);
			if (pon->txp_gpio)
				next |= BIT(12);
			if (next != val)
				writel(next, pon->pinctrl_base + 0x08U);
		} else if (!pon->keep_txp_gpio_mux) {
			/* ZX279133 p2-2 (+0x08 bit 4): mux 0 = pon_ben */
			val = readl(pon->pinctrl_base + 0x08U);
			if (val & BIT(4))
				writel(val & ~BIT(4), pon->pinctrl_base + 0x08U);
		}
	}

	if (pon->txp_gpio)
		gpiod_direction_output(pon->txp_gpio, pri_enable ? 1 : 0);
	if (pon->has_aux_gpon_bob)
		pon->aux_gpon_tx_synced =
			nnp_pon_sync_aux_gpon_bob(pon, use_aux_gpon, aux_enable);
	pon->tx_laser_enabled = enable;
	pon->tx_power_mode = pon->pon_mode;
	pon->tx_power_configured = true;
}

static void nnp_pon_hw_set_state(struct nnp_pon_ctx *pon,
				  u8 state, u16 onu_id)
{
	u16 clean_id = onu_id & 0x3ffU;
	u32 val;

	if (!pon || !pon->pon_base)
		return;
	if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
		val = readl(pon->pon_base + 0x59400U);
		val &= ~((0x3ffU << 16) | 0x1fU);
		val |= ((u32)clean_id << 16) | (state & 0x1fU);
		writel(val, pon->pon_base + 0x59400U);
	} else if (pon->pon_mode == NNP_PON_MODE_GPON) {
		u32 gid = (clean_id < 0xfeU) ? clean_id : 0xffU;

		val = readl(pon->pon_base + 0x94000U);
		val &= ~((0xffU << 16) | 0x7U);
		val |= (gid << 16) | (state & 0x7U);
		writel(val, pon->pon_base + 0x94000U);
		nnp_pon_gpon_apply_preamble(pon, state);
	}

	if (state == 5U) {
		val = readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24);
		writel((val & ~BIT(0)) | BIT(16),
		       pon->pon_base + NNP_PON_TOP_CLK_GATE24);
		pon->next_o5_wd_jiffies = jiffies + msecs_to_jiffies(200);
	} else if (!nnp_pon_mode_is_epon(pon->pon_mode)) {
		val = readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24);
		writel(val & ~BIT(16),
		       pon->pon_base + NNP_PON_TOP_CLK_GATE24);
	}
}

static void nnp_pon_hw_set_upstream(struct nnp_pon_ctx *pon, bool enable)
{
	u32 val;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	val = readl(pon->pon_base + 0x59800U);
	if (enable)
		val = (val | BIT(1)) & ~(BIT(0) | BIT(3));
	else
		val = (val | BIT(0)) & ~BIT(1);
	writel(val, pon->pon_base + 0x59800U);
}

static void nnp_pon_hw_set_sn_alloc_en(struct nnp_pon_ctx *pon, bool en)
{
	u32 val;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	if (pon->pon_mode == NNP_PON_MODE_XGSPON) {
		u32 hi = (en ? (BIT(14) | 0x3feU) : 0x3feU) << 16;

		val = (readl(pon->pon_base + 0x594b4U) & 0x0000ffffU) | hi;
		writel(val, pon->pon_base + 0x594b4U);
		val = (readl(pon->pon_base + 0x594b8U) & 0x0000ffffU) | hi;
		writel(val, pon->pon_base + 0x594b8U);
	} else {
		u32 hi = (en ? (BIT(14) | 0x3ffU) : 0x3ffU) << 16;

		val = (readl(pon->pon_base + 0x594b4U) & 0x0000ffffU) | hi;
		writel(val, pon->pon_base + 0x594b4U);
	}
}

static void nnp_pon_hw_update_sn_mic(struct nnp_pon_ctx *pon)
{
	u8 msg[40];
	u8 mic[8];
	u32 val, delay = get_random_u32_below(0x1d28fU);
	u8 ext = (pon->pon_mode == NNP_PON_MODE_XGSPON) ? 3U : 0U;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	writel(delay, pon->pon_base + 0x5940cU);
	writel((pon->pon_mode == NNP_PON_MODE_XGPON) ? 0x2a86U : 0xaa18U,
	       pon->pon_base + 0x59408U);
	writel((pon->pon_mode == NNP_PON_MODE_XGPON) ? 0x20U : 0x05U,
	       pon->pon_base + 0x5a238U);
	if (pon->pon_mode == NNP_PON_MODE_XGSPON) {
		writel(readl(pon->pon_base + 0x58430U),
		       pon->pon_base + 0x598e4U);
		writel(0U, pon->pon_base + 0x598e8U);
	}

	memset(msg, 0, sizeof(msg));
	msg[0] = 0x03U;
	msg[1] = 0xffU;
	msg[2] = 0x01U;
	msg[3] = 0x00U;
	memcpy(&msg[4], pon->sn8, 8U);
	put_unaligned_be32(delay, &msg[12]);
	msg[36] = ext;

	nnp_pon_calc_ploam_mic8(NULL, msg, 0x02U, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x598f8U);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x598fcU);

	val = readl(pon->pon_base + 0x598f4U);
	writel((val & 0x00ffffffU) | ((u32)ext << 24), pon->pon_base + 0x598f4U);

	val = readl(pon->pon_base + 0x59844U);
	writel(val | BIT(0), pon->pon_base + 0x59844U);
}

static void nnp_pon_hw_update_reg_mic(struct nnp_pon_ctx *pon, u8 seq_no)
{
	u8 msg[40];
	u8 mic[8];

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ffU, &msg[0]);
	msg[2] = 0x02U;
	msg[3] = seq_no;
	memcpy(&msg[4], pon->regid36, 36U);
	nnp_pon_calc_ploam_mic8(NULL, msg, 0x02U, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x59878U);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x5987cU);
}

static void nnp_pon_hw_update_ack_mic(struct nnp_pon_ctx *pon, u8 seq_no)
{
	u8 msg[40];
	u8 mic[8];
	u32 val;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	memset(msg, 0, sizeof(msg));
	put_unaligned_be16(pon->onu_id & 0x3ffU, &msg[0]);
	msg[2] = 0x09U;
	msg[3] = seq_no;
	nnp_pon_calc_ploam_mic8(
		pon->ploam_fsm.keys_derived ? pon->ploam_fsm.pri_keys.ploam_ik : NULL,
		msg, 0x02U, mic);
	writel(get_unaligned_be32(&mic[0]), pon->pon_base + 0x5984cU);
	writel(get_unaligned_be32(&mic[4]), pon->pon_base + 0x59850U);
	val = readl(pon->pon_base + 0x59844U);
	writel(val | BIT(1), pon->pon_base + 0x59844U);
}

static void nnp_pon_hw_set_eqd(struct nnp_pon_ctx *pon, u32 eqd, u8 flag)
{
	u32 mac_mode, reg;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;
	if (!(flag & BIT(0))) {
		if (flag & BIT(1))
			eqd = (pon->hw_eqd > eqd) ? (pon->hw_eqd - eqd) : 0U;
		else
			eqd = pon->hw_eqd + eqd;
	}
	pon->hw_eqd = eqd;
	pon->ploam_fsm.eqd = eqd;

	mac_mode = readl(pon->pon_base + NNP_PON_TOP_MAC_MODE) & 0x7U;
	if (mac_mode == 3U) {
		u32 w3 = eqd >> 3;
		u32 word_off = w3 % 0x97e0U;
		u32 frame_off = eqd / 0x4bf00U;
		u32 bit_off = eqd & 0x7U;

		reg = (word_off & 0x3ffffU) |
		      ((frame_off & 0x1fU) << 18) |
		      ((bit_off & 0x7U) << 23);
	} else {
		u32 w0 = eqd << 2;
		u32 w4 = w0 >> 3;
		u32 word_off = w4 % 0x25f80U;
		u32 frame_off = w0 / 0x12fc00U;
		u32 bit_off = (eqd & 0x1U) << 2;

		reg = (word_off & 0x3ffffU) |
		      ((frame_off & 0x1fU) << 18) |
		      ((bit_off & 0x7U) << 23);
	}
	writel(reg, pon->pon_base + 0x59410U);
}

static void nnp_pon_hw_set_profile(struct nnp_pon_ctx *pon,
				    const u8 ds48[48])
{
	u8 prof_idx = ds48[4] & 0x3U;
	u8 fec_ind = ds48[5] & 0x1U;
	u8 delim_len = ds48[6] & 0xfU;
	u8 pream_len = ds48[15] & 0xfU;
	u8 pream_rep = ds48[16];
	u8 pream[8] = { 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa };
	u8 delim[8] = { 0xa5, 0x66, 0x79, 0xe0, 0xa5, 0x66, 0x79, 0xe0 };
	unsigned int shift = prof_idx * 2U;
	unsigned long flags;
	u32 val, ctrl, base_off;

	if (!pon || !pon->pon_base || pream_len == 0U ||
	    pream_len > 8U || delim_len > 8U)
		return;
	if (pon->pon_mode == NNP_PON_MODE_XGPON)
		pream_rep &= 0x1fU;

	memcpy(delim, &ds48[7], delim_len);
	memcpy(pream, &ds48[17], pream_len);

	spin_lock_irqsave(&pon->lock, flags);
	memcpy(pon->pon_tag8, &ds48[25], 8U);
	nnp_pon_ploam_set_credentials(&pon->ploam_fsm, pon->sn8,
				      pon->regid36, pon->pon_tag8);
	if (!pon->omci_sec.keys_valid && pon->ploam_fsm.keys_derived)
		(void)nnp_pon_omci_sec_install_ik(
			&pon->omci_sec, pon->ploam_fsm.pri_keys.omci_ik,
			NNP_PON_IK_IMMEDIATE);
	spin_unlock_irqrestore(&pon->lock, flags);

	val = readl(pon->pon_base + 0x59428U);
	val &= ~(3U << shift);
	val |= (1U | ((u32)fec_ind << 1)) << shift;
	writel(val, pon->pon_base + 0x59428U);

	ctrl = (pream_len & 0xfU) | ((u32)(delim_len & 0xfU) << 8) |
	       ((u32)pream_rep << 16);
	base_off = 0x59880U + (u32)prof_idx * 0x14U;
	writel(ctrl, pon->pon_base + base_off + 0x00U);
	writel(get_unaligned_be32(&pream[0]), pon->pon_base + base_off + 0x04U);
	writel(get_unaligned_be32(&pream[4]), pon->pon_base + base_off + 0x08U);
	writel(get_unaligned_be32(&delim[0]), pon->pon_base + base_off + 0x0cU);
	writel(get_unaligned_be32(&delim[4]), pon->pon_base + base_off + 0x10U);
}

static void nnp_pon_hw_init_omci_fifo(struct nnp_pon_ctx *pon)
{
	void __iomem *lp;
	int i;

	if (!pon || !pon->pon_base)
		return;
	lp = pon->pon_base + NNP_PON_LP_CTRL;

	spin_lock_bh(&pon->lp_fifo_lock);
	writel(0x000001ffU, lp + 0x54U);
	writel(0x00000000U, lp + 0xfcU);
	writel(0x00000000U, lp + 0x00U);
	for (i = 0; i < 100; ++i) {
		if ((readl(lp + 0x98U) & 0xfffU) == 0xaaaU)
			break;
		udelay(2);
	}
	writel((READ_ONCE(pon->omci_tx_mode) == 3U && !READ_ONCE(pon->service_ready)) ?
	       1U : 0U, lp + 0x58U);
	spin_unlock_bh(&pon->lp_fifo_lock);

	writel(1U, pon->pon_base + 0x0080U);
	writel((readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24) & ~BIT(0)) |
	       BIT(16), pon->pon_base + NNP_PON_TOP_CLK_GATE24);
	if (nnp_pon_mode_is_xgmac(pon->pon_mode))
		writel(readl(pon->pon_base + 0x58800U) | 0x0dU,
		       pon->pon_base + 0x58800U);
	writel(readl(pon->pon_base + 0x140100U) | BIT(2),
	       pon->pon_base + 0x140100U);
	writel(readl(pon->pon_base + 0x140300U) | BIT(2),
	       pon->pon_base + 0x140300U);
	writel(0x000003ffU, pon->pon_base + 0x140000U);

	if (pon->onu_id < 0x3feU) {
		u16 omcc = (pon->pon_mode == NNP_PON_MODE_GPON) ?
			   nnp_pon_gpon_get_omcc_port(pon) : pon->onu_id;

		if (pon->pon_mode == NNP_PON_MODE_GPON)
			writel(((u32)(omcc & 0x0fffU) << 20) | BIT(0),
			       pon->pon_base + 0x90000U);
		else if (nnp_pon_mode_is_xgmac(pon->pon_mode))
			writel(pon->onu_id, pon->pon_base + 0x59200U);
		nnp_pon_hw_write_tcont(pon, 0U, pon->onu_id, true);
		nnp_pon_hw_write_dgem(pon, omcc, 2U);
		nnp_pon_hw_write_ugem(pon, omcc, false);
		writel(omcc, pon->pon_base + 0x140008U);
		pon->omci_configured_onu_id = pon->onu_id;
	}
	if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
		nnp_pon_hw_write_dgem(pon, 0x3ffU, 1U);
		nnp_pon_hw_write_dgem(pon, 0x3feU, 1U);
	}
}

static u32 nnp_pon_epon_irq_enable_bits(u8 mode)
{
	if (mode == NNP_PON_MODE_10GEPON_SYM)
		return BIT(9) | BIT(10);
	if (mode == NNP_PON_MODE_10GEPON_ASYM)
		return BIT(8) | BIT(10);
	if (mode == NNP_PON_MODE_EPON)
		return BIT(8);
	return 0U;
}

static void nnp_pon_epon_apply_irq_mask(struct nnp_pon_ctx *pon)
{
	u32 bits;

	if (!pon || !pon->pon_base || pon->disabled || !pon->mac_initialized)
		return;
	bits = nnp_pon_epon_irq_enable_bits(pon->pon_mode);
	if (bits)
		writel(~bits, pon->pon_base + NNP_PON_TOP_INT_MASK);
}

static void nnp_pon_epon_flush_ctrl_ring(struct nnp_pon_ctx *pon)
{
	unsigned long flags;

	if (!pon)
		return;
	spin_lock_irqsave(&pon->omci_rx_lock, flags);
	pon->omci_head = 0U;
	pon->omci_tail = 0U;
	pon->omci_count = 0U;
	spin_unlock_irqrestore(&pon->omci_rx_lock, flags);
}

static void nnp_pon_epon_flush_offload(struct nnp_pon_ctx *pon)
{
	if (!pon || !pon->core)
		return;
	nnp_flow_offload_flush_port(pon->core, pon->core->pon_hw_port);
}

static void nnp_pon_epon_set_state(struct nnp_pon_ctx *pon, u8 state,
				   u16 onu_id)
{
	unsigned long flags;
	bool changed;

	if (!pon)
		return;
	spin_lock_irqsave(&pon->lock, flags);
	changed = (pon->onu_state != state || pon->onu_id != onu_id);
	pon->onu_state = state;
	pon->onu_id = onu_id;
	if (changed)
		pon->state_seq++;
	spin_unlock_irqrestore(&pon->lock, flags);
	if (changed)
		nnp_pon_uapi_notify_state(pon);
}

void nnp_pon_epon_sync_data_tx_locked(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	u32 meta4 = NNP_PON_TX_IDLE_META4;
	bool enable = false;
	u8 llid_idx;

	if (!pon || !nnp_pon_mode_is_epon(pon->pon_mode))
		return;

	spin_lock_irqsave(&pon->lock, flags);
	llid_idx = pon->epon_llid_idx & 0x7U;
	if (pon->mac_initialized && !pon->disabled && !pon->emergency_stop &&
	    pon->onu_state == 5U && pon->epon_assigned_llid < 0xfffeU &&
	    pon->service_ready) {
		if (nnp_pon_encode_epon_tx_meta4(llid_idx, 0U, llid_idx,
						 &meta4) == 0) {
			pon->default_tcont = llid_idx;
			pon->default_qid = 0U;
			pon->default_data_gem = llid_idx;
			pon->active_data_meta4 = meta4;
			pon->data_tx_enabled = true;
			enable = true;
		}
	}
	if (!enable) {
		pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
		pon->data_tx_enabled = false;
	}
	spin_unlock_irqrestore(&pon->lock, flags);

	nnp_pon_sync_carrier(pon);
}

bool nnp_pon_epon_ds_synced(struct nnp_pon_ctx *pon)
{
	if (!pon || !pon->pon_base || !pon->mac_initialized)
		return false;
	if (pon->pon_mode == NNP_PON_MODE_10GEPON_SYM ||
	    pon->pon_mode == NNP_PON_MODE_10GEPON_ASYM)
		return readl(pon->pon_base + 0x200804U) != 0U;
	if (pon->pon_mode == NNP_PON_MODE_EPON)
		return nnp_pon_serdes_hw_ready(pon) &&
		       ((readl(pon->serdes_base + 0xe4U) & 0x3U) == BIT(1));
	return false;
}

static void nnp_pon_epon_random_delay(struct nnp_pon_ctx *pon, u8 mode)
{
	u32 r;

	if (!pon || !pon->pon_base)
		return;
	r = get_random_u32();
	if (mode == NNP_PON_MODE_10GEPON_SYM) {
		writel((readl(pon->pon_base + 0x1c006cU) & ~0x03ff0000U) |
		       ((r & 0x3ffU) << 16),
		       pon->pon_base + 0x1c006cU);
	} else {
		writel((readl(pon->pon_base + 0x180024U) & ~0x00ff0000U) |
		       BIT(23) | ((r % 127U) << 16),
		       pon->pon_base + 0x180024U);
	}
}

static void nnp_pon_epon_write_mac(struct nnp_pon_ctx *pon, u8 mode,
				   u8 llid_idx, const u8 *mac)
{
	u32 reg0, r0, r1;

	if (!pon || !pon->pon_base || !mac || llid_idx >= 8U)
		return;
	reg0 = (mode == NNP_PON_MODE_10GEPON_SYM) ?
	       (0x1c0080U + (u32)llid_idx * 8U) :
	       (0x180048U + (u32)llid_idx * 8U);
	r0 = (readl(pon->pon_base + reg0) & 0x0000ffffU) |
	     ((u32)mac[0] << 24) | ((u32)mac[1] << 16);
	r1 = ((u32)mac[2] << 24) | ((u32)mac[3] << 16) |
	     ((u32)mac[4] << 8) | (u32)mac[5];
	writel(r0, pon->pon_base + reg0);
	writel(r1, pon->pon_base + reg0 + 4U);
}

static void nnp_pon_epon_wait_llid_down(struct nnp_pon_ctx *pon, u32 reg_off)
{
	unsigned int i;

	if (!pon || !pon->pon_base)
		return;
	for (i = 0U; i < 40U; ++i) {
		if (((readl(pon->pon_base + reg_off) >> 8) & 0xffU) == 0U)
			break;
		usleep_range(500, 1000);
	}
}

static void nnp_pon_epon_snapshot_stall(struct nnp_pon_ctx *pon, u8 mode)
{
	if (!pon || !pon->pon_base)
		return;
	if (mode == NNP_PON_MODE_10GEPON_ASYM || mode == NNP_PON_MODE_EPON) {
		pon->epon_stall_last_rx_cnt = readl(pon->pon_base + 0x180160U);
		pon->epon_stall_last_disgate = readl(pon->pon_base + 0x18014cU);
		pon->epon_stall_last_reg_req = readl(pon->pon_base + 0x180154U);
	} else {
		pon->epon_stall_last_rx_cnt = 0U;
		pon->epon_stall_last_disgate = 0U;
		pon->epon_stall_last_reg_req = 0U;
	}
	pon->epon_stall_since_jiffies = 0;
}

static void nnp_pon_epon_set_connect_locked(struct nnp_pon_ctx *pon,
					    bool enable)
{
	void __iomem *base;
	u8 mode;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_epon(pon->pon_mode))
		return;
	base = pon->pon_base;
	mode = pon->pon_mode;

	if (enable) {
		if (pon->disabled || pon->emergency_stop ||
		    (pon->defer_tx_until_configured &&
		     !nnp_pon_activation_allowed(pon)))
			return;
		if (pon->ndev)
			nnp_pon_epon_write_mac(pon, mode, 0U,
					       pon->ndev->dev_addr);
		if (mode == NNP_PON_MODE_10GEPON_SYM) {
			nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx,
					      false);
			pon->epon_irq_offline = false;
			writel(readl(base + 0x1c0008U) | BIT(0),
			       base + 0x1c0008U);
			writel((readl(base + 0x1c0a44U) & ~0x3U) | 0x3U,
			       base + 0x1c0a44U);
			writel((readl(base + 0x1c0a44U) & ~0x3U) | 0x2U,
			       base + 0x1c0a44U);
			writel(readl(base + 0x1c0004U) | BIT(0),
			       base + 0x1c0004U);
			writel(readl(base + 0x200880U) | BIT(0),
			       base + 0x200880U);
		} else if (mode == NNP_PON_MODE_10GEPON_ASYM) {
			writel(0U, base + 0x180370U);
			nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx,
					      false);
			pon->epon_irq_offline = false;
			writel(readl(base + 0x180004U) | BIT(0),
			       base + 0x180004U);
			writel(readl(base + 0x180034U) & ~BIT(31),
			       base + 0x180034U);
			writel(readl(base + 0x180000U) | BIT(1),
			       base + 0x180000U);
			writel(1U, base + 0x200880U);
		} else {
			nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx,
					      false);
			pon->epon_irq_offline = false;
			writel(readl(base + 0x180004U) | BIT(0),
			       base + 0x180004U);
			writel(readl(base + 0x180034U) & ~BIT(31),
			       base + 0x180034U);
			writel(readl(base + 0x180000U) | BIT(1) | BIT(0),
			       base + 0x180000U);
		}
		pon->epon_connected = true;
	} else {
		nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx, true);
		nnp_pon_epon_flush_offload(pon);
		if (mode == NNP_PON_MODE_10GEPON_SYM) {
			writel(readl(base + 0x1c0008U) & ~BIT(0),
			       base + 0x1c0008U);
			nnp_pon_epon_wait_llid_down(pon, 0x1c0008U);
			writel(readl(base + 0x1c0004U) & ~BIT(0),
			       base + 0x1c0004U);
			writel(readl(base + 0x200880U) & ~BIT(0),
			       base + 0x200880U);
		} else if (mode == NNP_PON_MODE_10GEPON_ASYM) {
			writel(1U, base + 0x180370U);
			writel(readl(base + 0x180004U) & ~BIT(0),
			       base + 0x180004U);
			nnp_pon_epon_wait_llid_down(pon, 0x180004U);
			writel(readl(base + 0x180000U) & ~BIT(1),
			       base + 0x180000U);
			writel(0U, base + 0x200880U);
			writel(0x50U, base + 0x180368U);
		} else {
			writel(readl(base + 0x180004U) & ~BIT(0),
			       base + 0x180004U);
			nnp_pon_epon_wait_llid_down(pon, 0x180004U);
			writel(readl(base + 0x180000U) & ~(BIT(1) | BIT(0)),
			       base + 0x180000U);
		}
		pon->epon_connected = false;
	}
}

static void nnp_pon_epon_hw_init_locked(struct nnp_pon_ctx *pon, u8 mode)
{
	void __iomem *base;
	bool is_132;

	if (!pon || !pon->pon_base)
		return;
	base = pon->pon_base;
	is_132 = pon->core && pon->core->is_zx279132;

	if (!is_132)
		writel(1U, base + 0x80U);

	pon->epon_assigned_llid = 0xffffU;
	pon->epon_llid_idx = 0U;
	pon->epon_connected = false;
	pon->epon_churning_active = false;
	pon->epon_silence_until = 0;
	pon->epon_eop_err_cnt = 0U;
	pon->epon_eop_err_wedged = false;
	pon->epon_irq_offline = false;

	if (mode == NNP_PON_MODE_10GEPON_SYM) {
		writel(0x00000106U, base + 0x18U);
		writel(0x00000006U, base + 0x1c0004U);
		writel(0x00000000U, base + 0x200880U);
		writel(0x00000001U, base + 0x1c0084U);
		writel(0x000000c9U, base + 0x24U);
		writel(0x80000003U, base + 0x1c0110U);
		writel(0x00000000U, base + 0x1c0014U);
		writel(0x00000000U, base + 0x1c0018U);
		writel(0x6f00100bU, base + 0x1c0a48U);
		writel(0x00000002U, base + 0x1c0a40U);
		writel(is_132 ? 0x32U : 0x34U, base + 0x1c0048U);
		writel(0xffffff00U, base + 0x2009fcU);
		writel(0xffffff7eU, base + 0x200a00U);
		writel(0xc1900000U, base + 0x1c005cU);
		writel(0x61a88158U, base + 0x68U);
		writel(0x00000002U, base + 0x1c0064U);
		writel(0x00000003U, base + 0x1c064cU);
		writel(0x001b300cU, base + 0x1c0074U);
		writel(0x0000070cU, base + 0x1c00dcU);
		nnp_pon_epon_random_delay(pon, mode);
		writel(0x00000006U, base + 0x18U);
		if (is_132) {
			writel(0x00000000U, base + 0x200898U);
			writel(0x0000007cU, base + 0x20089cU);
		}
		writel(0x00000000U, base + 0x2008c0U);
		writel(0x00000001U, base + 0x200888U);
		pon->epon_fec_rx_en = true;
		pon->epon_fec_tx_en = true;
	} else if (mode == NNP_PON_MODE_10GEPON_ASYM) {
		writel(0x00000104U, base + 0x18U);
		writel(0x00000000U, base + 0x200880U);
		udelay(50);
		writel(0x00000000U, base + 0x180370U);
		writel(0x00000050U, base + 0x180368U);
		pon->epon_irq_offline = false;
		writel(0x000000c9U, base + 0x24U);
		if (is_132)
			writel((readl(base + 0x68U) & 0xffff0000U) | 0x811aU,
			       base + 0x68U);
		else
			writel(0x61a88158U, base + 0x68U);
		writel(0x00000bd8U, base + 0x6cU);
		writel(0x00000300U, base + 0x20U);
		writel(0x00000001U, base + 0x18004cU);
		writel(0x000003e8U, base + 0x18001cU);
		writel(0x2b200000U, base + 0x180028U);
		writel(0x01010101U, base + 0x180100U);
		writel(is_132 ? 0x010040cbU : 0x010041cbU, base + 0x180000U);
		writel(0x00000006U, base + 0x180030U);
		writel(0x003c0001U, base + 0x180004U);
		writel(0x41900000U, base + 0x180008U);
		writel(0x00000000U, base + 0x180014U);
		writel(0x0000ff00U, base + 0x180018U);
		writel(0xffffff7eU, base + 0x2001fcU);
		writel(0x00000001U, base + 0x24000cU);
		writel(readl(base + 0x180374U) | BIT(13), base + 0x180374U);
		writel(0x80000003U, base + 0x1800f0U);
		writel(0x00000004U, base + 0x18U);
		nnp_pon_epon_random_delay(pon, mode);
		writel(0x00000000U, base + 0x200898U);
		writel(0x0000007cU, base + 0x20089cU);
		writel(readl(base + 0x140100U) | BIT(2), base + 0x140100U);
		writel(0x00000000U, base + 0x2008c0U);
		writel(0x00000001U, base + 0x200888U);
		pon->epon_fec_rx_en = true;
		pon->epon_fec_tx_en = false;
	} else {
		writel(0x00000101U, base + 0x18U);
		writel(0x000000c8U, base + 0x24U);
		writel(0x61a88158U, base + 0x68U);
		writel(0x00000bd8U, base + 0x6cU);
		writel(0x00000300U, base + 0x20U);
		writel(0x00000001U, base + 0x18004cU);
		writel(0x000003e8U, base + 0x18001cU);
		writel(0x26202020U, base + 0x180028U);
		writel(0x01010101U, base + 0x180100U);
		writel(0x01004088U, base + 0x180000U);
		writel(0x00000006U, base + 0x180030U);
		writel(0x003c0001U, base + 0x180004U);
		writel(0x41900000U, base + 0x180008U);
		writel(readl(base + 0x180374U) | BIT(13), base + 0x180374U);
		writel(0x00000000U, base + 0x180014U);
		writel(0x00000000U, base + 0x180018U);
		writel(0x80000003U, base + 0x1800f0U);
		nnp_pon_epon_random_delay(pon, mode);
		writel(0x00000001U, base + 0x18U);
		pon->epon_fec_rx_en = false;
		pon->epon_fec_tx_en = false;
	}

	nnp_pon_epon_snapshot_stall(pon, mode);
}

int nnp_pon_epon_soft_reset_locked(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	bool was_online;
	u8 mode;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_epon(pon->pon_mode))
		return -EOPNOTSUPP;

	mode = pon->pon_mode;
	was_online = (pon->onu_state == 5U || pon->service_ready);

	spin_lock_irqsave(&pon->lock, flags);
	pon->data_tx_enabled = false;
	pon->service_ready = false;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	pon->onu_state = 1U;
	pon->onu_id = 0x3ffU;
	pon->epon_assigned_llid = 0xffffU;
	pon->epon_churning_active = false;
	pon->state_seq++;
	spin_unlock_irqrestore(&pon->lock, flags);
	nnp_pon_sync_carrier(pon);

	WRITE_ONCE(pon->mac_initialized, false);
	writel(0xffffffffU, pon->pon_base + NNP_PON_TOP_INT_MASK);
	nnp_pon_epon_set_connect_locked(pon, false);
	nnp_pon_epon_flush_ctrl_ring(pon);
	if (was_online)
		nnp_pon_epon_flush_offload(pon);

	if (pon->core && pon->core->nppt_base) {
		writel((mode == NNP_PON_MODE_10GEPON_SYM) ? 1U : 0U,
		       pon->core->nppt_base + 0x20080U);
		nnp_uopc_configure_for_pon_mode(
			pon->core, true, mode == NNP_PON_MODE_10GEPON_SYM);
	}
	msleep(20);

	nnp_pon_epon_hw_init_locked(pon, mode);
	nnp_pon_serdes_unlock(pon);
	WRITE_ONCE(pon->mac_initialized, true);

	nnp_pon_hw_apply_credentials(pon);
	if (!pon->disabled && !pon->emergency_stop) {
		nnp_pon_set_tx_power(pon, true);
		if (!pon->defer_tx_until_configured ||
		    nnp_pon_activation_allowed(pon))
			nnp_pon_epon_set_connect_locked(pon, true);
	}
	nnp_pon_epon_apply_irq_mask(pon);
	nnp_pon_uapi_notify_state(pon);
	return 0;
}

static void nnp_pon_epon_set_fec_locked(struct nnp_pon_ctx *pon,
					bool set_rx, bool fec_rx,
					bool set_tx, bool fec_tx)
{
	void __iomem *base;
	u8 mode;

	if (!pon || !pon->pon_base || !pon->mac_initialized ||
	    !nnp_pon_mode_is_epon(pon->pon_mode))
		return;
	base = pon->pon_base;
	mode = pon->pon_mode;

	if (mode == NNP_PON_MODE_10GEPON_SYM ||
	    mode == NNP_PON_MODE_10GEPON_ASYM) {
		if (set_rx) {
			bool rx_was_on = !!(readl(base + 0x200880U) & BIT(0));

			writel(0U, base + 0x200880U);
			writel(fec_rx ? 0U : 1U, base + 0x2008c0U);
			writel(fec_rx ? 1U : 0U, base + 0x200888U);
			if (rx_was_on)
				writel(1U, base + 0x200880U);
			pon->epon_fec_rx_en = fec_rx;
		}
		if (set_tx) {
			if (mode == NNP_PON_MODE_10GEPON_SYM) {
				bool tx_was_on =
					!!(readl(base + 0x1c0004U) & BIT(0));

				writel(0U, base + 0x1c0004U);
				writel(fec_tx ? 0x3U : 0x5U, base + 0x1c064cU);
				writel(fec_tx ? 0x001b300cU : 0x0000300cU,
				       base + 0x1c0074U);
				if (pon->core && pon->core->nppt_base)
					writel(fec_tx ? 1U : 0U,
					       pon->core->nppt_base + 0x20080U);
				writel(BIT(1) | (fec_tx ? BIT(2) : 0U) |
				       (tx_was_on ? BIT(0) : 0U),
				       base + 0x1c0004U);
			} else if (pon->core && pon->core->nppt_base) {
				writel(fec_tx ? 1U : 0U,
				       pon->core->nppt_base + 0x20080U);
			}
			pon->epon_fec_tx_en = fec_tx;
		}
	} else if (set_rx || set_tx) {
		bool en = set_tx ? fec_tx : fec_rx;
		u32 r0 = readl(base + 0x180000U);

		writel(en ? (r0 | BIT(3)) : (r0 & ~BIT(3)), base + 0x180000U);
		pon->epon_fec_rx_en = en;
		pon->epon_fec_tx_en = en;
	}
}

static bool nnp_pon_epon_wait_churning_ready(void __iomem *base)
{
	unsigned int i;

	for (i = 0U; i < 40U; ++i) {
		if (readl(base + 0x200818U) != 0U)
			return true;
		udelay(5);
	}
	return false;
}

int nnp_pon_epon_set_churning_locked(struct nnp_pon_ctx *pon,
				     const struct zte_pon_epon_churning *ch)
{
	void __iomem *base;
	u8 mode;

	if (!pon || !pon->pon_base || !pon->mac_initialized ||
	    !nnp_pon_mode_is_epon(pon->pon_mode))
		return -EOPNOTSUPP;
	if (!ch || ch->llid_idx > 7U || ch->key_idx > 1U)
		return -EINVAL;

	base = pon->pon_base;
	mode = pon->pon_mode;

	if (mode == NNP_PON_MODE_10GEPON_SYM ||
	    mode == NNP_PON_MODE_10GEPON_ASYM) {
		if (ch->key_len != 9U && ch->key_len != 16U)
			return -EINVAL;
		if (!nnp_pon_epon_wait_churning_ready(base))
			return -ETIMEDOUT;
		writel(((u32)ch->llid_idx << 1) | ((u32)ch->key_idx & 1U),
		       base + 0x200814U);
		if (!nnp_pon_epon_wait_churning_ready(base))
			return -ETIMEDOUT;
		if (ch->key_len == 9U) {
			writel((u32)ch->key[0], base + 0x200824U);
			writel(get_unaligned_be32(&ch->key[1]),
			       base + 0x200820U);
			writel(get_unaligned_be32(&ch->key[5]),
			       base + 0x20081cU);
		} else {
			writel(get_unaligned_be32(&ch->key[12]),
			       base + 0x200828U);
			writel(get_unaligned_be32(&ch->key[8]),
			       base + 0x200824U);
			writel(get_unaligned_be32(&ch->key[4]),
			       base + 0x200820U);
			writel(get_unaligned_be32(&ch->key[0]),
			       base + 0x20081cU);
		}
	} else {
		u32 r88;

		if (ch->key_len != 3U)
			return -EINVAL;
		r88 = readl(base + 0x180088U) & 0xff000000U;
		r88 |= ((u32)ch->key[0] << 16) | ((u32)ch->key[1] << 8) |
		       (u32)ch->key[2];
		writel(r88, base + 0x180088U);
		writel(BIT(31) | (((u32)ch->key_idx & 1U) << 8) |
		       BIT(ch->llid_idx & 7U),
		       base + 0x1800acU);
	}

	pon->epon_churning_active = true;
	pon->epon_churning_key_idx = ch->key_idx;
	pon->epon_churning_keys_set++;
	return 0;
}

int nnp_pon_epon_set_ctrl_locked(struct nnp_pon_ctx *pon,
				 const struct zte_pon_epon_ctrl *ctrl)
{
	unsigned long flags;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_epon(pon->pon_mode))
		return -EOPNOTSUPP;
	if (!ctrl)
		return -EINVAL;

	if (ctrl->flags &
	    (ZTE_PON_EPON_CTRL_F_FEC_RX | ZTE_PON_EPON_CTRL_F_FEC_TX)) {
		nnp_pon_epon_set_fec_locked(
			pon,
			!!(ctrl->flags & ZTE_PON_EPON_CTRL_F_FEC_RX),
			!!ctrl->fec_rx,
			!!(ctrl->flags & ZTE_PON_EPON_CTRL_F_FEC_TX),
			!!ctrl->fec_tx);
	}

	if (ctrl->flags & ZTE_PON_EPON_CTRL_F_SILENCE) {
		if (ctrl->silence_sec > 0U) {
			u32 sec = min_t(u32, ctrl->silence_sec, 600U);
			u32 llid_off = (pon->pon_mode == NNP_PON_MODE_10GEPON_SYM) ?
				       0x1c0008U : 0x180004U;
			unsigned long until = jiffies + msecs_to_jiffies(sec * 1000U);

			if (!until)
				until = 1UL;
			nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx, true);
			nnp_pon_epon_flush_offload(pon);
			if (pon->mac_initialized) {
				writel(readl(pon->pon_base + llid_off) & ~BIT(0),
				       pon->pon_base + llid_off);
				if (pon->pon_mode == NNP_PON_MODE_10GEPON_ASYM) {
					writel(1U, pon->pon_base + 0x180370U);
					writel(0x50U, pon->pon_base + 0x180368U);
				}
			}
			nnp_pon_epon_flush_ctrl_ring(pon);
			spin_lock_irqsave(&pon->lock, flags);
			pon->service_ready = false;
			pon->data_tx_enabled = false;
			pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
			pon->epon_assigned_llid = 0xffffU;
			pon->epon_churning_active = false;
			spin_unlock_irqrestore(&pon->lock, flags);
			pon->epon_silence_until = until;
			nnp_pon_epon_set_state(pon, 1U, 0x3ffU);
			nnp_pon_sync_carrier(pon);
		} else if (pon->epon_silence_until) {
			pon->epon_silence_until = 0;
			pon->epon_recov_stage = 0U;
			pon->epon_recov_paused = false;
			if (!pon->disabled && !pon->emergency_stop)
				(void)nnp_pon_epon_soft_reset_locked(pon);
		}
	}

	if (ctrl->flags & ZTE_PON_EPON_CTRL_F_WAN_EN) {
		bool want = !!ctrl->wan_en;

		spin_lock_irqsave(&pon->lock, flags);
		pon->service_ready = want;
		spin_unlock_irqrestore(&pon->lock, flags);
		nnp_pon_epon_sync_data_tx_locked(pon);
		if (!want)
			nnp_pon_epon_flush_offload(pon);
		nnp_pon_uapi_notify_state(pon);
	}

	return 0;
}

void nnp_pon_epon_fill_info(struct nnp_pon_ctx *pon,
			    struct zte_pon_epon_info *ei)
{
	void __iomem *base;
	u8 mode, llid_idx = 0U;
	u32 mask = 0U;
	u16 assigned = 0xffffU;

	if (!pon || !ei)
		return;

	memset(ei, 0, sizeof(*ei));
	ei->version = ZTE_PON_EPON_INFO_VERSION;
	mode = pon->pon_mode;
	ei->pon_mode = mode;
	ei->assigned_llid = 0xffffU;
	ei->fec_rx_en = pon->epon_fec_rx_en ? 1U : 0U;
	ei->fec_tx_en = pon->epon_fec_tx_en ? 1U : 0U;
	ei->churning_active = pon->epon_churning_active ? 1U : 0U;
	ei->churning_key_idx = pon->epon_churning_key_idx;
	ei->churning_keys_set = pon->epon_churning_keys_set;
	ei->mpcp_nack_cnt = pon->epon_mpcp_nack_cnt;
	ei->mpcp_dereg_cnt = pon->epon_mpcp_dereg_cnt;
	ei->eop_err_cnt = pon->epon_eop_err_total;
	ei->l1_recov_cnt = pon->epon_l1_recov_cnt;
	ei->l2_recov_cnt = pon->epon_l2_recov_cnt;

	if (pon->ndev)
		memcpy(ei->mac_addr, pon->ndev->dev_addr, ETH_ALEN);
	if (pon->core) {
		ei->rx_oam_cnt = (u32)pon->core->rx_epon_oam_frames;
		ei->tx_oam_cnt = (u32)pon->core->tx_q0_oam_frames;
		if (pon->core->nppt_base) {
			ei->uopc_pre_gap =
				readl(pon->core->nppt_base + NNP_UOPC_PRE_AFULL_GAP0);
			ei->uopc_fifo_sel0 =
				readl(pon->core->nppt_base + NNP_UOPC_FIFO_SELECT0);
			ei->red_fec_en = readl(pon->core->nppt_base + 0x20080U);
		}
	}

	if (!pon->pon_base || !pon->mac_initialized ||
	    !nnp_pon_mode_is_epon(mode))
		return;
	base = pon->pon_base;

	if (mode == NNP_PON_MODE_10GEPON_SYM) {
		u32 r8 = readl(base + 0x1c0008U);

		ei->reg_state_reg = r8;
		mask = (r8 >> 8) & 0xffU;
		if (mask) {
			llid_idx = (u8)__ffs(mask);
			assigned = (u16)(readl(base + 0x1c0080U +
					       (u32)llid_idx * 8U) & 0xffffU);
		}
		ei->dn_sync_reg = readl(base + 0x200804U);
		ei->ds_sync = (ei->dn_sync_reg != 0U) ? 1U : 0U;
		ei->los_reg = readl(base + 0x20083cU);
		ei->mpcp_rx_disgate = readl(base + 0x1c0148U);
		ei->mpcp_rx_norgate = readl(base + 0x1c014cU);
		ei->mpcp_rx_register = readl(base + 0x1c0150U);
		ei->mpcp_tx_reg_req = readl(base + 0x1c01c0U);
		ei->mpcp_tx_reg_ack = readl(base + 0x1c01c4U);
		ei->mpcp_tx_report = readl(base + 0x1c01c8U);
		ei->fec_ok_blocks = readl(base + 0x200904U);
		ei->fec_corr_cwds = readl(base + 0x200908U);
		ei->fec_uncorr_blks = readl(base + 0x20090cU);
		ei->rx_crc32_errs = readl(base + 0x200088U);
	} else if (mode == NNP_PON_MODE_10GEPON_ASYM) {
		u32 r4 = readl(base + 0x180004U);

		ei->reg_state_reg = r4;
		mask = (r4 >> 8) & 0xffU;
		if (mask) {
			llid_idx = (u8)__ffs(mask);
			assigned = (u16)(readl(base + 0x180048U +
					       (u32)llid_idx * 8U) & 0xffffU);
		}
		ei->dn_sync_reg = readl(base + 0x200804U);
		ei->ds_sync = (ei->dn_sync_reg != 0U) ? 1U : 0U;
		ei->los_reg = readl(base + 0x180034U);
		ei->mpcp_rx_register = readl(base + 0x180148U);
		ei->mpcp_rx_disgate = readl(base + 0x18014cU);
		ei->mpcp_rx_norgate = readl(base + 0x180150U);
		ei->mpcp_tx_reg_req = readl(base + 0x180154U);
		ei->mpcp_tx_reg_ack = readl(base + 0x180158U);
		ei->mpcp_tx_report = readl(base + 0x18015cU);
		ei->fec_ok_blocks = readl(base + 0x200904U);
		ei->fec_corr_cwds = readl(base + 0x200908U);
		ei->fec_uncorr_blks = readl(base + 0x20090cU);
		ei->rx_crc32_errs = readl(base + 0x200088U);
	} else {
		u32 r4 = readl(base + 0x180004U);

		ei->reg_state_reg = r4;
		mask = (r4 >> 8) & 0xffU;
		if (mask) {
			llid_idx = (u8)__ffs(mask);
			assigned = (u16)(readl(base + 0x180048U +
					       (u32)llid_idx * 8U) & 0xffffU);
		}
		ei->dn_sync_reg = readl(base + 0x180160U);
		ei->ds_sync = (nnp_pon_serdes_hw_ready(pon) &&
			       ((readl(pon->serdes_base + 0xe4U) & 0x3U) ==
				BIT(1))) ? 1U : 0U;
		ei->los_reg = readl(base + 0x0c4014U);
		ei->mpcp_rx_register = readl(base + 0x180148U);
		ei->mpcp_rx_disgate = readl(base + 0x18014cU);
		ei->mpcp_rx_norgate = readl(base + 0x180150U);
		ei->mpcp_tx_reg_req = readl(base + 0x180154U);
		ei->mpcp_tx_reg_ack = readl(base + 0x180158U);
		ei->mpcp_tx_report = readl(base + 0x18015cU);
	}

	ei->llid_idx = llid_idx;
	ei->registered = mask ? 1U : 0U;
	ei->assigned_llid = mask ? assigned : 0xffffU;
}

void nnp_pon_hw_apply_credentials(struct nnp_pon_ctx *pon)
{
	unsigned int i;

	if (!pon || !pon->pon_base)
		return;

	if (nnp_pon_mode_is_epon(pon->pon_mode)) {
		if (pon->ndev)
			nnp_pon_epon_write_mac(pon, pon->pon_mode, 0U,
					       pon->ndev->dev_addr);
		return;
	}

	if (pon->pon_mode == NNP_PON_MODE_GPON) {
		bool allow_sn = !pon->disabled && !pon->emergency_stop &&
				nnp_pon_activation_allowed(pon) &&
				!!pon->sn_str[0];

		writel(get_unaligned_be32(&pon->sn8[0]),
		       pon->pon_base + 0x98040U);
		writel(get_unaligned_be32(&pon->sn8[4]),
		       pon->pon_base + 0x98044U);
		nnp_pon_gpon_set_sn_alloc_en(pon, allow_sn);
		return;
	}
	if (!nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	writel(get_unaligned_be32(&pon->sn8[0]), pon->pon_base + 0x598d8U);
	writel(get_unaligned_be32(&pon->sn8[4]), pon->pon_base + 0x598dcU);
	for (i = 0; i < 9U; ++i)
		writel(get_unaligned_be32(&pon->regid36[4U * i]),
		       pon->pon_base + 0x59854U + 4U * i);

	nnp_pon_hw_set_sn_alloc_en(pon, !pon->disabled && !pon->emergency_stop);
	nnp_pon_hw_set_state(pon, pon->emergency_stop ? 7U : 1U, 0x3ffU);
	writel(readl(pon->pon_base + 0x58400U) | BIT(0),
	       pon->pon_base + 0x58400U);
	nnp_pon_hw_update_sn_mic(pon);
	nnp_pon_hw_update_reg_mic(pon, 0U);
}

void nnp_pon_stop_laser(struct nnp_pon_ctx *pon)
{
	unsigned long flags;

	if (!pon)
		return;

	pon->disabled = true;
	spin_lock_irqsave(&pon->lock, flags);
	pon->data_tx_enabled = false;
	pon->service_ready = false;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	spin_unlock_irqrestore(&pon->lock, flags);

	if (pon->pon_base) {
		writel(0xffffffffU, pon->pon_base + NNP_PON_TOP_INT_MASK);
		if (pon->mac_initialized) {
			if (pon->pon_mode == NNP_PON_MODE_GPON) {
				nnp_pon_gpon_set_sn_alloc_en(pon, false);
				nnp_pon_gpon_set_tx_enable(pon, false);
			} else if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
				nnp_pon_hw_set_sn_alloc_en(pon, false);
				nnp_pon_hw_set_upstream(pon, false);
				writel(readl(pon->pon_base + 0x58400U) & ~BIT(0),
				       pon->pon_base + 0x58400U);
			} else if (nnp_pon_mode_is_epon(pon->pon_mode)) {
				nnp_pon_epon_set_connect_locked(pon, false);
				pon->epon_silence_until = 0;
				pon->epon_assigned_llid = 0xffffU;
				pon->epon_churning_active = false;
			}
		}
	}
	WRITE_ONCE(pon->mac_initialized, false);
	nnp_pon_set_tx_power(pon, false);
	nnp_pon_release_xgpon_apd(pon);
	nnp_pon_sync_carrier(pon);
	nnp_pon_uapi_notify_state(pon);
}

void nnp_pon_hw_finish_datapath(struct nnp_pon_ctx *pon, u16 primary_gem,
				 bool have_primary)
{
	if (!pon || !pon->pon_base || !pon->mac_initialized)
		return;
	if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
		writel(readl(pon->pon_base + 0x58800U) | 0x0dU,
		       pon->pon_base + 0x58800U);
		nnp_pon_hw_write_dgem(pon, 0x3ffU, 1U);
		nnp_pon_hw_write_dgem(pon, 0x3feU, 1U);
	}
	if (have_primary)
		writel(primary_gem, pon->pon_base + 0x140004U);
}

int nnp_pon_hw_apply_mode(struct nnp_pon_ctx *pon, u8 mode, bool force)
{
	const struct nnp_pon_serdes_desc *desc;
	unsigned long flags;
	unsigned int i;
	bool keep_profile, runtime_reinit, from_epon, pll_guard;
	u8 prev_mode;
	u32 val, saved_mux, saved_cfg0;
	int ret;

	if (!pon || !pon->core || !nnp_pon_mode_is_valid(mode))
		return -EINVAL;

	runtime_reinit = pon->mac_initialized;
	prev_mode = pon->pon_mode;
	from_epon = runtime_reinit && nnp_pon_mode_is_epon(prev_mode);
	WRITE_ONCE(pon->mac_initialized, false);
	writel(0xffffffffU, pon->pon_base + NNP_PON_TOP_INT_MASK);
	if (from_epon) {
		nnp_pon_epon_set_connect_locked(pon, false);
		if (!nnp_pon_mode_is_epon(mode)) {
			nnp_epon_usch_quiesce(pon->core, 0U, false);
			nnp_uopc_configure_for_pon_mode(
				pon->core, false,
				mode == NNP_PON_MODE_XGSPON);
		}
	}
	nnp_pon_clk_enable(pon);

	if (!pon->orig_top_saved) {
		pon->orig_pon_top_20 = readl(pon->pon_base + NNP_PON_TOP_MUX20);
		pon->orig_pon_top_68 = readl(pon->pon_base + NNP_PON_TOP_MUX68);
		pon->orig_pon_top_6c = readl(pon->pon_base + NNP_PON_TOP_MUX6C);
		pon->orig_top_saved = true;
	}

	if (pon->disabled || pon->emergency_stop) {
		nnp_pon_release_xgpon_apd(pon);
	} else if (runtime_reinit) {
		bool prev_aux = nnp_pon_mode_uses_aux_bob(pon, prev_mode);
		bool next_aux = nnp_pon_mode_uses_aux_bob(pon, mode);

		if (prev_aux != next_aux ||
		    (next_aux ? !pon->gpon_i2c_np : !pon->pri_i2c_np))
			nnp_pon_release_xgpon_apd(pon);
		else {
			pon->xgpon_apd_los_since = 0;
			pon->xgpon_apd_dark_logged = false;
		}
	}

	desc = nnp_pon_serdes_lookup(pon->core->is_zx279132, &mode);
	saved_mux = readl(pon->topcrm_base + 0x0cU);
	saved_cfg0 = readl(pon->topcrm_base + 0xc0U);
	keep_profile = !pon->core->is_zx279132 && !runtime_reinit &&
		       !force && !from_epon && mode == NNP_PON_MODE_XGPON &&
		       desc->profile &&
		       (readl(pon->serdes_base + 0xd0U) & BIT(0)) &&
		       (readl(pon->topcrm_base + 0x10U) & GENMASK(5, 4)) == BIT(5) &&
		       (saved_mux & GENMASK(9, 8)) == BIT(9) &&
		       (saved_cfg0 & ~BIT(30)) == desc->pll_cfg0 &&
		       readl(pon->topcrm_base + 0xc4U) == desc->pll_cfg1 &&
		       readl(pon->serdes_base + 0x1cU) == desc->profile[0x1cU / 4U] &&
		       readl(pon->serdes_base + 0x20U) == desc->profile[0x20U / 4U] &&
		       readl(pon->serdes_base + 0x24U) == desc->profile[0x24U / 4U] &&
		       readl(pon->serdes_base + 0x94U) == desc->profile[0x94U / 4U] &&
		       readl(pon->serdes_base + 0xa0U) == desc->profile[0xa0U / 4U];

	pll_guard = !keep_profile;
	if (pll_guard)
		zx279133_cpu_pll_transition_lock();

	if (runtime_reinit || !keep_profile) {
		bool serdes_live = !!(readl(pon->serdes_base + 0xd0U) & BIT(0));

		nnp_pon_set_tx_power(pon, false);
		if (runtime_reinit || serdes_live)
			nnp_pon_serdes_isolate(pon);
		val = readl(pon->pon_base + NNP_PON_TOP_MAC_MODE);
		writel((val & ~0x10fU) | (desc->mac_mode & 0xfU),
		       pon->pon_base + NNP_PON_TOP_MAC_MODE);
		(void)readl(pon->pon_base + NNP_PON_TOP_MAC_MODE);
		if (runtime_reinit || serdes_live)
			msleep(200);
	}

	if (pon->has_aux_gpon_bob)
		nnp_pon_select_aux_mux(pon,
				       nnp_pon_mode_uses_aux_bob(pon, mode));

	ret = nnp_pon_serdes_apply(pon, desc, keep_profile, force);
	if (pll_guard)
		zx279133_cpu_pll_transition_unlock();
	if (ret)
		return ret;

	if (nnp_pon_mode_is_xgmac(mode)) {
		u16 sn_alloc = (mode == NNP_PON_MODE_XGSPON) ? 0x03feU : 0x03ffU;

		writel(readl(pon->pon_base + 0x58000U) | 0x1fU,
		       pon->pon_base + 0x58000U);
		udelay(200);
		writel((readl(pon->pon_base + NNP_PON_TOP_MAC_MODE) & ~0x10fU) |
		       (desc->mac_mode & 0xfU),
		       pon->pon_base + NNP_PON_TOP_MAC_MODE);
		writel((mode == NNP_PON_MODE_XGPON) ? 0x20U : 0x05U,
		       pon->pon_base + 0x5a238U);
		writel((mode == NNP_PON_MODE_XGPON) ? 0x2a86U : 0xaa18U,
		       pon->pon_base + 0x59408U);
		val = (readl(pon->pon_base + 0x58474U) & ~0xfffffU) |
		      sn_alloc | (0x03ffU << 10);
		writel(val, pon->pon_base + 0x58474U);
		writel((readl(pon->pon_base + 0x5800cU) & ~0x601U) | 0x9feU,
		       pon->pon_base + 0x5800cU);
		writel(0x9feU, pon->pon_base + 0x58010U);
		writel(readl(pon->pon_base + 0x5842cU) | BIT(19),
		       pon->pon_base + 0x5842cU);
		writel(readl(pon->pon_base + 0x58400U) | BIT(3) | BIT(5),
		       pon->pon_base + 0x58400U);
		writel((readl(pon->pon_base + 0x59910U) & ~0xffffU) |
		       ((mode == NNP_PON_MODE_XGSPON) ? 0x1301U : 0x1b01U),
		       pon->pon_base + 0x59910U);
		writel(readl(pon->pon_base + 0x59800U) | BIT(4),
		       pon->pon_base + 0x59800U);
		writel(readl(pon->pon_base + 0x5a27cU) | BIT(0),
		       pon->pon_base + 0x5a27cU);
		if (pon->orig_top_saved) {
			writel(pon->orig_pon_top_20,
			       pon->pon_base + NNP_PON_TOP_MUX20);
			writel(pon->orig_pon_top_6c,
			       pon->pon_base + NNP_PON_TOP_MUX6C);
		}
		val = pon->orig_top_saved ? pon->orig_pon_top_68 :
					    readl(pon->pon_base + NNP_PON_TOP_MUX68);
		writel(val & ~0xcU, pon->pon_base + NNP_PON_TOP_MUX68);
		writel(readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + NNP_PON_TOP_CLK_GATE24);
		writel(readl(pon->pon_base + 0x58004U) | BIT(0),
		       pon->pon_base + 0x58004U);
		writel((readl(pon->pon_base + 0x59404U) | BIT(16) | BIT(2)) &
		       ~BIT(17),
		       pon->pon_base + 0x59404U);
		if (pon->core->is_zx279132) {
			val = readl(pon->pon_base + 0x594d4U);
			writel((val & ~0x1fU) |
			       ((mode == NNP_PON_MODE_XGSPON) ? 0x11U : 0x05U),
			       pon->pon_base + 0x594d4U);
		}
		writel((readl(pon->pon_base + 0x59008U) & ~0x3fffU) | 8U,
		       pon->pon_base + 0x59008U);
		writel(readl(pon->pon_base + 0xc0028U) | BIT(0),
		       pon->pon_base + 0xc0028U);
		writel(readl(pon->pon_base + 0x598d4U) | BIT(0),
		       pon->pon_base + 0x598d4U);
		writel(readl(pon->pon_base + 0x84000U) | BIT(16),
		       pon->pon_base + 0x84000U);
		writel(readl(pon->pon_base + 0x59428U) & ~0xfffU,
		       pon->pon_base + 0x59428U);
		for (i = 0; i < 4U; ++i) {
			u32 pb = 0x59880U + i * 0x14U;

			writel(0x00190808U, pon->pon_base + pb + 0x00U);
			writel(0xaaaaaaaaU, pon->pon_base + pb + 0x04U);
			writel(0xaaaaaaaaU, pon->pon_base + pb + 0x08U);
			writel(0xa56679e0U, pon->pon_base + pb + 0x0cU);
			writel(0xa56679e0U, pon->pon_base + pb + 0x10U);
		}
		writel(0U, pon->pon_base + 0x59200U);
		writel(0U, pon->pon_base + 0x59410U);
		pon->hw_eqd = 0U;
	} else if (mode == NNP_PON_MODE_GPON) {
		if (!pon->core->is_zx279132)
			writel(1U, pon->pon_base + 0x80U);
		writel(readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + NNP_PON_TOP_CLK_GATE24);
		writel(readl(pon->pon_base + NNP_PON_TOP_GPON_RAM_INIT) | 0xfU,
		       pon->pon_base + NNP_PON_TOP_GPON_RAM_INIT);
		(void)readl_poll_timeout(
			pon->pon_base + NNP_PON_TOP_GPON_RAM_INIT,
			val, !(val & 0xfU), 10, 10000);
		val = readl(pon->pon_base + 0x84000U);
		val = (val & ~(GENMASK(10, 8) | GENMASK(6, 4))) |
		      (5U << 8) | (2U << 4) | BIT(16) | BIT(1) | BIT(0);
		writel(val, pon->pon_base + 0x84000U);
		writel((readl(pon->pon_base + 0x84024U) & ~0xfU) | BIT(3),
		       pon->pon_base + 0x84024U);
		nnp_pon_gpon_set_tx_enable(pon, false);
		writel(0U, pon->pon_base + 0x84094U);

		/* Enable GPON RX path, MTU=2000 & PLI slice 0x190 */
		writel(BIT(0), pon->pon_base + 0x90000U);
		writel((readl(pon->pon_base + 0x90004U) & ~0x3fffU) | 2000U,
		       pon->pon_base + 0x90004U);
		writel((readl(pon->pon_base + 0x90008U) & ~0x3fffU) | 2000U,
		       pon->pon_base + 0x90008U);
		writel((readl(pon->pon_base + NNP_PON_TOP_MUX20) & ~0x7ffU) | 0x190U,
		       pon->pon_base + NNP_PON_TOP_MUX20);
		writel((readl(pon->pon_base + 0x9c414U) & ~0xfffU) | 0x190U,
		       pon->pon_base + 0x9c414U);
		writel(readl(pon->pon_base + 0x80008U) & ~BIT(0),
		       pon->pon_base + 0x80008U);
		writel(readl(pon->pon_base + NNP_PON_TOP_MUX68) | BIT(15),
		       pon->pon_base + NNP_PON_TOP_MUX68);

		writel((0xffU << 16) | 1U, pon->pon_base + 0x94000U);
		writel(0x15deU, pon->pon_base + 0x94010U);
		writel(0U, pon->pon_base + 0x94014U);
		writel(0U, pon->pon_base + 0x94024U);
		writel(readl(pon->pon_base + 0x94018U) | BIT(4),
		       pon->pon_base + 0x94018U);
		writel(readl(pon->pon_base + 0x94034U) | BIT(16),
		       pon->pon_base + 0x94034U);

		writel(get_random_u32_below(0xe9U), pon->pon_base + 0x94004U);
		writel(1U, pon->pon_base + 0x94008U);
		nnp_pon_gpon_reset_preamble_defaults(pon);
		nnp_pon_gpon_apply_preamble(pon, 1U);

		writel(0U, pon->pon_base + 0x9407cU);
		for (i = 0; i <= 20U; ++i)
			writel(0U, pon->pon_base + 0x94080U + i * 4U);
		for (i = 0; i < 8U; ++i) {
			u32 bw = 0U;
			unsigned int s;

			for (s = 0; s < 5U; ++s)
				bw |= 0x28U << (s * 6U);
			writel(bw, pon->pon_base + 0x94180U + i * 4U);
		}
		for (i = 0; i < 4096U; ++i)
			writel(0U, pon->pon_base + 0x8c000U + i * 4U);

		if (!pon->core->is_zx279132) {
			val = readl(pon->pon_base + 0x980ecU);
			if (pon->has_aux_gpon_bob && !pon->gpon_ben_polarity_high)
				val &= ~BIT(0);
			else
				val |= BIT(0);
			writel(val, pon->pon_base + 0x980ecU);
		}
		writel(0x010U, pon->pon_base + 0x80004U);
		writel(0x1ffU, pon->pon_base + 0x80000U);
		pon->hw_eqd = 0U;
	} else if (nnp_pon_mode_is_epon(mode)) {
		nnp_pon_epon_hw_init_locked(pon, mode);
	} else {
		writel(readl(pon->pon_base + NNP_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + NNP_PON_TOP_CLK_GATE24);
	}

	if (pon->core && pon->core->nppt_base) {
		void __iomem *nppt = pon->core->nppt_base;
		u32 r7c = readl(nppt + 0x2007cU);

		if (nnp_pon_mode_is_epon(mode)) {
			writel(0x00010000U, nppt + 0x08068U);
			writel(0x00030002U, nppt + 0x0806cU);
			writel((readl(nppt + 0x20078U) & ~0x3fffU) | 2001U,
			       nppt + 0x20078U);
			writel(r7c | BIT(0), nppt + 0x2007cU);
			writel((mode == NNP_PON_MODE_10GEPON_SYM) ? 1U : 0U,
			       nppt + 0x20080U);
			nnp_uopc_configure_for_pon_mode(
				pon->core, true,
				mode == NNP_PON_MODE_10GEPON_SYM);
			nnp_epon_usch_quiesce(pon->core, 0U, false);
		} else {
			writel(r7c & ~BIT(0), nppt + 0x2007cU);
			writel(0U, nppt + 0x20080U);
		}
	}

	if (runtime_reinit || !keep_profile)
		msleep(200);
	nnp_pon_serdes_unlock(pon);

	spin_lock_irqsave(&pon->lock, flags);
	pon->pon_mode = mode;
	pon->core->pon_is_epon = nnp_pon_mode_is_epon(mode);
	nnp_pon_ploam_fsm_init(&pon->ploam_fsm, mode);
	nnp_pon_ploam_set_credentials(&pon->ploam_fsm, pon->sn8,
				      pon->regid36, pon->pon_tag8);
	nnp_pon_omci_sec_init(&pon->omci_sec, mode);
	(void)nnp_pon_omci_sec_install_ik(&pon->omci_sec,
					  pon->ploam_fsm.pri_keys.omci_ik,
					  NNP_PON_IK_IMMEDIATE);
	pon->onu_state = nnp_pon_mode_is_epon(mode) ? 1U :
			 pon->ploam_fsm.onu_state;
	pon->onu_id = nnp_pon_mode_is_epon(mode) ? 0x3ffU :
		      pon->ploam_fsm.onu_id;
	pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
	pon->gpon_omcc_port = 0xffffU;
	pon->omci_configured_onu_id = 0xffffU;
	bitmap_zero(pon->gpon_aes_ports, 4096);
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	pon->data_tx_enabled = false;
	pon->service_ready = false;
	pon->emergency_stop = false;
	pon->active_tx_path = 0U;
	pon->o5_5949c_primed = false;
	pon->tx_power_configured = false;
	pon->aux_gpon_tx_synced = false;
	WRITE_ONCE(pon->mac_initialized, true);
	spin_unlock_irqrestore(&pon->lock, flags);
	nnp_pon_sync_carrier(pon);

	if (nnp_pon_mode_is_xgmac(mode)) {
		nnp_pon_hw_apply_credentials(pon);
		if (!pon->disabled)
			writel(~(u32)BIT(7), pon->pon_base + NNP_PON_TOP_INT_MASK);
	} else if (mode == NNP_PON_MODE_GPON) {
		nnp_pon_hw_apply_credentials(pon);
		if (!pon->disabled)
			writel(~(u32)BIT(0), pon->pon_base + NNP_PON_TOP_INT_MASK);
	} else if (nnp_pon_mode_is_epon(mode)) {
		pon->epon_recov_stage = 0U;
		pon->epon_recov_paused = false;
		nnp_pon_hw_apply_credentials(pon);
		if (!pon->disabled && !pon->emergency_stop) {
			nnp_pon_set_tx_power(pon, true);
			if (!pon->defer_tx_until_configured ||
			    nnp_pon_activation_allowed(pon))
				nnp_pon_epon_set_connect_locked(pon, true);
		}
		nnp_pon_epon_apply_irq_mask(pon);
	}
	if (!pon->disabled && !pon->emergency_stop) {
		if (mode == NNP_PON_MODE_GPON && nnp_pon_activation_allowed(pon))
			nnp_pon_gpon_set_tx_enable(pon, true);
		nnp_pon_set_tx_power(pon, true);
	}

	dev_info(pon->dev,
		 "pon: init mode=%s seq=%s pll=%#x rx=%#x\n",
		 nnp_pon_mode_name(mode),
		 pon->serdes_seq_tag ? pon->serdes_seq_tag : "-",
		 readl(pon->serdes_base + 0xd0U),
		 readl(pon->serdes_base + 0xe4U));
	nnp_pon_sync_carrier(pon);
	return 0;
}

static void nnp_pon_poll_xgmac_locked(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	u8 ds48[48], rand16[16];
	u32 rx_stat;
	int budget = 16;

	if (!pon->mac_initialized || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	rx_stat = readl(pon->serdes_base + 0xe4U);
	nnp_pon_check_xgpon_apd(pon, rx_stat);

	{
		u32 st10 = readl(pon->pon_base + 0x58010U);

		if (st10) {
			writel(st10, pon->pon_base + 0x58010U);
			if (st10 & BIT(3))
				pon->sn_burst_tx_cnt++;
		}
	}

	/* 200ms O5 `0x5949c` RX stall watchdog recovery */
	if (pon->ploam_fsm.onu_state == 5U &&
	    time_after_eq(jiffies, pon->next_o5_wd_jiffies)) {
		u32 cur = readl(pon->pon_base + 0x5949cU);

		pon->next_o5_wd_jiffies = jiffies + msecs_to_jiffies(200);
		if (pon->o5_5949c_primed && cur == pon->o5_last_5949c) {
			u32 up_v = readl(pon->pon_base + 0x59800U);
			u32 dn_v = readl(pon->pon_base + 0x58400U);

			writel(up_v & ~BIT(1), pon->pon_base + 0x59800U);
			writel(up_v | BIT(1), pon->pon_base + 0x59800U);
			writel(dn_v & ~BIT(0), pon->pon_base + 0x58400U);
			writel(dn_v | BIT(0), pon->pon_base + 0x58400U);
			pon->o5_stall_recoveries++;
		}
		pon->o5_last_5949c = cur;
		pon->o5_5949c_primed = true;
	}

	if (pon->ploam_fsm.onu_state == 1U && !pon->disabled &&
	    !pon->emergency_stop) {
		writel(readl(pon->pon_base + 0x58400U) | BIT(0),
		       pon->pon_base + 0x58400U);
		pon->ploam_fsm.onu_state = 3U;
		spin_lock_irqsave(&pon->lock, flags);
		pon->onu_state = 3U;
		pon->onu_id = 0x3ffU;
		spin_unlock_irqrestore(&pon->lock, flags);
		nnp_pon_hw_set_state(pon, 3U, 0x3ffU);
		nnp_pon_hw_update_sn_mic(pon);
		nnp_pon_set_tx_power(pon, true);
		nnp_pon_hw_set_upstream(pon, true);
		nnp_pon_hw_set_sn_alloc_en(pon, true);
		nnp_pon_sync_carrier(pon);
		nnp_pon_uapi_notify_state(pon);
	} else if (pon->ploam_fsm.onu_state == 3U && !pon->disabled &&
		   !pon->emergency_stop) {
		if (!(readl(pon->pon_base + 0x59800U) & BIT(1)) ||
		    !(readl(pon->pon_base + 0x594b4U) & BIT(30)) ||
		    !pon->tx_laser_enabled) {
			nnp_pon_hw_update_sn_mic(pon);
			nnp_pon_set_tx_power(pon, true);
			nnp_pon_hw_set_upstream(pon, true);
			nnp_pon_hw_set_sn_alloc_en(pon, true);
		}
	}

	while (budget-- > 0) {
		unsigned int i;
		u32 act;
		u8 prev_st;

		if (!(readl(pon->pon_base + 0x5851cU) & BIT(0)))
			break;
		for (i = 0; i < 12U; ++i)
			put_unaligned_be32(
				readl(pon->pon_base + 0x58520U + 4U * i),
				&ds48[4U * i]);
		writel(0U, pon->pon_base + 0x5851cU);
		pon->ploam_rx_cnt++;

		if (ds48[2] == NNP_PON_PLOAM_DS_BURST_PROF) {
			u16 prof_onu = (u16)((((u16)ds48[0] << 8) |
					      ds48[1]) & 0x3ffU);

			/*
			 * Only apply profiles addressed to this ONU (or
			 * broadcast); a unicast profile for another ONU must
			 * not overwrite our PON tag / derived keys.
			 */
			if (prof_onu == NNP_PON_ONU_ID_BROADCAST_XGP ||
			    prof_onu == NNP_PON_ONU_ID_BROADCAST_XGS ||
			    prof_onu == pon->ploam_fsm.onu_id) {
				nnp_pon_hw_set_profile(pon, ds48);
				if (pon->ploam_fsm.onu_state <= 3U)
					nnp_pon_hw_update_sn_mic(pon);
			}
		}
		if (ds48[2] == NNP_PON_PLOAM_DS_KEY_CONTROL)
			get_random_bytes(rand16, sizeof(rand16));

		prev_st = pon->ploam_fsm.onu_state;
		if (nnp_pon_ploam_process_ds48(&pon->ploam_fsm, ds48,
					       rand16, &pon->ploam_out) != 0)
			continue;

		act = pon->ploam_out.hw_actions;
		if (act & NNP_PON_ACT_PROG_ONUID_OMCC) {
			u16 nid = pon->ploam_fsm.onu_id;

			if (pon->onu_id < NNP_PON_ONU_ID_BROADCAST_XGS &&
			    pon->onu_id != nid)
				nnp_pon_clear_stale_data_hw(pon);
			pon->onu_id = nid;
			nnp_pon_hw_update_reg_mic(pon, 0U);
			nnp_pon_hw_update_ack_mic(pon, 0U);
			(void)nnp_pon_provision_tcont(pon, 0U, nid, true);
			nnp_pon_hw_write_dgem(pon, nid, 2U);
			nnp_pon_hw_write_ugem(pon, nid, false);
			writel(nid, pon->pon_base + 0x59200U);
			nnp_pon_hw_set_sn_alloc_en(pon, false);
			nnp_pon_hw_set_state(pon, pon->ploam_fsm.onu_state, nid);
			dev_info(pon->dev, "pon: O%u onu_id=%u\n",
				 pon->ploam_fsm.onu_state, nid);
		}
		if (act & NNP_PON_ACT_PROG_TCONT) {
			(void)nnp_pon_provision_tcont(
				pon, pon->ploam_out.tcont_slot,
				pon->ploam_out.tcont_alloc_id,
				pon->ploam_out.tcont_enable != 0U);
		}
		if (act & NNP_PON_ACT_PROG_EQD) {
			u32 raw_eqd = get_unaligned_be32(&ds48[5]);

			nnp_pon_hw_set_eqd(pon, raw_eqd, ds48[4]);
			nnp_pon_hw_update_ack_mic(pon, ds48[3]);
			if (prev_st != 5U && pon->ploam_fsm.onu_state == 5U) {
				pon->onu_id = pon->ploam_fsm.onu_id;
				nnp_pon_hw_init_omci_fifo(pon);
				nnp_pon_hw_set_state(pon, 5U, pon->onu_id);
				dev_info(pon->dev,
					 "pon: O5 onu_id=%u eqd=%u\n",
					 pon->onu_id, pon->hw_eqd);
			}
		}
		if (act & NNP_PON_ACT_PROG_UC_KEY)
			nnp_pon_hw_write_uc_and_ugem_key(
				pon, pon->ploam_out.uc_key_idx,
				pon->ploam_out.uc_key16);
		if (act & NNP_PON_ACT_EMERGENCY_STOP) {
			pon->emergency_stop = true;
			nnp_pon_set_tx_power(pon, false);
			nnp_pon_hw_set_sn_alloc_en(pon, false);
			nnp_pon_hw_set_state(pon, 7U, 0x3ffU);
		}
		if (act & NNP_PON_ACT_RESET_TO_O1) {
			nnp_pon_clear_stale_data_hw(pon);
			writel(0U, pon->pon_base + 0x59200U);
			writel(0U, pon->pon_base + 0x59410U);
			pon->hw_eqd = 0U;
			nnp_pon_hw_set_state(pon, 1U, 0x3ffU);
			nnp_pon_hw_set_sn_alloc_en(pon, !pon->emergency_stop);
		}
		if (act & NNP_PON_ACT_SEND_PLOAM) {
			if (pon->ploam_out.tx_ploam48[2] == 0x02U)
				nnp_pon_hw_update_reg_mic(pon, ds48[3]);
			else if (pon->ploam_out.tx_ploam48[2] == 0x09U)
				nnp_pon_hw_update_ack_mic(pon, ds48[3]);
			nnp_pon_hw_send_ploam48(pon, pon->ploam_out.tx_ploam48);
		}

		{
			bool state_changed = false;

			spin_lock_irqsave(&pon->lock, flags);
			if (pon->onu_state != pon->ploam_fsm.onu_state ||
			    pon->onu_id != pon->ploam_fsm.onu_id)
				state_changed = true;
			pon->onu_state = pon->ploam_fsm.onu_state;
			pon->onu_id = pon->ploam_fsm.onu_id;
			if (act & NNP_PON_ACT_PROG_ONUID_OMCC)
				pon->omcc_gem_id = pon->ploam_fsm.onu_id;
			if (act & NNP_PON_ACT_EMERGENCY_STOP)
				pon->disable_sn_cnt++;
			if (act & NNP_PON_ACT_RESET_TO_O1) {
				pon->deactivate_cnt++;
				pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
				pon->data_tx_enabled = false;
				pon->service_ready = false;
				pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
				state_changed = true;
			}
			spin_unlock_irqrestore(&pon->lock, flags);
			nnp_pon_sync_carrier(pon);
			if (state_changed)
				nnp_pon_uapi_notify_state(pon);
		}
	}
}

static void nnp_pon_gpon_send_ploam_rep(struct nnp_pon_ctx *pon,
					 u8 onu_id, u8 msg_id,
					 const u8 content[10], u8 repeat)
{
	u32 rep = clamp_t(u32, repeat, 1U, 3U);
	u32 w0, w1, w2;
	int i;

	for (i = 0; i < 50; ++i) {
		if (!readl(pon->pon_base + 0x98048U))
			break;
		udelay(5);
	}
	if (readl(pon->pon_base + 0x98048U))
		return;

	w0 = ((u32)onu_id << 24) | ((u32)msg_id << 16) |
	     ((u32)content[0] << 8) | content[1];
	w1 = get_unaligned_be32(&content[2]);
	w2 = get_unaligned_be32(&content[6]);
	/* Trigger GPON PLOAM TX: 0x98058 = (repeat << 16) | 3 */
	writel((rep << 16) | 0x3U, pon->pon_base + 0x98058U);
	writel(w0, pon->pon_base + 0x9804cU);
	writel(w1, pon->pon_base + 0x98050U);
	writel(w2, pon->pon_base + 0x98054U);
	writel(1U, pon->pon_base + 0x98048U);
	pon->ploam_tx_cnt += rep;
}

static void nnp_pon_gpon_send_ack(struct nnp_pon_ctx *pon, u8 dst_id,
				   u8 dm_id, const u8 content[10])
{
	u8 ack[10];

	if (pon->onu_id >= 0xfeU)
		return;
	ack[0] = dm_id;
	ack[1] = dst_id;
	ack[2] = dm_id;
	memcpy(&ack[3], content, 7);
	nnp_pon_gpon_send_ploam_rep(pon, (u8)pon->onu_id, 0x09U, ack, 1U);
}

static void nnp_pon_gpon_fill_password(const struct nnp_pon_ctx *pon, u8 pwd[10])
{
	const char *src = pon->regid_str[0] ? pon->regid_str : pon->loid_pwd;
	size_t len = strlen(src);
	bool is_hex = false;

	memset(pwd, 0, 10);
	if (!len)
		return;

	if (strstarts(src, "0x") || strstarts(src, "0X")) {
		src += 2;
		len -= 2;
		is_hex = true;
	} else if ((len == 20U || len == 72U) &&
		   strspn(src, "0123456789abcdefABCDEF") == len) {
		is_hex = true;
	}

	if (is_hex) {
		size_t pairs = min_t(size_t, len / 2U, 10U);
		size_t k;

		for (k = 0; k < pairs; ++k) {
			int hi = hex_to_bin(src[k * 2U]);
			int lo = hex_to_bin(src[k * 2U + 1U]);

			pwd[k] = (u8)(((hi > 0 ? hi : 0) << 4) |
				      (lo > 0 ? lo : 0));
		}
	} else {
		memcpy(pwd, src, min_t(size_t, len, 10U));
	}
}

static void nnp_pon_gpon_set_eqd(struct nnp_pon_ctx *pon, u32 eqd)
{
	u32 bytes = (eqd >> 3) & 0xfffffU;
	u32 frames = bytes / 19440U;
	u32 byte_rem = bytes % 19440U;
	u32 bit_rem = eqd & 0x7U;
	u32 reg = ((bit_rem & 0x7U) << 21) | ((frames & 0x1fU) << 16) |
		  (byte_rem & 0xffffU);

	pon->hw_eqd = eqd;
	pon->ploam_fsm.eqd = eqd;
	writel(reg, pon->pon_base + 0x94014U);
}

static bool nnp_pon_gem_in_uapi_flows(const struct nnp_pon_ctx *pon, u16 gem_id)
{
	u16 i;

	for (i = 0; i < pon->flow_count; ++i) {
		if (pon->uapi_flows[i].gem_id == gem_id)
			return true;
	}
	return false;
}

static void nnp_pon_gpon_set_state_locked(struct nnp_pon_ctx *pon,
					   u8 state, u16 onu_id)
{
	unsigned long flags;
	bool changed;

	spin_lock_irqsave(&pon->lock, flags);
	changed = (pon->onu_state != state || pon->onu_id != onu_id);
	pon->onu_state = state;
	pon->onu_id = onu_id;
	pon->ploam_fsm.onu_state = state;
	pon->ploam_fsm.onu_id = onu_id;
	spin_unlock_irqrestore(&pon->lock, flags);

	nnp_pon_hw_set_state(pon, state, onu_id);
	nnp_pon_sync_carrier(pon);
	if (changed)
		nnp_pon_uapi_notify_state(pon);
}

static void nnp_pon_gpon_reset_activation_locked(struct nnp_pon_ctx *pon)
{
	unsigned long flags;
	u16 old_omcc = nnp_pon_gpon_get_omcc_port(pon);
	bool allow_sn;

	if (!pon->defer_tx_until_configured || pon->tx_laser_enabled)
		nnp_pon_set_tx_power(pon, !pon->disabled && !pon->emergency_stop);

	nnp_pon_gpon_reset_preamble_defaults(pon);
	if (old_omcc < 4096U) {
		nnp_pon_hw_write_dgem(pon, old_omcc, 0U);
		nnp_pon_hw_write_ugem(pon, old_omcc, false);
	}
	if (pon->onu_id < 0xfeU && pon->onu_id != old_omcc) {
		nnp_pon_hw_write_dgem(pon, pon->onu_id, 0U);
		nnp_pon_hw_write_ugem(pon, pon->onu_id, false);
	}
	nnp_pon_clear_stale_data_hw(pon);

	spin_lock_irqsave(&pon->lock, flags);
	pon->gpon_omcc_port = 0xffffU;
	pon->omci_configured_onu_id = 0xffffU;
	pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
	bitmap_zero(pon->gpon_aes_ports, 4096);
	pon->data_tx_enabled = false;
	pon->service_ready = false;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	pon->hw_eqd = 0U;
	pon->ploam_fsm.eqd = 0U;
	spin_unlock_irqrestore(&pon->lock, flags);

	allow_sn = !pon->disabled && !pon->emergency_stop &&
		   nnp_pon_activation_allowed(pon) && !!pon->sn_str[0];
	/* Keep GPON RX GEM enabled (BIT(0)), clear OMCI GEM ID [31:20] */
	writel(BIT(0), pon->pon_base + 0x90000U);
	writel(0x15deU, pon->pon_base + 0x94010U);
	writel(0U, pon->pon_base + 0x94014U);
	writel(0U, pon->pon_base + 0x94024U);
	writel(get_random_u32_below(0xe9U), pon->pon_base + 0x94004U);
	writel(1U, pon->pon_base + 0x94008U);
	writel(1U, pon->pon_base + 0x980e4U);
	nnp_pon_gpon_set_sn_alloc_en(pon, allow_sn);
	if (pon->disabled || pon->emergency_stop ||
	    !nnp_pon_activation_allowed(pon))
		nnp_pon_gpon_set_tx_enable(pon, false);

	nnp_pon_gpon_set_state_locked(pon, pon->emergency_stop ? 7U : 1U, 0x3ffU);
}

static void nnp_pon_poll_gpon_locked(struct nnp_pon_ctx *pon)
{
	u32 rx_stat, gpon_irq, gpon_rx_st, reg94000;
	bool opt_ok, gpon_sync;
	u8 hw_state;
	u16 hw_id;
	int budget = 16;

	if (!pon->mac_initialized || pon->pon_mode != NNP_PON_MODE_GPON ||
	    !pon->pon_base || !pon->serdes_base)
		return;

	rx_stat = readl(pon->serdes_base + 0xe4U);
	opt_ok = (rx_stat & (BIT(1) | BIT(0))) == BIT(1);
	gpon_irq = readl(pon->pon_base + 0x80000U) & 0x1ffU;
	gpon_rx_st = readl(pon->pon_base + 0x84014U);
	/* GPON RX status register: 0x84014 BIT(4) == 1 indicates RX LOF */
	gpon_sync = opt_ok && !(gpon_rx_st & BIT(4));

	if (gpon_irq)
		writel(gpon_irq, pon->pon_base + 0x80000U);
	if (!gpon_sync) {
		if (pon->onu_state > 1U && !pon->emergency_stop)
			nnp_pon_gpon_reset_activation_locked(pon);
		nnp_pon_check_xgpon_apd(pon, rx_stat);
		return;
	}
	if (pon->xgpon_apd_high && pon->xgpon_apd_dark_logged)
		dev_info(pon->dev,
			 "pon: GPON APD boost -> active-high (downstream sync)\n");
	pon->xgpon_apd_los_since = 0;
	pon->xgpon_apd_dark_logged = false;
	if (pon->onu_state == 1U && !pon->emergency_stop)
		nnp_pon_gpon_set_state_locked(pon, 2U, 0x3ffU);

	while (budget-- > 0 && (readl(pon->pon_base + 0x84094U) & 0x3U)) {
		u32 w0 = readl(pon->pon_base + 0x84084U);
		u32 w1 = readl(pon->pon_base + 0x84088U);
		u32 w2 = readl(pon->pon_base + 0x8408cU);
		u8 dst_id = (u8)(w0 >> 24);
		u8 msg_id = (u8)((w0 >> 16) & 0xffU);
		u8 content[10];

		writel(0U, pon->pon_base + 0x84094U);
		pon->ploam_rx_cnt++;
		if (dst_id != 0xffU &&
		    (pon->onu_id >= 0xfeU || dst_id != pon->onu_id))
			continue;

		content[0] = (u8)((w0 >> 8) & 0xffU);
		content[1] = (u8)(w0 & 0xffU);
		put_unaligned_be32(w1, &content[2]);
		put_unaligned_be32(w2, &content[6]);

		switch (msg_id) {
		case 0x01: { /* Upstream_Overhead (O2 only) */
			u32 guard_bytes, t1_bytes, t2_bytes, sum;
			u8 def_t3, flags_b;

			if (pon->onu_state != 2U || pon->emergency_stop)
				break;
			guard_bytes = min_t(u32, content[0], 64U) >> 3;
			t1_bytes = (u32)content[1] >> 3;
			t2_bytes = (u32)content[2] >> 3;
			sum = t1_bytes + t2_bytes + guard_bytes + 3U;
			def_t3 = (sum <= 12U) ? (u8)(12U - sum) : 0U;
			flags_b = content[7];

			pon->gpon_guard_bits = content[0];
			pon->gpon_t1_bits = content[1];
			pon->gpon_t2_bits = content[2];
			pon->gpon_t3_pat = content[3];
			pon->gpon_delim = ((u32)content[4] << 16) |
					  ((u32)content[5] << 8) |
					  (u32)content[6];
			pon->gpon_delim_len = 3U;
			pon->gpon_t3_sync_bytes = def_t3;
			pon->gpon_t3_oper_bytes = def_t3;
			if ((flags_b & 0x3U) != 0x3U) {
				u32 pwr = readl(pon->pon_base + 0x98064U);

				writel((pwr & ~0x3U) | (flags_b & 0x3U),
				       pon->pon_base + 0x98064U);
			}
			if (flags_b & BIT(5)) {
				u32 pre_bytes =
					(u32)get_unaligned_be16(&content[8]) << 5;
				u32 pre_frames = pre_bytes / 19440U;
				u32 pre_rem = pre_bytes % 19440U;

				writel(((pre_frames & 0x1fU) << 16) |
				       (pre_rem & 0xffffU),
				       pon->pon_base + 0x94024U);
			} else {
				writel(0U, pon->pon_base + 0x94024U);
			}
			writel(get_random_u32_below(0xe9U),
			       pon->pon_base + 0x94004U);
			writel(1U, pon->pon_base + 0x94008U);
			writel(0x15deU, pon->pon_base + 0x94010U);
			nnp_pon_gpon_set_state_locked(pon, 3U, 0x3ffU);
			break;
		}
		case 0x03: /* Assign_ONU-ID (O3 only) */
			if (pon->onu_state == 3U && pon->sn_str[0] &&
			    content[0] < 0xfeU &&
			    !memcmp(&content[1], pon->sn8, 8)) {
				u16 new_id = content[0];
				u16 old_omcc = nnp_pon_gpon_get_omcc_port(pon);
				unsigned long flags;

				nnp_pon_gpon_set_sn_alloc_en(pon, false);
				if (old_omcc < 4096U && old_omcc != new_id &&
				    !nnp_pon_gem_in_uapi_flows(pon, old_omcc)) {
					nnp_pon_hw_write_dgem(pon, old_omcc, 0U);
					nnp_pon_hw_write_ugem(pon, old_omcc, false);
				}
				spin_lock_irqsave(&pon->lock, flags);
				pon->gpon_omcc_port = new_id;
				pon->omcc_gem_id = new_id;
				spin_unlock_irqrestore(&pon->lock, flags);
				writel(((u32)new_id << 20) | BIT(0),
				       pon->pon_base + 0x90000U);
				nnp_pon_hw_write_tcont(pon, 0U, new_id, true);
				nnp_pon_hw_write_dgem(pon, new_id, 2U);
				nnp_pon_hw_write_ugem(pon, new_id, false);
				writel(new_id, pon->pon_base + 0x140008U);
				nnp_pon_clear_stale_data_hw(pon);
				nnp_pon_gpon_set_state_locked(pon, 4U, new_id);
			}
			break;
		case 0x04: /* Ranging_Time */
			if (pon->onu_id < 0xfeU && !(content[0] & 0x01U)) {
				nnp_pon_gpon_set_eqd(
					pon, get_unaligned_be32(&content[1]));
				if (pon->onu_state != 5U) {
					nnp_pon_gpon_set_state_locked(
						pon, 5U, pon->onu_id);
					nnp_pon_hw_init_omci_fifo(pon);
				}
			}
			break;
		case 0x05: /* Deactivate_ONU-ID */
			pon->deactivate_cnt++;
			nnp_pon_gpon_reset_activation_locked(pon);
			break;
		case 0x06: { /* Disable_Serial_Number */
			bool own_sn = pon->sn_str[0] &&
				      !memcmp(&content[1], pon->sn8, 8);

			if (content[0] == 0xffU && own_sn) {
				pon->disable_sn_cnt++;
				pon->emergency_stop = true;
				nnp_pon_gpon_set_tx_enable(pon, false);
				nnp_pon_set_tx_power(pon, false);
				nnp_pon_gpon_reset_activation_locked(pon);
			} else if (pon->emergency_stop &&
				   (content[0] == 0x0fU ||
				    (content[0] == 0x00U && own_sn))) {
				pon->emergency_stop = false;
				if (!pon->disabled) {
					nnp_pon_gpon_set_tx_enable(pon, true);
					nnp_pon_set_tx_power(pon, true);
				}
				nnp_pon_gpon_reset_activation_locked(pon);
			}
			break;
		}
		case 0x08: /* Encrypted_Port-ID */
			if (pon->onu_state == 5U && (content[0] & BIT(1))) {
				bool aes_en = !!(content[0] & BIT(0));
				u16 port_id = ((u16)content[1] << 4) |
					      (content[2] >> 4);
				u32 cur;

				if (port_id < 4096U) {
					if (aes_en)
						__set_bit(port_id, pon->gpon_aes_ports);
					else
						__clear_bit(port_id, pon->gpon_aes_ports);
					cur = readl(pon->pon_base + 0x8c000U +
						    4U * port_id);
					if (cur & BIT(0))
						writel((cur & ~BIT(1)) |
						       (aes_en ? BIT(1) : 0U),
						       pon->pon_base + 0x8c000U +
						       4U * port_id);
				}
				nnp_pon_gpon_send_ack(pon, dst_id, msg_id,
						      content);
			}
			break;
		case 0x09: /* Request_Password */
			if (pon->onu_state == 5U && pon->onu_id < 0xfeU) {
				u8 pwd[10];

				nnp_pon_gpon_fill_password(pon, pwd);
				nnp_pon_gpon_send_ploam_rep(
					pon, (u8)pon->onu_id, 0x02U, pwd, 3U);
				memzero_explicit(pwd, sizeof(pwd));
			}
			break;
		case 0x0a: { /* Assign_Alloc-ID */
			u16 alloc_id = ((u16)content[0] << 4) |
				       (content[1] >> 4);
			u8 alloc_type = content[2];
			unsigned int s;

			if (pon->onu_state != 5U)
				break;
			if (alloc_type != 1U && alloc_type != 0xffU)
				break;
			if (alloc_id != pon->onu_id && alloc_id < 0xff0U) {
				if (alloc_type == 0xffU) {
					for (s = 0; s < NNP_PON_MAX_UOPC_DATA_TCONTS; ++s) {
						if (pon->ploam_fsm.data_alloc_ids[s] ==
						    alloc_id) {
							pon->ploam_fsm.data_alloc_ids[s] = 0U;
							(void)nnp_pon_provision_tcont(
								pon, (u8)(s + 1U),
								0U, false);
						}
					}
				} else {
					unsigned int free_s =
						NNP_PON_MAX_UOPC_DATA_TCONTS;
					bool exists = false;

					for (s = 0; s < NNP_PON_MAX_UOPC_DATA_TCONTS; ++s) {
						if (pon->ploam_fsm.data_alloc_ids[s] ==
						    alloc_id) {
							exists = true;
							break;
						}
						if (free_s == NNP_PON_MAX_UOPC_DATA_TCONTS &&
						    !pon->ploam_fsm.data_alloc_ids[s])
							free_s = s;
					}
					if (!exists &&
					    free_s < NNP_PON_MAX_UOPC_DATA_TCONTS) {
						pon->ploam_fsm.data_alloc_ids[free_s] =
							alloc_id;
						(void)nnp_pon_provision_tcont(
							pon, (u8)(free_s + 1U),
							alloc_id, true);
					}
				}
			}
			nnp_pon_gpon_send_ack(pon, dst_id, msg_id, content);
			break;
		}
		case 0x0c: /* POPUP */
			if (pon->onu_state == 6U) {
				writel(readl(pon->pon_base + NNP_PON_GPON_TX_CTRL) &
				       ~BIT(1),
				       pon->pon_base + NNP_PON_GPON_TX_CTRL);
				if (dst_id == 0xffU) {
					if (pon->onu_id < 0xfeU)
						nnp_pon_gpon_set_state_locked(
							pon, 4U, pon->onu_id);
				} else if (pon->onu_id < 0xfeU &&
					   dst_id == pon->onu_id) {
					nnp_pon_gpon_set_state_locked(
						pon, 5U, pon->onu_id);
					nnp_pon_hw_init_omci_fifo(pon);
				}
			}
			break;
		case 0x0d: /* Request_Key */
			if (pon->onu_id < 0xfeU) {
				u8 frag0[10], frag1[10];
				unsigned int k;

				pon->gpon_key_index++;
				get_random_bytes(pon->gpon_aes_key,
						 sizeof(pon->gpon_aes_key));
				for (k = 0; k < 4U; ++k) {
					u32 kw = get_unaligned_be32(
						&pon->gpon_aes_key[k * 4U]);

					writel(kw, pon->pon_base + 0x9c038U + k * 4U);
					writel(kw, pon->pon_base + 0x880d0U + k * 4U);
				}
				writel(readl(pon->pon_base + 0x9c020U) | BIT(30),
				       pon->pon_base + 0x9c020U);
				frag0[0] = pon->gpon_key_index;
				frag0[1] = 0U;
				memcpy(&frag0[2], &pon->gpon_aes_key[0], 8);
				frag1[0] = pon->gpon_key_index;
				frag1[1] = 1U;
				memcpy(&frag1[2], &pon->gpon_aes_key[8], 8);
				for (k = 0; k < 3U; ++k) {
					nnp_pon_gpon_send_ploam_rep(
						pon, (u8)pon->onu_id, 0x05U,
						frag0, 1U);
					nnp_pon_gpon_send_ploam_rep(
						pon, (u8)pon->onu_id, 0x05U,
						frag1, 1U);
				}
				memzero_explicit(frag0, sizeof(frag0));
				memzero_explicit(frag1, sizeof(frag1));
			}
			break;
		case 0x0e: { /* Configure_Port-ID (OMCC Port-ID) */
			bool act = !!(content[0] & 0x01U);
			u16 port_id = ((u16)content[1] << 4) | (content[2] >> 4);
			u16 old_omcc = nnp_pon_gpon_get_omcc_port(pon);
			unsigned long flags;

			nnp_pon_gpon_send_ack(pon, dst_id, msg_id, content);
			if (old_omcc < 4096U && (!act || old_omcc != port_id) &&
			    !nnp_pon_gem_in_uapi_flows(pon, old_omcc)) {
				nnp_pon_hw_write_dgem(pon, old_omcc, 0U);
				nnp_pon_hw_write_ugem(pon, old_omcc, false);
			}
			if (act) {
				spin_lock_irqsave(&pon->lock, flags);
				pon->gpon_omcc_port = port_id;
				pon->omcc_gem_id = port_id;
				spin_unlock_irqrestore(&pon->lock, flags);
				writel(((u32)port_id << 20) | BIT(0),
				       pon->pon_base + 0x90000U);
				nnp_pon_hw_write_dgem(pon, port_id, 2U);
				nnp_pon_hw_write_ugem(pon, port_id, false);
				writel(port_id, pon->pon_base + 0x140008U);
				if (pon->onu_state == 5U && old_omcc != port_id) {
					nnp_pon_hw_init_omci_fifo(pon);
					nnp_pon_uapi_notify_state(pon);
				}
			} else {
				spin_lock_irqsave(&pon->lock, flags);
				pon->gpon_omcc_port = 0xffffU;
				pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
				spin_unlock_irqrestore(&pon->lock, flags);
				writel(BIT(0), pon->pon_base + 0x90000U);
			}
			break;
		}
		case 0x12: /* BER_Interval */
			if (pon->onu_state == 5U)
				nnp_pon_gpon_send_ack(pon, dst_id, msg_id,
						      content);
			break;
		case 0x13: { /* Key_Switching_Time */
			u32 swt = (((u32)(content[0] & 0x3fU)) << 24) |
				  ((u32)content[1] << 16) |
				  ((u32)content[2] << 8) |
				  (u32)content[3];
			u32 v;

			v = readl(pon->pon_base + 0x9c020U);
			writel((v & ~0x3fffffffU) | swt,
			       pon->pon_base + 0x9c020U);
			writel(readl(pon->pon_base + 0x9c024U) | BIT(31),
			       pon->pon_base + 0x9c024U);
			v = readl(pon->pon_base + 0x880e4U);
			writel((v & ~0x7fffffffU) | BIT(30) | swt,
			       pon->pon_base + 0x880e4U);
			nnp_pon_gpon_send_ack(pon, dst_id, msg_id, content);
			break;
		}
		case 0x14: /* Extended_Burst_Length */
			if (pon->onu_state >= 3U && pon->onu_state <= 5U) {
				u32 max_t3 = 125U - min_t(u32,
					(u32)pon->gpon_guard_bits >> 3, 125U);
				u8 pre_t3 = content[0];
				u8 oper_t3 = content[1];

				if (pre_t3 > 0x7cU)
					pre_t3 = (u8)max_t3;
				pon->gpon_t3_sync_bytes = pre_t3;
				pon->gpon_t3_oper_bytes =
					(oper_t3 <= 0x7cU) ? oper_t3 : pre_t3;
				nnp_pon_gpon_apply_preamble(pon, pon->onu_state);
			}
			break;
		case 0x15: /* Ranging_Adjust */
			if (pon->onu_state == 5U && pon->onu_id < 0xfeU) {
				u32 delta = get_unaligned_be32(&content[1]);
				u32 eqd = pon->hw_eqd;

				if (content[0] & BIT(1)) {
					if (delta <= eqd)
						eqd -= delta;
				} else {
					eqd += delta;
				}
				nnp_pon_gpon_set_eqd(pon, eqd);
				nnp_pon_gpon_send_ack(pon, dst_id, msg_id,
						      content);
			}
			break;
		default:
			break;
		}
	}

	reg94000 = readl(pon->pon_base + 0x94000U);
	hw_state = reg94000 & 0x7U;
	hw_id = (reg94000 >> 16) & 0xffU;
	if (hw_state >= 4U && hw_state <= 5U && hw_id < 0xfeU) {
		if (pon->onu_state != hw_state || pon->onu_id != hw_id)
			nnp_pon_gpon_set_state_locked(pon, hw_state, hw_id);
		if (hw_state == 5U && pon->omci_configured_onu_id != hw_id)
			nnp_pon_hw_init_omci_fifo(pon);
	}

	/* Idempotent O3 guard: arm GPON TX MAC/BEN, dual-BoB laser & SN grant */
	if (pon->onu_state == 3U && pon->sn_str[0] &&
	    !pon->disabled && !pon->emergency_stop &&
	    nnp_pon_activation_allowed(pon)) {
		u32 tx_ctrl = readl(pon->pon_base + NNP_PON_GPON_TX_CTRL);
		u32 tx_en = readl(pon->pon_base + 0x98004U);
		u32 top68 = readl(pon->pon_base + NNP_PON_TOP_MUX68);
		u32 sn_alloc = readl(pon->pon_base + 0x940ccU);

		if ((tx_ctrl & 0x3U) || !(tx_en & BIT(0)) ||
		    (top68 & (BIT(3) | BIT(2))) != BIT(2) ||
		    (sn_alloc >> 16) != 0x10feU ||
		    !pon->tx_laser_enabled ||
		    (pon->has_aux_gpon_bob && !pon->aux_gpon_tx_synced)) {
			nnp_pon_gpon_set_tx_enable(pon, true);
			nnp_pon_set_tx_power(pon, true);
			nnp_pon_gpon_set_sn_alloc_en(pon, true);
		}
	}
}

static void nnp_pon_poll_epon_locked(struct nnp_pon_ctx *pon)
{
	void __iomem *base;
	unsigned long flags, now;
	u32 rx_stat = 0U, ev = 0U, al = 0U, mask, llid_reg_off;
	bool epon_dereg_seen, opt_ok;
	u8 mode;

	if (!pon || !pon->pon_base || !pon->mac_initialized ||
	    !nnp_pon_mode_is_epon(pon->pon_mode))
		return;

	base = pon->pon_base;
	mode = pon->pon_mode;
	now = jiffies;
	if (!now)
		now = 1UL;

	if (nnp_pon_serdes_hw_ready(pon)) {
		rx_stat = readl(pon->serdes_base + 0xe4U);
		nnp_pon_check_xgpon_apd(pon, rx_stat);
	}
	opt_ok = ((rx_stat & 0x3U) == BIT(1));

	/* If deferred activation just became allowed, bring EPON connect up */
	if (!pon->epon_connected && !pon->disabled && !pon->emergency_stop &&
	    !pon->epon_silence_until &&
	    (!pon->defer_tx_until_configured ||
	     nnp_pon_activation_allowed(pon))) {
		nnp_pon_set_tx_power(pon, true);
		nnp_pon_epon_set_connect_locked(pon, true);
	}

	/* Read & clear R2C interrupt/alarm status registers */
	if (mode == NNP_PON_MODE_10GEPON_SYM) {
		llid_reg_off = 0x1c0008U;
		ev = readl(base + 0x1c000cU);
		al = readl(base + 0x1c0010U);
		(void)readl(base + 0x200a04U);
		(void)readl(base + 0x200a08U);
		if (al & BIT(2)) {
			pon->epon_eop_err_total++;
			pon->epon_eop_err_wedged = true;
			if (++pon->epon_eop_err_cnt > 100U)
				writel(readl(base + 0x1c0018U) | BIT(2),
				       base + 0x1c0018U);
		}
	} else if (mode == NNP_PON_MODE_10GEPON_ASYM) {
		u32 lt;

		llid_reg_off = 0x180004U;
		ev = readl(base + 0x18000cU);
		al = readl(base + 0x180010U);
		(void)readl(base + 0x200204U);
		(void)readl(base + 0x200200U);
		if (al & BIT(2)) {
			pon->epon_eop_err_cnt++;
			pon->epon_eop_err_total++;
			pon->epon_eop_err_wedged = true;
		}
		if (ev & 0xffU) {
			u32 st = readl(base + 0x180024U) & 0xffffU;

			writel(st + 1U, base + 0x180368U);
		}
		lt = readl(base + 0x180044U);
		if (((lt >> 16) & 0xffU) > 0x20U ||
		    ((lt >> 24) & 0xffU) > 0x20U)
			writel(0x2020U, base + 0x180044U);
	} else {
		llid_reg_off = 0x180004U;
		ev = readl(base + 0x18000cU);
		al = readl(base + 0x180010U);
		(void)readl(base + 0x180360U);
		(void)readl(base + 0x180364U);
		if (al & BIT(2)) {
			pon->epon_eop_err_cnt++;
			pon->epon_eop_err_total++;
			pon->epon_eop_err_wedged = true;
		}
	}

	epon_dereg_seen = !!(ev & 0x00ff0000U);
	if (epon_dereg_seen)
		pon->epon_mpcp_dereg_cnt++;

	if ((ev & 0x0000ff00U) && !pon->epon_silence_until) {
		unsigned long until = now + 60UL * HZ;

		if (!until)
			until = 1UL;
		pon->epon_mpcp_nack_cnt++;
		writel(readl(base + llid_reg_off) & ~BIT(0),
		       base + llid_reg_off);
		pon->epon_silence_until = until;
	}

	if (pon->epon_silence_until &&
	    time_after_eq(now, pon->epon_silence_until)) {
		pon->epon_silence_until = 0;
		if (!pon->disabled && !pon->emergency_stop) {
			pon->epon_recov_stage = 0U;
			pon->epon_recov_paused = false;
			(void)nnp_pon_epon_soft_reset_locked(pon);
			return;
		}
	}

	mask = (!pon->emergency_stop && !pon->epon_silence_until) ?
	       ((readl(base + llid_reg_off) >> 8) & 0xffU) : 0U;

	if (mode == NNP_PON_MODE_10GEPON_ASYM && !mask && (al & BIT(0)))
		writel(0x50U, base + 0x180368U);

	if (mask != 0U) {
		u8 llid_idx = (u8)__ffs(mask);
		u32 mac_reg0 = (mode == NNP_PON_MODE_10GEPON_SYM) ?
			       (0x1c0080U + (u32)llid_idx * 8U) :
			       (0x180048U + (u32)llid_idx * 8U);
		u16 assigned_llid = (u16)(readl(base + mac_reg0) & 0xffffU);
		u32 cur_reg_ack = readl(base +
			((mode == NNP_PON_MODE_10GEPON_SYM) ?
			 0x1c01c4U : 0x180158U));
		bool rereg_seen = epon_dereg_seen ||
			(pon->onu_state == 5U &&
			 (cur_reg_ack != pon->epon_last_reg_ack ||
			  assigned_llid != pon->epon_assigned_llid ||
			  pon->epon_irq_offline));
		bool need_online_sync;

		pon->epon_last_reg_ack = cur_reg_ack;
		if (rereg_seen && pon->onu_state == 5U) {
			pon->epon_churning_active = false;
			nnp_pon_epon_flush_ctrl_ring(pon);
			if (mode == NNP_PON_MODE_10GEPON_ASYM) {
				nnp_epon_usch_quiesce(pon->core,
						      pon->epon_llid_idx, true);
				nnp_pon_epon_flush_offload(pon);
				writel(1U, base + 0x180370U);
				udelay(50);
			} else {
				nnp_pon_epon_flush_offload(pon);
			}
		}

		need_online_sync = (pon->onu_state != 5U) || rereg_seen ||
				   (pon->epon_llid_idx != llid_idx) ||
				   (pon->epon_assigned_llid != assigned_llid);
		if (need_online_sync) {
			writel(0x000100c8U, base + 0x24U);
			if (mode == NNP_PON_MODE_10GEPON_ASYM)
				writel(0U, base + 0x180370U);
			nnp_epon_usch_quiesce(pon->core, llid_idx, false);
			pon->epon_irq_offline = false;
			pon->epon_eop_err_wedged = false;
			pon->epon_recov_stage = 0U;
			pon->epon_recov_paused = false;
			pon->epon_stall_since_jiffies = 0;

			spin_lock_irqsave(&pon->lock, flags);
			pon->epon_llid_idx = llid_idx;
			pon->epon_assigned_llid = assigned_llid;
			pon->service_ready =
				(atomic_read(&pon->master_open) == 0);
			spin_unlock_irqrestore(&pon->lock, flags);

			nnp_pon_epon_set_state(pon, 5U, llid_idx);
			nnp_pon_epon_sync_data_tx_locked(pon);
		}
		return;
	}

	/* Offline (mask == 0) */
	if (pon->onu_state > 1U || pon->service_ready ||
	    pon->data_tx_enabled || pon->epon_assigned_llid != 0xffffU) {
		nnp_epon_usch_quiesce(pon->core, pon->epon_llid_idx, true);
		nnp_pon_epon_flush_offload(pon);
		if (mode == NNP_PON_MODE_10GEPON_ASYM) {
			writel(1U, base + 0x180370U);
			writel(0x50U, base + 0x180368U);
		}
		nnp_pon_epon_flush_ctrl_ring(pon);

		spin_lock_irqsave(&pon->lock, flags);
		pon->epon_assigned_llid = 0xffffU;
		pon->epon_churning_active = false;
		pon->service_ready = false;
		pon->data_tx_enabled = false;
		pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
		spin_unlock_irqrestore(&pon->lock, flags);

		nnp_pon_epon_set_state(pon, pon->emergency_stop ? 7U : 1U,
				       0x3ffU);
		nnp_pon_sync_carrier(pon);
		nnp_pon_epon_snapshot_stall(pon, mode);
	}

	/* MPCP stall watchdog for 10G-Asym and 1G-EPON */
	if ((mode == NNP_PON_MODE_10GEPON_ASYM || mode == NNP_PON_MODE_EPON) &&
	    pon->epon_stall_recovery && opt_ok && pon->epon_connected &&
	    !pon->disabled && !pon->epon_silence_until &&
	    !pon->emergency_stop &&
	    ((pon->ndev && netif_running(pon->ndev)) ||
	     atomic_read(&pon->master_open) > 0)) {
		bool ds_sync = (mode == NNP_PON_MODE_10GEPON_ASYM) ?
			       (readl(base + 0x200804U) != 0U) : true;

		if (ds_sync || pon->epon_eop_err_wedged) {
			u32 rx_cnt = readl(base + 0x180160U);
			u32 disgate = readl(base + 0x18014cU);
			u32 reg_req = readl(base + 0x180154U);
			bool reg_req_moved =
				(reg_req != pon->epon_stall_last_reg_req);
			bool disgate_active =
				(disgate != pon->epon_stall_last_disgate);
			bool rx_active =
				(rx_cnt != pon->epon_stall_last_rx_cnt);

			if (reg_req_moved) {
				pon->epon_stall_last_reg_req = reg_req;
				pon->epon_stall_last_disgate = disgate;
				pon->epon_stall_last_rx_cnt = rx_cnt;
				pon->epon_stall_since_jiffies = 0;
				pon->epon_recov_stage = 0U;
				pon->epon_recov_paused = false;
			} else if (pon->epon_recov_paused) {
				if (disgate_active || rx_active ||
				    pon->epon_eop_err_wedged) {
					pon->epon_recov_paused = false;
					pon->epon_stall_since_jiffies = now;
				}
			} else {
				bool reg_req_frozen = (reg_req != 0U);
				bool disgate_no_req = (reg_req == 0U &&
					(u32)(disgate - pon->epon_stall_last_disgate) > 5U);

				if (reg_req_frozen || disgate_no_req ||
				    pon->epon_eop_err_wedged) {
					unsigned long wait_ms;

					if (!pon->epon_stall_since_jiffies)
						pon->epon_stall_since_jiffies = now;

					if (pon->epon_recov_stage == 0U)
						wait_ms = (disgate_no_req &&
							   !pon->epon_eop_err_wedged) ?
							  5000UL : 3000UL;
					else if (pon->epon_recov_stage == 1U)
						wait_ms = 3000UL;
					else if (pon->epon_recov_stage == 2U)
						wait_ms = 5000UL;
					else if (pon->epon_recov_stage == 3U)
						wait_ms = 15000UL;
					else
						wait_ms = 30000UL;

					if (time_after_eq(now,
					    pon->epon_stall_since_jiffies +
					    msecs_to_jiffies(wait_ms))) {
						if (pon->epon_recov_stage >= 4U &&
						    !disgate_active && !rx_active &&
						    !pon->epon_eop_err_wedged) {
							pon->epon_recov_paused = true;
							pon->epon_stall_last_disgate = disgate;
							pon->epon_stall_last_rx_cnt = rx_cnt;
						} else if (mode == NNP_PON_MODE_10GEPON_ASYM &&
							   pon->epon_recov_stage == 0U &&
							   !pon->epon_eop_err_wedged &&
							   reg_req_frozen) {
							writel(0U, base + 0x200880U);
							udelay(100);
							writel(0x50U, base + 0x180368U);
							writel(1U, base + 0x200880U);
							pon->epon_recov_stage = 1U;
							pon->epon_l1_recov_cnt++;
							pon->epon_stall_since_jiffies = now;
						} else {
							pon->epon_l2_recov_cnt++;
							if (pon->epon_recov_stage < 4U)
								pon->epon_recov_stage++;
							(void)nnp_pon_epon_soft_reset_locked(pon);
							return;
						}
					}
				} else {
					pon->epon_stall_since_jiffies = 0;
				}
			}
		}
	}

	if (!pon->epon_silence_until && opt_ok &&
	    (!pon->epon_next_rand_jiffies ||
	     time_after_eq(now, pon->epon_next_rand_jiffies))) {
		nnp_pon_epon_random_delay(pon, mode);
		pon->epon_next_rand_jiffies = now + msecs_to_jiffies(200);
		if (!pon->epon_next_rand_jiffies)
			pon->epon_next_rand_jiffies = 1UL;
	}
}

static void nnp_pon_poll_work_fn(struct work_struct *work)
{
	struct nnp_pon_ctx *pon =
		container_of(to_delayed_work(work),
			     struct nnp_pon_ctx, poll_work);

	if (READ_ONCE(pon->stopping))
		return;

	mutex_lock(&pon->cfg_lock);
	if (!READ_ONCE(pon->stopping) && !pon->disabled) {
		if (pon->pon_mode == NNP_PON_MODE_GPON) {
			nnp_pon_poll_gpon_locked(pon);
			if (!READ_ONCE(pon->stopping) && !pon->disabled &&
			    pon->mac_initialized && pon->pon_base)
				writel(~(u32)BIT(0),
				       pon->pon_base + NNP_PON_TOP_INT_MASK);
		} else if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
			nnp_pon_poll_xgmac_locked(pon);
			if (!READ_ONCE(pon->stopping) && !pon->disabled &&
			    pon->mac_initialized && pon->pon_base)
				writel(~(u32)BIT(7),
				       pon->pon_base + NNP_PON_TOP_INT_MASK);
		} else if (nnp_pon_mode_is_epon(pon->pon_mode)) {
			nnp_pon_poll_epon_locked(pon);
			if (!READ_ONCE(pon->stopping) && !pon->disabled &&
			    pon->mac_initialized && pon->pon_base)
				nnp_pon_epon_apply_irq_mask(pon);
		}
	}
	mutex_unlock(&pon->cfg_lock);

	if (!READ_ONCE(pon->stopping))
		schedule_delayed_work(&pon->poll_work, msecs_to_jiffies(50));
}

static int nnp_pon_ndo_open(struct net_device *ndev)
{
	struct nnp_netdev_priv *np = netdev_priv(ndev);
	struct nnp_priv *priv = np->core;
	struct nnp_pon_ctx *pon = priv ? priv->pon : NULL;

	if (!pon)
		return -ENODEV;

	nnp_pon_sync_carrier(pon);
	netif_start_queue(ndev);
	return 0;
}

static int nnp_pon_ndo_stop(struct net_device *ndev)
{
	struct nnp_netdev_priv *np = netdev_priv(ndev);
	struct nnp_priv *priv = np->core;

	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	if (priv) {
		nnp_zx279132_sync_xmac1_up_mux(priv);
		nnp_flow_offload_flush_port(priv, np->hw_port);
	}
	return 0;
}

static int nnp_pon_ndo_set_mac_address(struct net_device *ndev, void *p)
{
	struct nnp_netdev_priv *np = netdev_priv(ndev);
	struct nnp_priv *priv = np ? np->core : NULL;
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	int ret;

	ret = eth_mac_addr(ndev, p);
	if (ret)
		return ret;
	if (pon && !READ_ONCE(pon->stopping)) {
		mutex_lock(&pon->cfg_lock);
		if (pon->mac_initialized && nnp_pon_mode_is_epon(pon->pon_mode))
			nnp_pon_epon_write_mac(pon, pon->pon_mode, 0U,
					       ndev->dev_addr);
		mutex_unlock(&pon->cfg_lock);
	}
	return 0;
}

static const struct net_device_ops nnp_pon_netdev_ops = {
	.ndo_open		= nnp_pon_ndo_open,
	.ndo_stop		= nnp_pon_ndo_stop,
	.ndo_start_xmit		= nnp_netdev_xmit,
	.ndo_features_check	= nnp_features_check,
	.ndo_get_stats64	= dev_get_tstats64,
	.ndo_set_mac_address	= nnp_pon_ndo_set_mac_address,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_setup_tc		= nnp_ndo_setup_tc,
};

static irqreturn_t nnp_pon_irq_handler(int irq, void *data)
{
	struct nnp_pon_ctx *pon = data;
	unsigned long flags;
	u32 st, msk, active;

	if (!pon || !pon->pon_base)
		return IRQ_NONE;
	spin_lock_irqsave(&pon->lock, flags);
	st = readl(pon->pon_base + NNP_PON_TOP_INT_STATUS);
	msk = readl(pon->pon_base + NNP_PON_TOP_INT_MASK);
	active = st & ~msk;
	if (!active) {
		spin_unlock_irqrestore(&pon->lock, flags);
		return IRQ_NONE;
	}
	pon->irq_cnt++;
	if (pon->pon_mode == NNP_PON_MODE_10GEPON_ASYM &&
	    (active & BIT(8)) && pon->onu_state == 5U &&
	    !((readl(pon->pon_base + 0x180004U) >> 8) & 0xffU))
		pon->epon_irq_offline = true;
	writel(msk | active, pon->pon_base + NNP_PON_TOP_INT_MASK);
	writel(active, pon->pon_base + NNP_PON_TOP_INT_STATUS);
	spin_unlock_irqrestore(&pon->lock, flags);
	if (!READ_ONCE(pon->stopping))
		mod_delayed_work(system_percpu_wq, &pon->poll_work, 0);
	return IRQ_HANDLED;
}

/*
 * AXI-Safe PON Teardown Law (`FG-130` / Issue #215):
 *   - Stop `poll_work`, mask `0x44 = 0xffffffff` and `PON_LP` (`0x280054=0x1ff, 0x280000=0`).
 *   - Restore `orig_pon_top_{20,68,6c}` mux registers.
 *   - NEVER trigger `pon_base + 0x58000` soft-reset and NEVER clear
 *     `serdes_base + 0x54 BIT(0)` while `pon_route=1`, avoiding AXI bus hang!
 */
void nnp_pon_quiesce(struct nnp_pon_ctx *pon)
{
	unsigned long flags;

	if (!pon)
		return;

	WRITE_ONCE(pon->stopping, true);
	cancel_delayed_work_sync(&pon->poll_work);

	spin_lock_irqsave(&pon->lock, flags);
	pon->data_tx_enabled = false;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	spin_unlock_irqrestore(&pon->lock, flags);

	if (pon->pon_base) {
		writel(0xffffffffU, pon->pon_base + NNP_PON_TOP_INT_MASK);
		writel(0x000001ffU, pon->pon_base + NNP_PON_LP_INT_MASK);
		writel(0x00000000U, pon->pon_base + NNP_PON_LP_CTRL);
		if (pon->mac_initialized && pon->pon_mode == NNP_PON_MODE_GPON)
			nnp_pon_gpon_set_tx_enable(pon, false);
		else if (pon->mac_initialized &&
			 nnp_pon_mode_is_epon(pon->pon_mode))
			nnp_pon_epon_set_connect_locked(pon, false);
		WRITE_ONCE(pon->mac_initialized, false);
		if (pon->orig_top_saved) {
			writel(pon->orig_pon_top_20,
			       pon->pon_base + NNP_PON_TOP_MUX20);
			writel(pon->orig_pon_top_68,
			       pon->pon_base + NNP_PON_TOP_MUX68);
			writel(pon->orig_pon_top_6c,
			       pon->pon_base + NNP_PON_TOP_MUX6C);
		}
	}
	nnp_pon_set_tx_power(pon, false);
	nnp_pon_release_xgpon_apd(pon);
}

void nnp_pon_rx_ctrl_ingest(struct nnp_priv *priv,
			     const struct nnp_pon_rx_ctrl_info *info,
			     const u8 *payload, u32 raw_w1)
{
	struct nnp_pon_ctx *pon;
	const u8 *ring_src = payload;
	size_t ring_len = info->wire_len;
	bool mic_ok = true;
	unsigned long flags;

	if (!priv || !info || !payload || info->wire_len == 0U ||
	    info->wire_len > NNP_PON_OMCI_BUF_CAP)
		return;

	if (info->kind == NNP_PON_RX_CTRL_ITU_OMCI)
		priv->rx_omci_frames++;
	else if (info->kind == NNP_PON_RX_CTRL_EPON_OAM)
		priv->rx_epon_oam_frames++;
	else
		return;

	pon = READ_ONCE(priv->pon);
	if (!pon || !pon->omci_ring)
		return;

	if (info->kind == NNP_PON_RX_CTRL_ITU_OMCI) {
		size_t pdu_len = 0U;
		int err;

		spin_lock_irqsave(&pon->lock, flags);
		pon->omci_sec.pon_mode = pon->pon_mode;
		err = nnp_pon_omci_open_rx_wire(
			&pon->omci_sec, &pon->ploam_fsm,
			payload, info->wire_len, false,
			pon->omci_rx_pdu, sizeof(pon->omci_rx_pdu),
			&pdu_len, &mic_ok);
		if (!err && mic_ok)
			pon->omci_mic_verified = true;
		spin_unlock_irqrestore(&pon->lock, flags);
		if (err)
			return;
		ring_src = pon->omci_rx_pdu;
		ring_len = pdu_len;
	}

	pon->omci_rx_cnt++;
	nnp_pon_uapi_record_cap(pon, ring_src, (u16)ring_len, 1U, mic_ok);

	spin_lock_irqsave(&pon->omci_rx_lock, flags);
	if (pon->omci_count < NNP_PON_OMCI_RING_DEPTH) {
		struct nnp_pon_omci_msg *slot =
			&pon->omci_ring[pon->omci_tail];

		slot->len = (u16)ring_len;
		slot->kind = info->kind;
		slot->mic_ok = mic_ok ? 1U : 0U;
		slot->raw_w1 = raw_w1;
		memcpy(slot->data, ring_src, ring_len);
		pon->omci_tail = (pon->omci_tail + 1U) &
				 (NNP_PON_OMCI_RING_DEPTH - 1U);
		pon->omci_count++;
	} else {
		pon->omci_rx_dropped++;
	}
	spin_unlock_irqrestore(&pon->omci_rx_lock, flags);
	wake_up_interruptible(&pon->omci_wq);

	if (info->kind == NNP_PON_RX_CTRL_EPON_OAM && pon->ndev &&
	    netif_running(pon->ndev)) {
		struct sk_buff *skb =
			napi_alloc_skb(&priv->napi, info->wire_len + NET_IP_ALIGN);

		if (skb) {
			skb_reserve(skb, NET_IP_ALIGN);
			skb_put_data(skb, payload, info->wire_len);
			skb->protocol = eth_type_trans(skb, pon->ndev);
			if (pon->ndev->tstats)
				dev_sw_netstats_rx_add(pon->ndev, info->wire_len);
			napi_gro_receive(&priv->napi, skb);
		}
	}
}

static u16 nnp_pon_extract_skb_vid(const struct sk_buff *skb)
{
	u16 proto;

	if (!skb)
		return 0U;
	if (skb_vlan_tag_present(skb))
		return skb_vlan_tag_get_id(skb) & 0x0fffU;
	if (skb->len >= ETH_HLEN + 4U) {
		proto = get_unaligned_be16(skb->data + 12U);
		if (proto == ETH_P_8021Q || proto == ETH_P_8021AD)
			return get_unaligned_be16(skb->data + 14U) & 0x0fffU;
	}
	return 0U;
}

static u32 nnp_pon_bcast_digest32(const struct sk_buff *skb, u16 *out_vid)
{
	u32 off = 12U, h = 2166136261U, end, i;
	u16 proto;

	*out_vid = nnp_pon_extract_skb_vid(skb);
	if (skb->len >= ETH_HLEN + 4U) {
		proto = get_unaligned_be16(skb->data + 12U);
		if (proto == ETH_P_8021Q || proto == ETH_P_8021AD)
			off = 16U;
	}
	end = min_t(u32, skb->len, off + 64U);
	for (i = 0U; i < ETH_ALEN; ++i)
		h = (h ^ skb->data[i]) * 16777619U;
	for (i = off; i < end; ++i)
		h = (h ^ skb->data[i]) * 16777619U;
	return h;
}

void nnp_pon_record_bcast_tx(struct nnp_priv *priv, const struct sk_buff *skb)
{
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	struct nnp_pon_echo_slot *sl;
	u32 digest32;
	u16 vid = 0U;
	u8 bkt, way;

	if (!pon || !pon->ndev || !skb || skb->len < ETH_HLEN ||
	    !netif_is_bridge_port(pon->ndev) ||
	    !is_multicast_ether_addr(skb->data))
		return;

	digest32 = nnp_pon_bcast_digest32(skb, &vid);
	bkt = (u8)((skb->data[11] ^ vid ^ (digest32 & 0xffU)) &
		   (NNP_PON_ECHO_BUCKETS - 1U));

	spin_lock_bh(&pon->echo_lock);
	for (way = 0U; way < NNP_PON_ECHO_WAYS; ++way) {
		sl = &pon->echo_ring[bkt][way];
		if (sl->valid && sl->vid == vid && sl->digest32 == digest32 &&
		    ether_addr_equal(sl->smac, skb->data + ETH_ALEN)) {
			sl->expire_jiffies = jiffies + msecs_to_jiffies(100);
			spin_unlock_bh(&pon->echo_lock);
			return;
		}
	}
	way = pon->echo_repl[bkt] & 1U;
	pon->echo_repl[bkt] = way ^ 1U;
	sl = &pon->echo_ring[bkt][way];
	ether_addr_copy(sl->smac, skb->data + ETH_ALEN);
	sl->vid = vid;
	sl->digest32 = digest32;
	sl->expire_jiffies = jiffies + msecs_to_jiffies(100);
	sl->valid = true;
	spin_unlock_bh(&pon->echo_lock);
}

bool nnp_pon_should_drop_bcast_echo(struct nnp_priv *priv,
				     const struct sk_buff *skb)
{
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	unsigned long now = jiffies;
	u32 digest32;
	u16 vid = 0U;
	u8 bkt, way;
	bool drop = false;

	if (!pon || !pon->ndev || !skb || skb->len < ETH_HLEN ||
	    !netif_is_bridge_port(pon->ndev) ||
	    !is_multicast_ether_addr(skb->data))
		return false;

	digest32 = nnp_pon_bcast_digest32(skb, &vid);
	bkt = (u8)((skb->data[11] ^ vid ^ (digest32 & 0xffU)) &
		   (NNP_PON_ECHO_BUCKETS - 1U));

	spin_lock_bh(&pon->echo_lock);
	for (way = 0U; way < NNP_PON_ECHO_WAYS; ++way) {
		struct nnp_pon_echo_slot *sl = &pon->echo_ring[bkt][way];

		if (!sl->valid)
			continue;
		if (time_after(now, sl->expire_jiffies)) {
			sl->valid = false;
			continue;
		}
		if (sl->vid == vid && sl->digest32 == digest32 &&
		    ether_addr_equal(sl->smac, skb->data + ETH_ALEN)) {
			pon->echo_drops++;
			drop = true;
			break;
		}
	}
	spin_unlock_bh(&pon->echo_lock);
	return drop;
}

bool nnp_pon_select_tx_meta4(struct nnp_priv *priv, struct sk_buff *skb,
			      u32 *out_meta4)
{
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	unsigned long flags;
	u32 meta4 = NNP_PON_TX_IDLE_META4;
	u16 vid, gem_id;
	u8 qid, tcont, use_q;
	bool ok = false;

	if (!pon || !out_meta4)
		return false;

	qid = (u8)(skb->priority & 0x7U);
	vid = nnp_pon_extract_skb_vid(skb);
	spin_lock_irqsave(&pon->lock, flags);
	if (pon->data_tx_enabled &&
	    pon->active_data_meta4 != NNP_PON_TX_IDLE_META4) {
		if (nnp_pon_mode_is_epon(pon->pon_mode)) {
			ok = (nnp_pon_encode_epon_tx_meta4(
				pon->default_tcont & 0x7U, qid,
				pon->onu_id, &meta4) == 0);
		} else {
			u16 nflows = pon->flow_count;
			u16 i, g;

			tcont = pon->default_tcont;
			use_q = qid ? qid : (pon->default_qid & 0x7U);
			gem_id = pon->default_data_gem;
			if (nflows > ZTE_PON_MAX_FLOWS)
				nflows = ZTE_PON_MAX_FLOWS;

			if (vid != 0U && nflows > 0U) {
				for (i = 0U; i < nflows; ++i) {
					const struct zte_pon_flow *fl =
						&pon->uapi_flows[i];
					u16 f_avid = fl->ani_vid & 0x0fffU;
					u16 f_uvid = fl->uni_vid & 0x0fffU;

					if (fl->multicast || fl->gem_id == 0U)
						continue;
					if (f_avid == vid || f_uvid == vid) {
						gem_id = fl->gem_id;
						for (g = 0U; g < NNP_PON_MAX_GEMS; ++g) {
							const struct nnp_pon_gem_cfg *gm =
								&pon->gems[g];

							if (gm->valid &&
							    gm->upstream_en &&
							    gm->gem_port_id == gem_id) {
								tcont = gm->tcont_idx;
								if (!qid)
									use_q = gm->prio_qid & 0x7U;
								break;
							}
						}
						break;
					}
				}
			}

			ok = (nnp_pon_encode_itu_tx_meta4(
				tcont, use_q, gem_id, &meta4) == 0);
			if (ok) {
				pon->last_tx_vid = vid;
				pon->last_tx_meta4 = meta4;
			}
		}
	}
	spin_unlock_irqrestore(&pon->lock, flags);

	*out_meta4 = meta4;
	return ok && meta4 != NNP_PON_TX_IDLE_META4;
}

int nnp_pon_tx_vlan_fixup(struct nnp_priv *priv, struct sk_buff **pskb)
{
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	struct sk_buff *skb, *nskb;
	struct nnp_pon_vlan_cfg cfg;
	unsigned long flags;
	size_t out_len = 0U, cap;
	int err;

	if (!pon || !pskb || !*pskb)
		return 0;
	skb = *pskb;

	spin_lock_irqsave(&pon->lock, flags);
	cfg = pon->vlan_cfg;
	spin_unlock_irqrestore(&pon->lock, flags);

	if (cfg.mode == NNP_PON_VLAN_MODE_PASS)
		return 0;

	if (skb_vlan_tag_present(skb)) {
		skb = __vlan_hwaccel_push_inside(skb);
		if (!skb) {
			*pskb = NULL;
			return -ENOMEM;
		}
		*pskb = skb;
	}

	cap = (size_t)skb->len + 8U;
	nskb = netdev_alloc_skb(skb->dev, (unsigned int)(cap + NET_IP_ALIGN));
	if (!nskb)
		return -ENOMEM;
	skb_reserve(nskb, NET_IP_ALIGN);

	err = nnp_pon_rewrite_vlan_frame(&cfg, true, skb->data, skb->len,
					 nskb->data, cap, &out_len);
	if (err) {
		dev_kfree_skb_any(nskb);
		return err;
	}
	skb_put(nskb, (unsigned int)out_len);
	nskb->priority = skb->priority;
	nskb->mark = skb->mark;
	nskb->protocol = eth_type_trans(nskb, skb->dev);
	skb_push(nskb, ETH_HLEN);
	skb_reset_mac_header(nskb);
	dev_consume_skb_any(skb);
	*pskb = nskb;
	return 0;
}

int nnp_pon_rx_vlan_fixup(struct nnp_priv *priv, struct sk_buff *skb)
{
	struct nnp_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	struct nnp_pon_vlan_cfg cfg;
	unsigned long flags;
	size_t out_len = 0U;
	u8 *tmp;
	int err;

	if (!pon || !skb)
		return 0;

	spin_lock_irqsave(&pon->lock, flags);
	cfg = pon->vlan_cfg;
	spin_unlock_irqrestore(&pon->lock, flags);

	if (cfg.mode == NNP_PON_VLAN_MODE_PASS)
		return 0;

	tmp = kmalloc(skb->len + 4U, GFP_ATOMIC);
	if (!tmp)
		return -ENOMEM;
	err = nnp_pon_rewrite_vlan_frame(&cfg, false, skb->data, skb->len,
					 tmp, skb->len + 4U, &out_len);
	if (!err) {
		if (out_len <= skb->len) {
			memcpy(skb->data, tmp, out_len);
			skb_trim(skb, (unsigned int)out_len);
		} else {
			err = -EMSGSIZE;
		}
	}
	kfree(tmp);
	return err;
}

static const char *nnp_pon_mode_name(u8 mode)
{
	switch (mode) {
	case NNP_PON_MODE_EPON:
		return "epon";
	case NNP_PON_MODE_10GEPON_ASYM:
		return "10g-epon-asym";
	case NNP_PON_MODE_10GEPON_SYM:
		return "10g-epon-sym";
	case NNP_PON_MODE_GPON:
		return "gpon";
	case NNP_PON_MODE_XGPON:
		return "xgpon";
	case NNP_PON_MODE_XGSPON:
		return "xgspon";
	default:
		return "unknown";
	}
}

static ssize_t pon_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct nnp_pon_ctx *pon = dev_get_drvdata(dev);
	struct nnp_priv *priv;
	unsigned long flags;
	u8 mode, state, msk_lk;
	u16 onu_id, omcc_gem, data_gem, q_cnt;
	u32 meta4, last_tx_meta4 = 0U;
	u16 last_tx_vid = 0U;
	u32 tc0_reg = 0U, tc1_reg = 0U, ugem_tc1 = 0U, drsmt_gem = 0U;
	u32 ugem_g[4] = { 0 }, sta_tx[4] = { 0 }, nppt_r[4] = { 0 };
	bool tx_en, laser_en, los;
	char sn[20];

	if (!pon || !pon->core)
		return -ENODEV;
	priv = pon->core;

	spin_lock_irqsave(&pon->lock, flags);
	mode = pon->pon_mode;
	state = pon->onu_state;
	msk_lk = pon->ploam_fsm.msk_locked;
	onu_id = pon->onu_id;
	omcc_gem = pon->omcc_gem_id;
	data_gem = pon->default_data_gem;
	meta4 = pon->active_data_meta4;
	last_tx_vid = pon->last_tx_vid;
	last_tx_meta4 = pon->last_tx_meta4;
	tx_en = pon->data_tx_enabled;
	laser_en = pon->tx_laser_enabled;
	memcpy(sn, pon->sn_str, sizeof(sn));
	spin_unlock_irqrestore(&pon->lock, flags);

	if (pon->pon_base && pon->mac_initialized &&
	    nnp_pon_mode_is_xgmac(mode)) {
		u16 mon_gem = (u16)(last_tx_meta4 ? (last_tx_meta4 & 0xffffU) :
				    (data_gem ? data_gem : omcc_gem));

		tc0_reg = readl(pon->pon_base + 0x5943cU);
		tc1_reg = readl(pon->pon_base + 0x59440U);
		if ((readl(pon->pon_base + 0x5a23cU) & 0x3fU) != 1U)
			writel(1U, pon->pon_base + 0x5a23cU);
		if ((readl(pon->pon_base + 0x5a260U) & 0xffffU) != mon_gem)
			writel(mon_gem, pon->pon_base + 0x5a260U);
		if ((readl(pon->pon_base + 0x59044U) & 0xffffU) != mon_gem)
			writel(mon_gem, pon->pon_base + 0x59044U);
		ugem_tc1 = readl(pon->pon_base + 0x5a400U);
		ugem_g[0] = readl(pon->pon_base + 0x5a490U);
		ugem_g[1] = readl(pon->pon_base + 0x5a494U);
		ugem_g[2] = readl(pon->pon_base + 0x5a498U);
		ugem_g[3] = readl(pon->pon_base + 0x5a49cU);
		drsmt_gem = readl(pon->pon_base + 0x59104U);
		sta_tx[0] = readl(pon->pon_base + 0x140108U);
		sta_tx[1] = readl(pon->pon_base + 0x140140U);
		sta_tx[2] = readl(pon->pon_base + 0x140144U);
		sta_tx[3] = readl(pon->pon_base + 0x140148U);
	}
	if (priv->nppt_base) {
		nppt_r[0] = readl(priv->nppt_base + 0x2438U);
		nppt_r[1] = readl(priv->nppt_base + 0x0010U);
		nppt_r[2] = readl(priv->nppt_base + 0x019cU);
		nppt_r[3] = readl(priv->nppt_base + 0x8000U);
	}

	spin_lock_irqsave(&pon->omci_rx_lock, flags);
	q_cnt = pon->omci_count;
	spin_unlock_irqrestore(&pon->omci_rx_lock, flags);

	los = nnp_pon_los_detected(pon);

	{
		int len = 0;

		len += sysfs_emit_at(buf, len,
				     "driver: nnp\n"
				     "netdev: %s\n"
				     "hw_port: %u\n"
				     "pon_mode: %s (%u)\n"
				     "serdes_seq: %s\n",
				     pon->ndev ? pon->ndev->name : "pon",
				     priv->pon_hw_port,
				     nnp_pon_mode_name(mode), mode,
				     pon->serdes_seq_tag ? pon->serdes_seq_tag : "probe-idle");
		len += sysfs_emit_at(buf, len,
				     "onu_state: O%u\n"
				     "onu_id: %u\n"
				     "msk_lock: %u\n"
				     "sn: %s\n"
				     "los: %u\n"
				     "tx_laser_en: %u\n",
				     state, onu_id, msk_lk,
				     sn[0] ? sn : "UNSET",
				     los ? 1U : 0U,
				     laser_en ? 1U : 0U);
		len += sysfs_emit_at(buf, len,
				     "data_tx_en: %u\n"
				     "omcc_gem: 0x%04x\n"
				     "data_gem: 0x%04x\n"
				     "active_meta4: 0x%08x\n"
				     "ploam_rx: %u\n"
				     "ploam_tx: %u\n"
				     "sn_burst_tx: %u\n"
				     "irq_cnt: %llu\n",
				     tx_en ? 1U : 0U,
				     omcc_gem, data_gem, meta4,
				     pon->ploam_rx_cnt, pon->ploam_tx_cnt,
				     pon->sn_burst_tx_cnt, pon->irq_cnt);
		len += sysfs_emit_at(buf, len,
				     "omci_rx_queued: %u\n"
				     "rx_omci_frames: %llu\n"
				     "tx_q0_omci_frames: %llu\n"
				     "rx_epon_oam_frames: %llu\n"
				     "tx_q0_oam_frames: %llu\n"
				     "tx_pon_data_frames: %llu\n",
				     q_cnt,
				     priv->rx_omci_frames,
				     priv->tx_q0_omci_frames,
				     priv->rx_epon_oam_frames,
				     priv->tx_q0_oam_frames,
				     priv->tx_pon_data_frames);
		len += sysfs_emit_at(buf, len,
				     "last_tx_vid: %u\n"
				     "last_tx_meta4: 0x%08x\n"
				     "tcont_regs: tc0=0x%08x tc1=0x%08x\n"
				     "xgmac_mon: tc1_tx=%u gem_tx=%u/%u/%u/%u gem_rx=%u\n",
				     last_tx_vid, last_tx_meta4,
				     tc0_reg, tc1_reg,
				     ugem_tc1, ugem_g[0], ugem_g[1], ugem_g[2], ugem_g[3],
				     drsmt_gem);
		len += sysfs_emit_at(buf, len,
				     "pon_sta_tx_108_140_144_148: %u/%u/%u/%u\n"
				     "nppt_2438_010_19c_8000: %08x/%08x/%08x/%08x\n",
				     sta_tx[0], sta_tx[1], sta_tx[2], sta_tx[3],
				     nppt_r[0], nppt_r[1], nppt_r[2], nppt_r[3]);
		if (pon->pon_base && pon->pinctrl_base) {
			bool sds_ok = nnp_pon_serdes_hw_ready(pon);
			bool xg_ok = pon->mac_initialized &&
				     nnp_pon_mode_is_xgmac(mode);
			u32 s20 = 0U, s2c = 0U, sd0 = 0U, se4 = 0U;
			u32 xg[8] = { 0 };

			if (sds_ok) {
				s20 = readl(pon->serdes_base + 0x20U);
				s2c = readl(pon->serdes_base + 0x2cU);
				sd0 = readl(pon->serdes_base + 0xd0U);
				se4 = readl(pon->serdes_base + 0xe4U);
			}
			if (xg_ok) {
				xg[0] = readl(pon->pon_base + 0x58010U);
				xg[1] = readl(pon->pon_base + 0x58400U);
				xg[2] = readl(pon->pon_base + 0x59400U);
				xg[3] = readl(pon->pon_base + 0x59404U);
				xg[4] = readl(pon->pon_base + 0x594b4U);
				xg[5] = readl(pon->pon_base + 0x594d4U);
				xg[6] = readl(pon->pon_base + 0x59800U);
				xg[7] = readl(pon->pon_base + 0x59844U);
			}
			len += sysfs_emit_at(
				buf, len,
				"hw_dbg: pin08=%08x top40=%08x top44=%08x s20=%08x s2c=%08x sd0=%08x se4=%08x\n"
				"xg_dbg: 58010=%08x 58400=%08x 59400=%08x 59404=%08x 594b4=%08x 594d4=%08x 59800=%08x 59844=%08x\n",
				readl(pon->pinctrl_base + 0x08U),
				readl(pon->pon_base + NNP_PON_TOP_INT_STATUS),
				readl(pon->pon_base + NNP_PON_TOP_INT_MASK),
				s20, s2c, sd0, se4,
				xg[0], xg[1], xg[2], xg[3],
				xg[4], xg[5], xg[6], xg[7]);
		}
		return len;
	}
}
static DEVICE_ATTR_RO(pon_status);

static struct attribute *nnp_pon_attrs[] = {
	&dev_attr_pon_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(nnp_pon);

static int nnp_pon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct nnp_priv *priv;
	struct nnp_pon_ctx *pon;
	struct net_device *ndev;
	struct nnp_netdev_priv *np;
	u8 pon_hw_port = NNP_PON_DEFAULT_HW_PORT;
	int ret;

	if (!dev->parent)
		return -ENODEV;
	priv = dev_get_drvdata(dev->parent);
	if (!priv)
		return -EPROBE_DEFER;

	ret = nnp_pon_resolve_hw_port(priv->primary_hw_port, &pon_hw_port);
	if (ret)
		return ret;

	pon = devm_kzalloc(dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->omci_ring = devm_kcalloc(dev, NNP_PON_OMCI_RING_DEPTH,
				      sizeof(*pon->omci_ring), GFP_KERNEL);
	if (!pon->omci_ring)
		return -ENOMEM;

	pon->core = priv;
	pon->pdev = pdev;
	pon->dev = dev;
	atomic_set(&pon->master_open, 0);
	pon->state_seq = 1U;
	pon->omci_tx_mode = 5U; /* dual_auto */
	pon->omci_ik_mode = ZTE_PON_IK_AFTER_NEXT_TX;
	pon->loid_auth_status = 0xffU;
	mutex_init(&pon->cfg_lock);
	spin_lock_init(&pon->lock);
	spin_lock_init(&pon->lp_fifo_lock);
	spin_lock_init(&pon->cap_lock);
	spin_lock_init(&pon->omci_rx_lock);
	spin_lock_init(&pon->echo_lock);
	init_waitqueue_head(&pon->omci_wq);
	INIT_DELAYED_WORK(&pon->poll_work, nnp_pon_poll_work_fn);

	{
		int init_mode = nnp_pon_param_initial_mode();

		if (init_mode >= 0 && nnp_pon_mode_is_valid((u8)init_mode))
			pon->pon_mode = (u8)init_mode;
		else
			pon->pon_mode = priv->is_zx279132 ? NNP_PON_MODE_GPON :
							    NNP_PON_MODE_XGPON;
	}
	pon->disabled = nnp_pon_param_disable_tx();
	pon->onu_state = 1U;
	pon->onu_id = NNP_PON_ONU_ID_BROADCAST_XGP;
	pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
	pon->gpon_omcc_port = 0xffffU;
	pon->omci_configured_onu_id = 0xffffU;
	nnp_pon_gpon_reset_preamble_defaults(pon);
	pon->default_tcont = 1U;
	pon->default_qid = 0U;
	pon->default_data_gem = 0x0400U;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	pon->vlan_cfg.mode = NNP_PON_VLAN_MODE_PASS;
	pon->vlan_cfg.ani_pbit = NNP_PON_PBIT_PRESERVE;
	pon->serdes_seq_tag = "probe-idle";
	(void)nnp_pon_parse_sn("ZTEG00000001", pon->sn_str, pon->sn8);
	nnp_pon_ploam_fsm_init(&pon->ploam_fsm, pon->pon_mode);
	nnp_pon_ploam_set_credentials(&pon->ploam_fsm, pon->sn8,
				      pon->regid36, pon->pon_tag8);
	nnp_pon_omci_sec_init(&pon->omci_sec, pon->pon_mode);
	(void)nnp_pon_omci_sec_install_ik(&pon->omci_sec,
					  pon->ploam_fsm.pri_keys.omci_ik,
					  NNP_PON_IK_IMMEDIATE);

	pon->keep_txp_gpio_mux =
		of_property_read_bool(dev->of_node, "zte,keep-txp-gpio-mux");
	pon->defer_tx_until_configured =
		of_property_read_bool(dev->of_node,
				      "zte,defer-tx-until-configured");
	pon->gpon_serdes_a0 = 0x55555555U;
	pon->has_gpon_serdes_a0 =
		!of_property_read_u32(dev->of_node, "zte,gpon-serdes-a0",
				      &pon->gpon_serdes_a0);

	/*
	 * Issue #215: keep `GPIOD_ASIS` by default to preserve GN28L97 SRAM;
	 * force `GPIOD_OUT_LOW` only when boot_quiet (`disable_tx=1` or
	 * `zte,defer-tx-until-configured`) requests dark optics across boot.
	 */
	pon->txp_gpio = devm_gpiod_get_optional(
		dev, "txp",
		(pon->disabled || pon->defer_tx_until_configured) ?
		GPIOD_OUT_LOW : GPIOD_ASIS);
	if (IS_ERR(pon->txp_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->txp_gpio),
				     "failed to acquire txp-gpios\n");
	pon->opsd_gpio = devm_gpiod_get_optional(dev, "opsd", GPIOD_IN);
	if (IS_ERR(pon->opsd_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->opsd_gpio),
				     "failed to acquire opsd-gpios\n");
	pon->gpon_txp_gpio = devm_gpiod_get_optional(dev, "gpon-txp",
						     GPIOD_OUT_LOW);
	if (IS_ERR(pon->gpon_txp_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->gpon_txp_gpio),
				     "failed to acquire gpon-txp-gpios\n");
	pon->gpon_mux_gpio = devm_gpiod_get_optional(dev, "gpon-mux",
						     GPIOD_OUT_LOW);
	if (IS_ERR(pon->gpon_mux_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->gpon_mux_gpio),
				     "failed to acquire gpon-mux-gpios\n");
	pon->gpon_los_mux_gpio = devm_gpiod_get_optional(dev, "gpon-los-mux",
							 GPIOD_OUT_LOW);
	if (IS_ERR(pon->gpon_los_mux_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->gpon_los_mux_gpio),
				     "failed to acquire gpon-los-mux-gpios\n");
	pon->has_xgpon_apd_prop =
		of_property_present(dev->of_node, "xgpon-apd-gpios");
	pon->pri_i2c_np = of_parse_phandle(dev->of_node, "zte,pri-i2c", 0);
	pon->gpon_i2c_np = of_parse_phandle(dev->of_node, "zte,gpon-i2c", 0);
	pon->aux_bob_epon = of_property_read_bool(dev->of_node,
						  "zte,aux-bob-epon");
	pon->gpon_ben_polarity_high =
		of_property_read_bool(dev->of_node,
				      "zte,gpon-ben-polarity-high");
	if (pon->gpon_i2c_np || pon->gpon_txp_gpio || pon->gpon_mux_gpio ||
	    pon->gpon_los_mux_gpio)
		pon->has_aux_gpon_bob = true;
	ret = devm_add_action_or_reset(dev, nnp_pon_release_i2c, pon);
	if (ret)
		return ret;
	if (pon->pri_i2c_np)
		pon->pri_i2c_adap =
			of_find_i2c_adapter_by_node(pon->pri_i2c_np);
	if (pon->gpon_i2c_np)
		pon->gpon_i2c_adap =
			of_find_i2c_adapter_by_node(pon->gpon_i2c_np);

	pon->pon_base = devm_ioremap(dev, NNP_PON_MAC_PHYS, NNP_PON_MAC_SIZE);
	pon->serdes_base = devm_ioremap(dev, NNP_PON_SERDES_PHYS,
					NNP_PON_SERDES_SIZE);
	pon->topcrm_base = devm_ioremap(dev, NNP_PON_TOPCRM_PHYS,
					NNP_PON_TOPCRM_SIZE);
	pon->pinctrl_base = devm_ioremap(dev, NNP_PON_PINCTRL_PHYS,
					 NNP_PON_PINCTRL_SIZE);
	if (!pon->pon_base || !pon->serdes_base ||
	    !pon->topcrm_base || !pon->pinctrl_base)
		return -ENOMEM;
	if (priv->is_zx279132) {
		pon->serdes_pll_base = devm_ioremap(
			dev, NNP_PON_SERDES_PLL132_PHYS,
			NNP_PON_SERDES_PLL132_SIZE);
		if (!pon->serdes_pll_base)
			return -ENOMEM;
	}

	nnp_pon_clk_enable(pon);
	pon->orig_pon_top_20 = readl(pon->pon_base + NNP_PON_TOP_MUX20);
	pon->orig_pon_top_68 = readl(pon->pon_base + NNP_PON_TOP_MUX68);
	pon->orig_pon_top_6c = readl(pon->pon_base + NNP_PON_TOP_MUX6C);
	pon->orig_top_saved = true;

	writel(0xffffffffU, pon->pon_base + NNP_PON_TOP_INT_MASK);
	writel(0x000001ffU, pon->pon_base + NNP_PON_LP_INT_MASK);

	pon->pon_irq = platform_get_irq_optional(pdev, 0);
	if (pon->pon_irq > 0) {
		ret = request_irq(pon->pon_irq, nnp_pon_irq_handler,
				  IRQF_SHARED, "nnp-pon", pon);
		if (ret) {
			dev_err(dev, "request_irq(pon=%d) failed: %d\n",
				pon->pon_irq, ret);
			pon->pon_irq = -1;
			return ret;
		}
	}

	ndev = alloc_netdev_mqs(sizeof(*np), "pon", NET_NAME_PREDICTABLE,
				ether_setup, 1, 1);
	if (!ndev) {
		ret = -ENOMEM;
		goto err_irq;
	}
	SET_NETDEV_DEV(ndev, dev);
	ndev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	if (of_get_ethdev_address(dev->of_node, ndev)) {
		if (priv->primary_ndev)
			eth_hw_addr_set(ndev, priv->primary_ndev->dev_addr);
		else
			eth_hw_addr_random(ndev);
	}
	ndev->netdev_ops = &nnp_pon_netdev_ops;
	ndev->ethtool_ops = &nnp_ethtool_ops;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = 2000;
	ndev->hw_features = NETIF_F_RXCSUM | NETIF_F_HW_TC;
	ndev->features |= NETIF_F_RXCSUM | NETIF_F_HIGHDMA | NETIF_F_HW_TC;

	np = netdev_priv(ndev);
	np->core = priv;
	np->hw_port = pon_hw_port;
	np->mac_idx = 0xffU;
	np->is_primary_xmac = false;
	np->is_pon_port = true;

	pon->ndev = ndev;
	pon->epon_stall_recovery = true;
	pon->epon_assigned_llid = 0xffffU;
	priv->pon_hw_port = pon_hw_port;
	priv->pon_is_epon = nnp_pon_mode_is_epon(pon->pon_mode);
	priv->pon_has_vlan_rewrite = false;
	WRITE_ONCE(priv->pon, pon);
	platform_set_drvdata(pdev, pon);

	ret = register_netdev(ndev);
	if (ret) {
		dev_err(dev, "register_netdev('pon0') failed: %d\n", ret);
		goto err_clear_priv;
	}
	netif_carrier_off(ndev);
	WRITE_ONCE(priv->pon_ndev, ndev);

	ret = nnp_pon_uapi_register(pon);
	if (ret) {
		dev_err(dev, "register /dev/zte-pon failed: %d\n", ret);
		WRITE_ONCE(priv->pon_ndev, NULL);
		synchronize_net();
		unregister_netdev(ndev);
		goto err_clear_priv;
	}
	schedule_delayed_work(&pon->poll_work, msecs_to_jiffies(100));

	dev_info(dev,
		 "pon: registered %s hw_port=%u mode=%s irq=%d txp=%s dual_bob=%u apd=%u disabled=%u\n",
		 ndev->name, pon_hw_port, nnp_pon_mode_name(pon->pon_mode),
		 pon->pon_irq, pon->txp_gpio ? "present" : "none",
		 pon->has_aux_gpon_bob ? 1U : 0U,
		 pon->has_xgpon_apd_prop ? 1U : 0U,
		 pon->disabled ? 1U : 0U);
	return 0;

err_clear_priv:
	WRITE_ONCE(priv->pon_ndev, NULL);
	WRITE_ONCE(priv->pon, NULL);
	free_netdev(ndev);
err_irq:
	if (pon->pon_irq > 0)
		free_irq(pon->pon_irq, pon);
	return ret;
}

static void nnp_pon_remove(struct platform_device *pdev)
{
	struct nnp_pon_ctx *pon = platform_get_drvdata(pdev);
	struct nnp_priv *priv;

	if (!pon)
		return;
	priv = pon->core;

	nnp_pon_uapi_unregister(pon);
	if (priv)
		WRITE_ONCE(priv->pon_ndev, NULL);
	if (pon->ndev)
		unregister_netdev(pon->ndev);

	nnp_pon_quiesce(pon);
	if (pon->pon_irq > 0) {
		free_irq(pon->pon_irq, pon);
		pon->pon_irq = -1;
	}

	if (priv) {
		WRITE_ONCE(priv->pon, NULL);
		priv->pon_has_vlan_rewrite = false;
	}
	if (pon->ndev) {
		free_netdev(pon->ndev);
		pon->ndev = NULL;
	}
}

static const struct of_device_id nnp_pon_of_match[] = {
	{ .compatible = "zte,zx279133-pon" },
	{ .compatible = "zte,zx279132-pon" },
	{ }
};

static struct platform_driver nnp_pon_platform_driver = {
	.probe = nnp_pon_probe,
	.remove = nnp_pon_remove,
	.driver = {
		.name = "zx279133-pon",
		.of_match_table = nnp_pon_of_match,
		.dev_groups = nnp_pon_groups,
	},
};

int nnp_pon_driver_register(void)
{
	return platform_driver_register(&nnp_pon_platform_driver);
}

void nnp_pon_driver_unregister(void)
{
	platform_driver_unregister(&nnp_pon_platform_driver);
}

int nnp_pon_populate_child(struct nnp_priv *priv)
{
	struct device_node *pon_np;
	struct platform_device *child_pdev;
	int ret = 0;

	if (!priv || !priv->has_pon_port || !priv->dev)
		return 0;

	pon_np = of_get_child_by_name(priv->dev->of_node, "pon");
	if (!pon_np)
		return 0;

	child_pdev = of_find_device_by_node(pon_np);
	if (child_pdev) {
		if (!READ_ONCE(child_pdev->dev.driver))
			ret = device_attach(&child_pdev->dev) < 0 ? -ENODEV : 0;
		put_device(&child_pdev->dev);
		of_node_put(pon_np);
		return ret;
	}
	of_node_put(pon_np);

	ret = of_platform_populate(priv->dev->of_node, nnp_pon_of_match,
				   NULL, priv->dev);
	if (!ret)
		priv->pon_child_populated = true;
	return ret;
}

void nnp_pon_depopulate_child(struct nnp_priv *priv)
{
	struct device_node *pon_np;
	struct platform_device *child_pdev;

	if (!priv || !priv->has_pon_port || !priv->dev)
		return;

	if (priv->pon_child_populated) {
		of_platform_depopulate(priv->dev);
		priv->pon_child_populated = false;
		return;
	}

	pon_np = of_get_child_by_name(priv->dev->of_node, "pon");
	if (!pon_np)
		return;
	child_pdev = of_find_device_by_node(pon_np);
	if (child_pdev) {
		if (READ_ONCE(child_pdev->dev.driver) ==
		    &nnp_pon_platform_driver.driver)
			device_release_driver(&child_pdev->dev);
		put_device(&child_pdev->dev);
	}
	of_node_put(pon_np);
}

int nnp_pon_resolve_offload_uplink(struct nnp_priv *priv, u16 outer_tci,
				    u16 *out_qid9, u16 *out_gem_id)
{
	struct nnp_pon_ctx *pon;
	u16 vid = outer_tci & 0x0fffU;
	u16 gem_id, tcont, qid, qid9, nflows, i, g;
	unsigned long flags;
	bool is_epon;

	if (!priv || !out_qid9 || !out_gem_id || !priv->has_pon_port)
		return -ENODEV;
	pon = priv->pon;
	if (!pon)
		return -ENODEV;

	spin_lock_irqsave(&pon->lock, flags);
	if (!pon->data_tx_enabled) {
		spin_unlock_irqrestore(&pon->lock, flags);
		return -EAGAIN;
	}

	gem_id = pon->default_data_gem;
	tcont = pon->default_tcont;
	qid = pon->default_qid;
	nflows = pon->flow_count;
	if (nflows > ZTE_PON_MAX_FLOWS)
		nflows = ZTE_PON_MAX_FLOWS;

	for (i = 0U; i < nflows; ++i) {
		const struct zte_pon_flow *fl = &pon->uapi_flows[i];
		u16 f_avid = fl->ani_vid & 0x0fffU;
		u16 f_uvid = fl->uni_vid & 0x0fffU;

		if (fl->multicast)
			continue;
		if (vid != 0U && f_avid != 0U && f_avid != vid &&
		    (f_uvid == 0U || f_uvid != vid))
			continue;
		if (fl->gem_id != 0U)
			gem_id = fl->gem_id;
		break;
	}

	for (g = 0U; g < NNP_PON_MAX_GEMS; ++g) {
		const struct nnp_pon_gem_cfg *gm = &pon->gems[g];

		if (gm->valid && gm->upstream_en && gm->gem_port_id == gem_id) {
			tcont = gm->tcont_idx;
			qid = gm->prio_qid;
			break;
		}
	}

	is_epon = nnp_pon_mode_is_epon(pon->pon_mode);
	spin_unlock_irqrestore(&pon->lock, flags);

	if (!is_epon && (gem_id == 0U || gem_id == 0xffffU))
		return -EAGAIN;

	if (is_epon)
		qid9 = (u16)((((u16)(tcont & 0x1fU)) << 4) | (qid & 0x0fU));
	else
		qid9 = (u16)(((((u16)(tcont & 0x3fU)) << 3) | (qid & 0x07U)) & 0x1ffU);

	*out_qid9 = qid9;
	*out_gem_id = gem_id;
	return 0;
}
