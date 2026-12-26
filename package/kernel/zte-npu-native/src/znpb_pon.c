// SPDX-License-Identifier: GPL-2.0-only
/*
 * znpb_pon.c — Native NPU (`zte-npu-native.ko`) Integrated ZX279133 / ZX279132
 * `pon0` (`hw_port=6`) Subdriver, 6-Mode SerDes & XGMAC/GPON/EPON MAC Engine,
 * O1-O5 PLOAM & Dual-MSK Auto-Lock, T-CONT/DGEM/UGEM/UOPC Provisioning,
 * Pre-Runt 48B OMCI / EPON OAM Ingest, 3-Mode VLAN Fixup & AXI-Safe Quiesce.
 */
#include <linux/clk/zx279133-pll.h>
#include <linux/delay.h>
#include <linux/if_bridge.h>
#include <linux/if_ether.h>
#include <linux/if_vlan.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/random.h>

#include "znpb_pon.h"

static const char *znpb_pon_mode_name(u8 mode);

bool znpb_pon_serdes_hw_ready(const struct znpb_pon_ctx *pon)
{
	return pon && pon->serdes_base && pon->topcrm_base &&
	       (readl(pon->topcrm_base + 0x44U) & BIT(0)) &&
	       (readl(pon->topcrm_base + 0x70U) & GENMASK(1, 0)) == GENMASK(1, 0);
}

bool znpb_pon_los_detected(struct znpb_pon_ctx *pon)
{
	if (!pon)
		return true;
	if (znpb_pon_serdes_hw_ready(pon))
		return !!(readl(pon->serdes_base + 0xe4U) & BIT(0));
	if (pon->opsd_gpio)
		return gpiod_get_value(pon->opsd_gpio) <= 0;
	return false;
}

void znpb_pon_sync_carrier(struct znpb_pon_ctx *pon)
{
	unsigned long flags;
	bool ready;

	if (!pon || !pon->ndev)
		return;
	spin_lock_irqsave(&pon->lock, flags);
	ready = pon->data_tx_enabled &&
		pon->active_data_meta4 != NNP_PON_TX_IDLE_META4 &&
		(nnp_pon_mode_is_epon(pon->pon_mode) || pon->onu_state == 5U);
	spin_unlock_irqrestore(&pon->lock, flags);

	if (netif_running(pon->ndev) && ready)
		netif_carrier_on(pon->ndev);
	else
		netif_carrier_off(pon->ndev);
	znpb_zx279132_sync_xmac1_up_mux(
		((struct znpb_netdev_priv *)netdev_priv(pon->ndev))->core);
}

void znpb_pon_read_ugem_tx_cnt(struct znpb_pon_ctx *pon, u32 *out_pkts)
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

static void znpb_pon_hw_write_tcont(struct znpb_pon_ctx *pon,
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

static void znpb_pon_hw_write_dgem(struct znpb_pon_ctx *pon,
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
		next = attr ? ((cur & BIT(1)) | BIT(0)) : 0U;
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

static void znpb_pon_hw_write_ugem(struct znpb_pon_ctx *pon,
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

static void znpb_pon_hw_write_uc_and_ugem_key(struct znpb_pon_ctx *pon,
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

static void znpb_pon_hw_send_ploam48(struct znpb_pon_ctx *pon,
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

int znpb_pon_provision_tcont(struct znpb_pon_ctx *pon, u8 tcont_idx,
			     u16 alloc_id, bool enable)
{
	unsigned long flags;

	if (!pon || tcont_idx > NNP_PON_MAX_UOPC_DATA_TCONTS)
		return -EINVAL;
	if (enable && tcont_idx > 0U && alloc_id < 256U)
		return -EINVAL;

	znpb_pon_hw_write_tcont(pon, tcont_idx, alloc_id, enable);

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

int znpb_pon_provision_gem(struct znpb_pon_ctx *pon, u16 gem_id,
			   u8 tcont_idx, u8 prio_qid,
			   bool ds_en, bool us_en, bool aes_en)
{
	unsigned long flags;
	u32 meta4 = NNP_PON_TX_IDLE_META4;
	unsigned int slot, free_slot = ZNPB_PON_MAX_GEMS;

	if (!pon || tcont_idx > NNP_PON_MAX_UOPC_DATA_TCONTS || prio_qid > 7U)
		return -EINVAL;
	if (pon->pon_mode == NNP_PON_MODE_GPON && gem_id >= 4096U)
		return -EINVAL;

	/*
	 * XGMAC DGEM CAM (`0x5881c`): BIT(1)=valid/enable, BIT(0)=multicast.
	 * Unicast GEM writes `2U`, multicast-only GEM writes `3U`, disable `0U`.
	 * UGEM AES (`0x5a01c`) is gated by active XGMAC key bit (`0x5a040 BIT(2)`).
	 */
	znpb_pon_hw_write_dgem(pon, gem_id,
			       ds_en ? (us_en ? 2U : 3U) : 0U);
	if (us_en) {
		bool eff_aes = aes_en;

		if (nnp_pon_mode_is_xgmac(pon->pon_mode) && pon->pon_base)
			eff_aes = aes_en &&
				  !!(readl(pon->pon_base + 0x5a040U) & BIT(2));
		else if (pon->pon_mode == NNP_PON_MODE_GPON)
			eff_aes = aes_en && (pon->ploam_fsm.keys_derived != 0U);
		znpb_pon_hw_write_ugem(pon, gem_id, eff_aes);
	} else if (ds_en && pon->pon_mode == NNP_PON_MODE_GPON) {
		znpb_pon_hw_write_ugem(pon, gem_id, false);
	}

	spin_lock_irqsave(&pon->lock, flags);
	for (slot = 0; slot < ZNPB_PON_MAX_GEMS; ++slot) {
		if (pon->gems[slot].valid &&
		    pon->gems[slot].gem_port_id == gem_id) {
			free_slot = slot;
			break;
		}
		if (free_slot == ZNPB_PON_MAX_GEMS && !pon->gems[slot].valid)
			free_slot = slot;
	}
	if (free_slot < ZNPB_PON_MAX_GEMS) {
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

	znpb_pon_sync_carrier(pon);
	return 0;
}

void znpb_pon_clear_stale_data_hw(struct znpb_pon_ctx *pon)
{
	unsigned long flags;
	unsigned int slot;
	u8 tc;

	if (!pon)
		return;

	for (tc = 1U; tc <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++tc) {
		if (pon->tconts[tc].valid)
			znpb_pon_hw_write_tcont(pon, tc, 0U, false);
	}
	for (slot = 0U; slot < ZNPB_PON_MAX_GEMS; ++slot) {
		u16 gid = pon->gems[slot].gem_port_id;

		if (!pon->gems[slot].valid ||
		    gid == pon->omcc_gem_id || gid == pon->onu_id)
			continue;
		znpb_pon_hw_write_ugem(pon, gid, false);
		znpb_pon_hw_write_dgem(pon, gid, 0U);
	}

	spin_lock_irqsave(&pon->lock, flags);
	for (tc = 1U; tc <= NNP_PON_MAX_UOPC_DATA_TCONTS; ++tc) {
		pon->tconts[tc].valid = false;
		pon->tconts[tc].alloc_id = 0U;
		pon->ploam_fsm.data_alloc_ids[tc - 1U] = 0U;
	}
	for (slot = 0U; slot < ZNPB_PON_MAX_GEMS; ++slot) {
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

static void znpb_pon_clk_enable(struct znpb_pon_ctx *pon)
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

void znpb_pon_set_tx_power(struct znpb_pon_ctx *pon, bool enable)
{
	u32 val, next;

	if (!pon)
		return;
	if (pon->emergency_stop)
		enable = false;

	if (pon->pinctrl_base) {
		if (pon->core && pon->core->is_zx279132) {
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
		gpiod_direction_output(pon->txp_gpio, enable ? 1 : 0);
	pon->tx_laser_enabled = enable;
}

static void znpb_pon_hw_set_state(struct znpb_pon_ctx *pon,
				  u8 state, u16 onu_id)
{
	u16 clean_id = (onu_id < 0x3feU) ? onu_id : 0x3ffU;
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
	}

	if (state == 5U) {
		val = readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
		writel((val & ~BIT(0)) | BIT(16),
		       pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
		pon->next_o5_wd_jiffies = jiffies + msecs_to_jiffies(200);
	} else if (!nnp_pon_mode_is_epon(pon->pon_mode)) {
		val = readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
		writel(val & ~BIT(16),
		       pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
	}
}

static void znpb_pon_hw_set_upstream(struct znpb_pon_ctx *pon, bool enable)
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

static void znpb_pon_hw_set_sn_alloc_en(struct znpb_pon_ctx *pon, bool en)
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

static void znpb_pon_hw_update_sn_mic(struct znpb_pon_ctx *pon)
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

static void znpb_pon_hw_update_reg_mic(struct znpb_pon_ctx *pon, u8 seq_no)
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

static void znpb_pon_hw_update_ack_mic(struct znpb_pon_ctx *pon, u8 seq_no)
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

static void znpb_pon_hw_set_eqd(struct znpb_pon_ctx *pon, u32 eqd, u8 flag)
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

	mac_mode = readl(pon->pon_base + ZNPB_PON_TOP_MAC_MODE) & 0x7U;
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

static void znpb_pon_hw_set_profile(struct znpb_pon_ctx *pon,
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

static void znpb_pon_hw_init_omci_fifo(struct znpb_pon_ctx *pon)
{
	void __iomem *lp;
	int i;

	if (!pon || !pon->pon_base)
		return;
	lp = pon->pon_base + ZNPB_PON_LP_CTRL;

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
	writel((readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24) & ~BIT(0)) |
	       BIT(16), pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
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
			   pon->omcc_gem_id : pon->onu_id;

		if (nnp_pon_mode_is_xgmac(pon->pon_mode))
			writel(pon->onu_id, pon->pon_base + 0x59200U);
		znpb_pon_hw_write_tcont(pon, 0U, pon->onu_id, true);
		znpb_pon_hw_write_dgem(pon, omcc, 2U);
		znpb_pon_hw_write_ugem(pon, omcc, false);
		writel(omcc, pon->pon_base + 0x140008U);
	}
	if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
		znpb_pon_hw_write_dgem(pon, 0x3ffU, 1U);
		znpb_pon_hw_write_dgem(pon, 0x3feU, 1U);
	}
}

void znpb_pon_hw_apply_credentials(struct znpb_pon_ctx *pon)
{
	unsigned int i;

	if (!pon || !pon->pon_base || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	writel(get_unaligned_be32(&pon->sn8[0]), pon->pon_base + 0x598d8U);
	writel(get_unaligned_be32(&pon->sn8[4]), pon->pon_base + 0x598dcU);
	for (i = 0; i < 9U; ++i)
		writel(get_unaligned_be32(&pon->regid36[4U * i]),
		       pon->pon_base + 0x59854U + 4U * i);

	znpb_pon_hw_set_sn_alloc_en(pon, !pon->emergency_stop);
	znpb_pon_hw_set_state(pon, pon->emergency_stop ? 7U : 1U, 0x3ffU);
	writel(readl(pon->pon_base + 0x58400U) | BIT(0),
	       pon->pon_base + 0x58400U);
	znpb_pon_hw_update_sn_mic(pon);
	znpb_pon_hw_update_reg_mic(pon, 0U);
}

void znpb_pon_hw_finish_datapath(struct znpb_pon_ctx *pon, u16 primary_gem,
				 bool have_primary)
{
	if (!pon || !pon->pon_base || !pon->mac_initialized)
		return;
	if (nnp_pon_mode_is_xgmac(pon->pon_mode)) {
		writel(readl(pon->pon_base + 0x58800U) | 0x0dU,
		       pon->pon_base + 0x58800U);
		znpb_pon_hw_write_dgem(pon, 0x3ffU, 1U);
		znpb_pon_hw_write_dgem(pon, 0x3feU, 1U);
	}
	if (have_primary)
		writel(primary_gem, pon->pon_base + 0x140004U);
}

int znpb_pon_hw_apply_mode(struct znpb_pon_ctx *pon, u8 mode, bool force)
{
	const struct znpb_pon_serdes_desc *desc;
	unsigned long flags;
	unsigned int i;
	bool keep_profile, runtime_reinit;
	u32 val;
	int ret;

	if (!pon || !pon->core || !nnp_pon_mode_is_valid(mode))
		return -EINVAL;

	runtime_reinit = pon->mac_initialized;
	WRITE_ONCE(pon->mac_initialized, false);
	writel(0xffffffffU, pon->pon_base + ZNPB_PON_TOP_INT_MASK);
	znpb_pon_clk_enable(pon);

	if (!pon->orig_top_saved) {
		pon->orig_pon_top_20 = readl(pon->pon_base + ZNPB_PON_TOP_MUX20);
		pon->orig_pon_top_68 = readl(pon->pon_base + ZNPB_PON_TOP_MUX68);
		pon->orig_pon_top_6c = readl(pon->pon_base + ZNPB_PON_TOP_MUX6C);
		pon->orig_top_saved = true;
	}

	desc = znpb_pon_serdes_lookup(pon->core->is_zx279132, &mode);
	keep_profile = !pon->core->is_zx279132 && !runtime_reinit &&
		       !force && mode == NNP_PON_MODE_XGPON &&
		       (readl(pon->serdes_base + 0xd0U) & BIT(0));

	if (runtime_reinit || !keep_profile) {
		bool serdes_live = !!(readl(pon->serdes_base + 0xd0U) & BIT(0));

		if (runtime_reinit || serdes_live)
			znpb_pon_serdes_isolate(pon);
		val = readl(pon->pon_base + ZNPB_PON_TOP_MAC_MODE);
		writel((val & ~0x10fU) | (desc->mac_mode & 0xfU),
		       pon->pon_base + ZNPB_PON_TOP_MAC_MODE);
		(void)readl(pon->pon_base + ZNPB_PON_TOP_MAC_MODE);
		if (runtime_reinit || serdes_live)
			msleep(200);
	}

	ret = znpb_pon_serdes_apply(pon, desc, keep_profile, force);
	if (ret)
		return ret;

	if (nnp_pon_mode_is_xgmac(mode)) {
		u16 sn_alloc = (mode == NNP_PON_MODE_XGSPON) ? 0x03feU : 0x03ffU;

		writel(readl(pon->pon_base + 0x58000U) | 0x1fU,
		       pon->pon_base + 0x58000U);
		udelay(200);
		writel((readl(pon->pon_base + ZNPB_PON_TOP_MAC_MODE) & ~0x10fU) |
		       (desc->mac_mode & 0xfU),
		       pon->pon_base + ZNPB_PON_TOP_MAC_MODE);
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
			       pon->pon_base + ZNPB_PON_TOP_MUX20);
			writel(pon->orig_pon_top_6c,
			       pon->pon_base + ZNPB_PON_TOP_MUX6C);
		}
		val = pon->orig_top_saved ? pon->orig_pon_top_68 :
					    readl(pon->pon_base + ZNPB_PON_TOP_MUX68);
		writel(val & ~0xcU, pon->pon_base + ZNPB_PON_TOP_MUX68);
		writel(readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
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
		writel(1U, pon->pon_base + 0x80U);
		writel(readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
		writel(readl(pon->pon_base + ZNPB_PON_TOP_GPON_RAM_INIT) | 0xfU,
		       pon->pon_base + ZNPB_PON_TOP_GPON_RAM_INIT);
		(void)readl_poll_timeout(
			pon->pon_base + ZNPB_PON_TOP_GPON_RAM_INIT,
			val, !(val & 0xfU), 10, 10000);
		val = readl(pon->pon_base + 0x84000U);
		val = (val & ~(GENMASK(10, 8) | GENMASK(6, 4))) |
		      (5U << 8) | (2U << 4) | BIT(16) | BIT(1) | BIT(0);
		writel(val, pon->pon_base + 0x84000U);
		writel((readl(pon->pon_base + 0x84024U) & ~0xfU) | BIT(3),
		       pon->pon_base + 0x84024U);
		writel(BIT(0), pon->pon_base + 0x90000U);
		writel((readl(pon->pon_base + 0x90004U) & ~0x3fffU) | 2000U,
		       pon->pon_base + 0x90004U);
	} else {
		writel(readl(pon->pon_base + ZNPB_PON_TOP_CLK_GATE24) &
		       ~(BIT(16) | BIT(0)),
		       pon->pon_base + ZNPB_PON_TOP_CLK_GATE24);
	}

	if (runtime_reinit)
		msleep(200);
	znpb_pon_serdes_unlock(pon);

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
	pon->onu_state = pon->ploam_fsm.onu_state;
	pon->onu_id = pon->ploam_fsm.onu_id;
	pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
	pon->active_data_meta4 = NNP_PON_TX_IDLE_META4;
	pon->data_tx_enabled = false;
	pon->service_ready = false;
	pon->emergency_stop = false;
	pon->active_tx_path = 0U;
	pon->o5_5949c_primed = false;
	WRITE_ONCE(pon->mac_initialized, true);
	spin_unlock_irqrestore(&pon->lock, flags);

	if (nnp_pon_mode_is_xgmac(mode)) {
		znpb_pon_hw_apply_credentials(pon);
		writel(~(u32)BIT(7), pon->pon_base + ZNPB_PON_TOP_INT_MASK);
	}
	znpb_pon_set_tx_power(pon, true);

	dev_info(pon->dev,
		 "pon: init mode=%s seq=%s pll=%#x rx=%#x\n",
		 znpb_pon_mode_name(mode),
		 pon->serdes_seq_tag ? pon->serdes_seq_tag : "-",
		 readl(pon->serdes_base + 0xd0U),
		 readl(pon->serdes_base + 0xe4U));
	znpb_pon_sync_carrier(pon);
	return 0;
}

static void znpb_pon_poll_xgmac_locked(struct znpb_pon_ctx *pon)
{
	unsigned long flags;
	u8 ds48[48], rand16[16];
	int budget = 16;

	if (!pon->mac_initialized || !nnp_pon_mode_is_xgmac(pon->pon_mode))
		return;

	{
		u32 st10 = readl(pon->pon_base + 0x58010U);

		if (st10) {
			writel(st10, pon->pon_base + 0x58010U);
			if (st10 & BIT(3))
				pon->sn_burst_tx_cnt++;
		}
	}

	/* 200ms O5 `0x5949c` stall recovery (`zte_xgpon.ko`) */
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

	if (pon->ploam_fsm.onu_state == 1U && !pon->emergency_stop) {
		writel(readl(pon->pon_base + 0x58400U) | BIT(0),
		       pon->pon_base + 0x58400U);
		pon->ploam_fsm.onu_state = 3U;
		spin_lock_irqsave(&pon->lock, flags);
		pon->onu_state = 3U;
		pon->onu_id = 0x3ffU;
		spin_unlock_irqrestore(&pon->lock, flags);
		znpb_pon_hw_set_state(pon, 3U, 0x3ffU);
		znpb_pon_hw_update_sn_mic(pon);
		znpb_pon_set_tx_power(pon, true);
		znpb_pon_hw_set_upstream(pon, true);
		znpb_pon_hw_set_sn_alloc_en(pon, true);
		znpb_pon_uapi_notify_state(pon);
	} else if (pon->ploam_fsm.onu_state == 3U && !pon->emergency_stop) {
		if (!(readl(pon->pon_base + 0x59800U) & BIT(1)) ||
		    !(readl(pon->pon_base + 0x594b4U) & BIT(30)) ||
		    !pon->tx_laser_enabled) {
			znpb_pon_hw_update_sn_mic(pon);
			znpb_pon_set_tx_power(pon, true);
			znpb_pon_hw_set_upstream(pon, true);
			znpb_pon_hw_set_sn_alloc_en(pon, true);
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
			znpb_pon_hw_set_profile(pon, ds48);
			if (pon->ploam_fsm.onu_state <= 3U)
				znpb_pon_hw_update_sn_mic(pon);
		}
		if (ds48[2] == NNP_PON_PLOAM_DS_KEY_CONTROL && ds48[5] == 0U)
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
				znpb_pon_clear_stale_data_hw(pon);
			pon->onu_id = nid;
			znpb_pon_hw_update_reg_mic(pon, 0U);
			znpb_pon_hw_update_ack_mic(pon, 0U);
			(void)znpb_pon_provision_tcont(pon, 0U, nid, true);
			znpb_pon_hw_write_dgem(pon, nid, 2U);
			znpb_pon_hw_write_ugem(pon, nid, false);
			writel(nid, pon->pon_base + 0x59200U);
			znpb_pon_hw_set_sn_alloc_en(pon, false);
			znpb_pon_hw_set_state(pon, pon->ploam_fsm.onu_state, nid);
			dev_info(pon->dev, "pon: O%u onu_id=%u\n",
				 pon->ploam_fsm.onu_state, nid);
		}
		if (act & NNP_PON_ACT_PROG_TCONT) {
			(void)znpb_pon_provision_tcont(
				pon, pon->ploam_out.tcont_slot,
				pon->ploam_out.tcont_alloc_id,
				pon->ploam_out.tcont_enable != 0U);
		}
		if (act & NNP_PON_ACT_PROG_EQD) {
			u32 raw_eqd = get_unaligned_be32(&ds48[5]);

			znpb_pon_hw_set_eqd(pon, raw_eqd, ds48[4]);
			znpb_pon_hw_update_ack_mic(pon, ds48[3]);
			if (prev_st != 5U && pon->ploam_fsm.onu_state == 5U) {
				pon->onu_id = pon->ploam_fsm.onu_id;
				znpb_pon_hw_init_omci_fifo(pon);
				znpb_pon_hw_set_state(pon, 5U, pon->onu_id);
				dev_info(pon->dev,
					 "pon: O5 onu_id=%u eqd=%u\n",
					 pon->onu_id, pon->hw_eqd);
			}
		}
		if (act & NNP_PON_ACT_PROG_UC_KEY)
			znpb_pon_hw_write_uc_and_ugem_key(
				pon, pon->ploam_out.uc_key_idx,
				pon->ploam_out.uc_key16);
		if (act & NNP_PON_ACT_EMERGENCY_STOP) {
			pon->emergency_stop = true;
			znpb_pon_set_tx_power(pon, false);
			znpb_pon_hw_set_sn_alloc_en(pon, false);
			znpb_pon_hw_set_state(pon, 7U, 0x3ffU);
		}
		if (act & NNP_PON_ACT_RESET_TO_O1) {
			znpb_pon_clear_stale_data_hw(pon);
			writel(0U, pon->pon_base + 0x59200U);
			writel(0U, pon->pon_base + 0x59410U);
			pon->hw_eqd = 0U;
			znpb_pon_hw_set_state(pon, 1U, 0x3ffU);
			znpb_pon_hw_set_sn_alloc_en(pon, !pon->emergency_stop);
		}
		if (act & NNP_PON_ACT_SEND_PLOAM) {
			if (pon->ploam_out.tx_ploam48[2] == 0x02U)
				znpb_pon_hw_update_reg_mic(pon, ds48[3]);
			else if (pon->ploam_out.tx_ploam48[2] == 0x09U)
				znpb_pon_hw_update_ack_mic(pon, ds48[3]);
			znpb_pon_hw_send_ploam48(pon, pon->ploam_out.tx_ploam48);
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
			znpb_pon_sync_carrier(pon);
			if (state_changed)
				znpb_pon_uapi_notify_state(pon);
		}
	}
}

static void znpb_pon_poll_work_fn(struct work_struct *work)
{
	struct znpb_pon_ctx *pon =
		container_of(to_delayed_work(work),
			     struct znpb_pon_ctx, poll_work);

	if (READ_ONCE(pon->stopping))
		return;

	mutex_lock(&pon->cfg_lock);
	if (!READ_ONCE(pon->stopping)) {
		znpb_pon_poll_xgmac_locked(pon);
		if (pon->mac_initialized && pon->pon_base &&
		    nnp_pon_mode_is_xgmac(pon->pon_mode))
			writel(~(u32)BIT(7), pon->pon_base + ZNPB_PON_TOP_INT_MASK);
	}
	mutex_unlock(&pon->cfg_lock);

	if (!READ_ONCE(pon->stopping))
		schedule_delayed_work(&pon->poll_work, msecs_to_jiffies(50));
}

static int znpb_pon_ndo_open(struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;
	struct znpb_pon_ctx *pon = priv ? priv->pon : NULL;

	if (!pon)
		return -ENODEV;

	znpb_pon_sync_carrier(pon);
	netif_start_queue(ndev);
	return 0;
}

static int znpb_pon_ndo_stop(struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;

	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	if (priv) {
		znpb_zx279132_sync_xmac1_up_mux(priv);
		znpb_flow_offload_flush_port(priv, np->hw_port);
	}
	return 0;
}

static const struct net_device_ops znpb_pon_netdev_ops = {
	.ndo_open		= znpb_pon_ndo_open,
	.ndo_stop		= znpb_pon_ndo_stop,
	.ndo_start_xmit		= znpb_netdev_xmit,
	.ndo_features_check	= znpb_features_check,
	.ndo_get_stats64	= dev_get_tstats64,
	.ndo_set_mac_address	= eth_mac_addr,
	.ndo_validate_addr	= eth_validate_addr,
	.ndo_setup_tc		= znpb_ndo_setup_tc,
};

static irqreturn_t znpb_pon_irq_handler(int irq, void *data)
{
	struct znpb_pon_ctx *pon = data;
	u32 st;

	if (!pon || !pon->pon_base)
		return IRQ_NONE;
	st = readl(pon->pon_base + ZNPB_PON_TOP_INT_STATUS);
	if (!st)
		return IRQ_NONE;
	pon->irq_cnt++;
	writel(readl(pon->pon_base + ZNPB_PON_TOP_INT_MASK) | st,
	       pon->pon_base + ZNPB_PON_TOP_INT_MASK);
	writel(st, pon->pon_base + ZNPB_PON_TOP_INT_STATUS);
	if (!READ_ONCE(pon->stopping))
		mod_delayed_work(system_wq, &pon->poll_work, 0);
	return IRQ_HANDLED;
}

/*
 * AXI-Safe PON Teardown Law (`FG-130` / Issue #215):
 *   - Stop `poll_work`, mask `0x44 = 0xffffffff` and `PON_LP` (`0x280054=0x1ff, 0x280000=0`).
 *   - Restore `orig_pon_top_{20,68,6c}` mux registers.
 *   - NEVER trigger `pon_base + 0x58000` soft-reset and NEVER clear
 *     `serdes_base + 0x54 BIT(0)` while `pon_route=1`, avoiding AXI bus hang!
 */
void znpb_pon_quiesce(struct znpb_pon_ctx *pon)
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
		writel(0xffffffffU, pon->pon_base + ZNPB_PON_TOP_INT_MASK);
		writel(0x000001ffU, pon->pon_base + ZNPB_PON_LP_INT_MASK);
		writel(0x00000000U, pon->pon_base + ZNPB_PON_LP_CTRL);
		if (pon->pon_mode == NNP_PON_MODE_GPON)
			writel(0U, pon->pon_base + ZNPB_PON_GPON_TX_CTRL);
		if (pon->orig_top_saved) {
			writel(pon->orig_pon_top_20,
			       pon->pon_base + ZNPB_PON_TOP_MUX20);
			writel(pon->orig_pon_top_68,
			       pon->pon_base + ZNPB_PON_TOP_MUX68);
			writel(pon->orig_pon_top_6c,
			       pon->pon_base + ZNPB_PON_TOP_MUX6C);
		}
	}
	if (pon->txp_gpio && pon->tx_laser_enabled) {
		gpiod_set_value_cansleep(pon->txp_gpio, 0);
		pon->tx_laser_enabled = false;
	}
}

void znpb_pon_rx_ctrl_ingest(struct znpb_priv *priv,
			     const struct nnp_pon_rx_ctrl_info *info,
			     const u8 *payload, u32 raw_w1)
{
	struct znpb_pon_ctx *pon;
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
	znpb_pon_uapi_record_cap(pon, ring_src, (u16)ring_len, 1U, mic_ok);

	spin_lock_irqsave(&pon->omci_rx_lock, flags);
	if (pon->omci_count < ZNPB_PON_OMCI_RING_DEPTH) {
		struct znpb_pon_omci_msg *slot =
			&pon->omci_ring[pon->omci_tail];

		slot->len = (u16)ring_len;
		slot->kind = info->kind;
		slot->mic_ok = mic_ok ? 1U : 0U;
		slot->raw_w1 = raw_w1;
		memcpy(slot->data, ring_src, ring_len);
		pon->omci_tail = (pon->omci_tail + 1U) &
				 (ZNPB_PON_OMCI_RING_DEPTH - 1U);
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

static u16 znpb_pon_extract_skb_vid(const struct sk_buff *skb)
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

static u32 znpb_pon_bcast_digest32(const struct sk_buff *skb, u16 *out_vid)
{
	u32 off = 12U, h = 2166136261U, end, i;
	u16 proto;

	*out_vid = znpb_pon_extract_skb_vid(skb);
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

void znpb_pon_record_bcast_tx(struct znpb_priv *priv, const struct sk_buff *skb)
{
	struct znpb_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	struct znpb_pon_echo_slot *sl;
	u32 digest32;
	u16 vid = 0U;
	u8 bkt, way;

	if (!pon || !pon->ndev || !skb || skb->len < ETH_HLEN ||
	    !netif_is_bridge_port(pon->ndev) ||
	    !is_multicast_ether_addr(skb->data))
		return;

	digest32 = znpb_pon_bcast_digest32(skb, &vid);
	bkt = (u8)((skb->data[11] ^ vid ^ (digest32 & 0xffU)) &
		   (ZNPB_PON_ECHO_BUCKETS - 1U));

	spin_lock_bh(&pon->echo_lock);
	for (way = 0U; way < ZNPB_PON_ECHO_WAYS; ++way) {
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

bool znpb_pon_should_drop_bcast_echo(struct znpb_priv *priv,
				     const struct sk_buff *skb)
{
	struct znpb_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	unsigned long now = jiffies;
	u32 digest32;
	u16 vid = 0U;
	u8 bkt, way;
	bool drop = false;

	if (!pon || !pon->ndev || !skb || skb->len < ETH_HLEN ||
	    !netif_is_bridge_port(pon->ndev) ||
	    !is_multicast_ether_addr(skb->data))
		return false;

	digest32 = znpb_pon_bcast_digest32(skb, &vid);
	bkt = (u8)((skb->data[11] ^ vid ^ (digest32 & 0xffU)) &
		   (ZNPB_PON_ECHO_BUCKETS - 1U));

	spin_lock_bh(&pon->echo_lock);
	for (way = 0U; way < ZNPB_PON_ECHO_WAYS; ++way) {
		struct znpb_pon_echo_slot *sl = &pon->echo_ring[bkt][way];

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

bool znpb_pon_select_tx_meta4(struct znpb_priv *priv, struct sk_buff *skb,
			      u32 *out_meta4)
{
	struct znpb_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
	unsigned long flags;
	u32 meta4 = NNP_PON_TX_IDLE_META4;
	u16 vid, gem_id;
	u8 qid, tcont, use_q;
	bool ok = false;

	if (!pon || !out_meta4)
		return false;

	qid = (u8)(skb->priority & 0x7U);
	vid = znpb_pon_extract_skb_vid(skb);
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
						for (g = 0U; g < ZNPB_PON_MAX_GEMS; ++g) {
							const struct znpb_pon_gem_cfg *gm =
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

int znpb_pon_tx_vlan_fixup(struct znpb_priv *priv, struct sk_buff **pskb)
{
	struct znpb_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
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

int znpb_pon_rx_vlan_fixup(struct znpb_priv *priv, struct sk_buff *skb)
{
	struct znpb_pon_ctx *pon = priv ? READ_ONCE(priv->pon) : NULL;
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

static const char *znpb_pon_mode_name(u8 mode)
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
	struct znpb_pon_ctx *pon = dev_get_drvdata(dev);
	struct znpb_priv *priv;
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

	los = znpb_pon_los_detected(pon);

	{
		int len = 0;

		len += sysfs_emit_at(buf, len,
				     "driver: zte-npu-native\n"
				     "netdev: %s\n"
				     "hw_port: %u\n"
				     "pon_mode: %s (%u)\n"
				     "serdes_seq: %s\n",
				     pon->ndev ? pon->ndev->name : "pon",
				     priv->pon_hw_port,
				     znpb_pon_mode_name(mode), mode,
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
			bool sds_ok = znpb_pon_serdes_hw_ready(pon);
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
				readl(pon->pon_base + ZNPB_PON_TOP_INT_STATUS),
				readl(pon->pon_base + ZNPB_PON_TOP_INT_MASK),
				s20, s2c, sd0, se4,
				xg[0], xg[1], xg[2], xg[3],
				xg[4], xg[5], xg[6], xg[7]);
		}
		return len;
	}
}
static DEVICE_ATTR_RO(pon_status);

static struct attribute *znpb_pon_attrs[] = {
	&dev_attr_pon_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(znpb_pon);

static int znpb_pon_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct znpb_priv *priv;
	struct znpb_pon_ctx *pon;
	struct net_device *ndev;
	struct znpb_netdev_priv *np;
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

	pon->omci_ring = devm_kcalloc(dev, ZNPB_PON_OMCI_RING_DEPTH,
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
	INIT_DELAYED_WORK(&pon->poll_work, znpb_pon_poll_work_fn);

	pon->pon_mode = priv->is_zx279132 ? NNP_PON_MODE_GPON :
					    NNP_PON_MODE_XGPON;
	pon->onu_state = 1U;
	pon->onu_id = NNP_PON_ONU_ID_BROADCAST_XGP;
	pon->omcc_gem_id = NNP_PON_OMCC_DEFAULT_GEM;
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

	/* Issue #215: `GPIOD_ASIS` preserves GN28L97 EEPROM-less BOSA SRAM! */
	pon->txp_gpio = devm_gpiod_get_optional(dev, "txp", GPIOD_ASIS);
	if (IS_ERR(pon->txp_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->txp_gpio),
				     "failed to acquire txp-gpios\n");
	pon->opsd_gpio = devm_gpiod_get_optional(dev, "opsd", GPIOD_IN);
	if (IS_ERR(pon->opsd_gpio))
		return dev_err_probe(dev, PTR_ERR(pon->opsd_gpio),
				     "failed to acquire opsd-gpios\n");

	pon->pon_base = devm_ioremap(dev, ZNPB_PON_MAC_PHYS, ZNPB_PON_MAC_SIZE);
	pon->serdes_base = devm_ioremap(dev, ZNPB_PON_SERDES_PHYS,
					ZNPB_PON_SERDES_SIZE);
	pon->topcrm_base = devm_ioremap(dev, ZNPB_PON_TOPCRM_PHYS,
					ZNPB_PON_TOPCRM_SIZE);
	pon->pinctrl_base = devm_ioremap(dev, ZNPB_PON_PINCTRL_PHYS,
					 ZNPB_PON_PINCTRL_SIZE);
	if (!pon->pon_base || !pon->serdes_base ||
	    !pon->topcrm_base || !pon->pinctrl_base)
		return -ENOMEM;
	if (priv->is_zx279132) {
		pon->serdes_pll_base = devm_ioremap(
			dev, ZNPB_PON_SERDES_PLL132_PHYS,
			ZNPB_PON_SERDES_PLL132_SIZE);
		if (!pon->serdes_pll_base)
			return -ENOMEM;
	}

	znpb_pon_clk_enable(pon);
	pon->orig_pon_top_20 = readl(pon->pon_base + ZNPB_PON_TOP_MUX20);
	pon->orig_pon_top_68 = readl(pon->pon_base + ZNPB_PON_TOP_MUX68);
	pon->orig_pon_top_6c = readl(pon->pon_base + ZNPB_PON_TOP_MUX6C);
	pon->orig_top_saved = true;

	writel(0xffffffffU, pon->pon_base + ZNPB_PON_TOP_INT_MASK);
	writel(0x000001ffU, pon->pon_base + ZNPB_PON_LP_INT_MASK);

	pon->pon_irq = platform_get_irq_optional(pdev, 0);
	if (pon->pon_irq > 0) {
		ret = request_irq(pon->pon_irq, znpb_pon_irq_handler, 0,
				  "zte-npu-native-pon", pon);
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
	ndev->tstats = devm_netdev_alloc_pcpu_stats(dev, struct pcpu_sw_netstats);
	if (!ndev->tstats) {
		ret = -ENOMEM;
		goto err_free_ndev;
	}
	if (of_get_ethdev_address(dev->of_node, ndev)) {
		if (priv->primary_ndev)
			eth_hw_addr_set(ndev, priv->primary_ndev->dev_addr);
		else
			eth_hw_addr_random(ndev);
	}
	ndev->netdev_ops = &znpb_pon_netdev_ops;
	ndev->ethtool_ops = &znpb_ethtool_ops;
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
	priv->pon_hw_port = pon_hw_port;
	priv->pon_is_epon = nnp_pon_mode_is_epon(pon->pon_mode);
	priv->pon_has_vlan_rewrite = false;
	WRITE_ONCE(priv->pon_ndev, ndev);
	WRITE_ONCE(priv->pon, pon);
	platform_set_drvdata(pdev, pon);

	ret = register_netdev(ndev);
	if (ret) {
		dev_err(dev, "register_netdev('pon0') failed: %d\n", ret);
		goto err_clear_priv;
	}
	netif_carrier_off(ndev);

	ret = znpb_pon_uapi_register(pon);
	if (ret) {
		dev_err(dev, "register /dev/zte-pon failed: %d\n", ret);
		unregister_netdev(ndev);
		goto err_clear_priv;
	}
	schedule_delayed_work(&pon->poll_work, msecs_to_jiffies(100));

	dev_info(dev,
		 "pon: registered %s hw_port=%u mode=%s irq=%d txp=%s\n",
		 ndev->name, pon_hw_port, znpb_pon_mode_name(pon->pon_mode),
		 pon->pon_irq, pon->txp_gpio ? "present" : "none");
	return 0;

err_clear_priv:
	WRITE_ONCE(priv->pon_ndev, NULL);
	WRITE_ONCE(priv->pon, NULL);
err_free_ndev:
	free_netdev(ndev);
err_irq:
	if (pon->pon_irq > 0)
		free_irq(pon->pon_irq, pon);
	return ret;
}

static void znpb_pon_remove(struct platform_device *pdev)
{
	struct znpb_pon_ctx *pon = platform_get_drvdata(pdev);
	struct znpb_priv *priv;

	if (!pon)
		return;
	priv = pon->core;

	znpb_pon_uapi_unregister(pon);
	if (pon->ndev)
		unregister_netdev(pon->ndev);

	znpb_pon_quiesce(pon);
	if (pon->pon_irq > 0) {
		free_irq(pon->pon_irq, pon);
		pon->pon_irq = -1;
	}

	if (priv) {
		WRITE_ONCE(priv->pon_ndev, NULL);
		WRITE_ONCE(priv->pon, NULL);
		priv->pon_has_vlan_rewrite = false;
	}
	if (pon->ndev) {
		free_netdev(pon->ndev);
		pon->ndev = NULL;
	}
}

static const struct of_device_id znpb_pon_of_match[] = {
	{ .compatible = "zte,zx279133-pon" },
	{ .compatible = "zte,zx279132-pon" },
	{ }
};

static struct platform_driver znpb_pon_platform_driver = {
	.probe = znpb_pon_probe,
	.remove = znpb_pon_remove,
	.driver = {
		.name = "zx279133-pon",
		.of_match_table = znpb_pon_of_match,
		.dev_groups = znpb_pon_groups,
	},
};

int znpb_pon_driver_register(void)
{
	return platform_driver_register(&znpb_pon_platform_driver);
}

void znpb_pon_driver_unregister(void)
{
	platform_driver_unregister(&znpb_pon_platform_driver);
}

int znpb_pon_populate_child(struct znpb_priv *priv)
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

	ret = of_platform_populate(priv->dev->of_node, znpb_pon_of_match,
				   NULL, priv->dev);
	if (!ret)
		priv->pon_child_populated = true;
	return ret;
}

void znpb_pon_depopulate_child(struct znpb_priv *priv)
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
		    &znpb_pon_platform_driver.driver)
			device_release_driver(&child_pdev->dev);
		put_device(&child_pdev->dev);
	}
	of_node_put(pon_np);
}

int znpb_pon_resolve_offload_uplink(struct znpb_priv *priv, u16 outer_tci,
				    u16 *out_qid9, u16 *out_gem_id)
{
	struct znpb_pon_ctx *pon;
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

	for (g = 0U; g < ZNPB_PON_MAX_GEMS; ++g) {
		const struct znpb_pon_gem_cfg *gm = &pon->gems[g];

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
