// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_wed_ops.c — Linux `7.3.10` Standard `mtk_soc_wed_ops` Provider for
 * ZTE `ZX279133` & `ZX279132` Programmable WOE + NNP NNP Narrow Datapath.
 *
 * Bridges standard upstream `mt76` (`mt7915e.ko` Wi-Fi 6 & `mt7996e.ko` Wi-Fi 7
 * 802.11be EHT/MLO) to `zte-nnp-wed.ko` and `nnp.ko`'s 6-function
 * narrow interface with ZERO private symbols in `mt76` (`EQ1`).
 *
 * Anti-Hallucination Closures:
 *   - `CP-M3-PRE-02`: Single-PCIe multi-band (`MT7916` / `MT7993`, `1` `mtk_wed_device`
 *     calling `tx_ring_setup(dev, 0..1)` & `rx_ring_setup(dev, 0..1)`) AND dual-HIF
 *     (`MT7992` / `MT7996` `wed + wed_hif2`) map deterministically to `bands[0..2]`,
 *     exporting full hardware token span `[token_start .. token_end)` so Band 1/2
 *     `TXFREE` tokens (`[4096..6143]` / `[9216..12287]`) are NEVER clipped!
 *   - `CP-M3-04`: `wr->reg_base = reg_off` + `reg_read/reg_write` pass `DESC_BASE` &
 *     `RING_SIZE` initialization through to Wi-Fi `WFDMA` BAR0 while blocking stray
 *     host `CIDX (+0x08)` writes once WOE hardware owns the ring (`bc->started`).
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/etherdevice.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <net/flow_offload.h>
#include <linux/pci.h>
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <linux/rcupdate.h>
#include <linux/soc/mediatek/mtk_wed.h>

#include "zte_nnp_woe_core.h"

/* Standard WFDMA Ring Register Offsets (`BASE=0x00, CNT=0x04, CIDX=0x08, DIDX=0x0c`) */
#define ZTE_WFDMA_RING_CIDX_OFF		0x08U
#define ZTE_WFDMA_RING_DIDX_OFF		0x0cU

static u8 zte_wed_base_band(const struct zte_nnp_woe_dev *w,
			    const struct mtk_wed_device *wed)
{
	if (!w || !wed)
		return ZTE_NNP_WOE_UNMAPPED_BAND;
	if (wed == w->primary_wed)
		return 0U;
	if (wed == w->hif2_wed)
		return w->hif2_base_band;
	return ZTE_NNP_WOE_UNMAPPED_BAND;
}

static struct zte_nnp_woe_band_ctx *
zte_wed_ring_to_band(const struct mtk_wed_device *wed, int ring)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	u8 base_band, target;

	if (!w || !wed || ring < 0)
		return NULL;
	base_band = zte_wed_base_band(w, wed);
	if (base_band == ZTE_NNP_WOE_UNMAPPED_BAND)
		return NULL;
	target = (u8)(base_band + (u8)ring);
	if (target >= w->active_num_bands || target >= w->max_bands)
		return NULL;
	return w->bands[target].attached ? &w->bands[target] : NULL;
}

static enum zte_nnp_woe_profile
zte_detect_mtk_profile(const struct mtk_wed_device *dev, u8 *out_chip_gen)
{
	u16 pci_id = 0U;

	if (dev->wlan.bus_type == MTK_WED_BUS_PCIE && dev->wlan.pci_dev)
		pci_id = dev->wlan.pci_dev->device;
	else
		pci_id = (u16)(dev->wlan.id & 0xffffU);

	/*
	 * `HAL-13`:
	 *   - `MT7996`: `0x7990` / `0x7991` -> 3-band Connac3 (`1024+1536+1536 == 4096`)
	 *   - `MT7992`: `0x7992` / `0x799a` -> 2-band Connac3 (`2048+2048 == 4096`)
	 *   - `MT7993`: `0x7993` / `0x799b` (`MT7990_DEVICE_ID`) -> 2-band Connac3 (`!has_wa`)
	 */
	if (pci_id == 0x7990U || pci_id == 0x7991U) {
		*out_chip_gen = NNP_WOE_CHIP_CONNAC3;
		return ZTE_WOE_PROF_MTK_CONNAC3_3B;
	}
	if (pci_id == 0x7992U || pci_id == 0x799aU ||
	    pci_id == 0x7993U || pci_id == 0x799bU ||
	    dev->wlan.token_start >= ZTE_NNP_CONNAC3_2B_B0_TOK_START) {
		*out_chip_gen = NNP_WOE_CHIP_CONNAC3;
		return ZTE_WOE_PROF_MTK_CONNAC3_2B;
	}
	*out_chip_gen = NNP_WOE_CHIP_CONNAC2;
	return ZTE_WOE_PROF_MTK_CONNAC2;
}

static int zte_nnp_wed_attach(struct mtk_wed_device *dev) __releases(RCU)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	enum zte_nnp_woe_profile prof;
	u8 chip_gen = NNP_WOE_CHIP_CONNAC2;
	u32 bar0_bus = 0U;
	u16 span_start = 0U, span_end = 0U;
	u8 base_band = 0U, b;
	int ret;

	if (!w || !dev || dev->wlan.bus_type != MTK_WED_BUS_PCIE ||
	    !dev->wlan.pci_dev) {
		rcu_read_unlock();
		return -ENODEV;
	}
	if (!try_module_get(THIS_MODULE)) {
		rcu_read_unlock();
		return -ENODEV;
	}
	/* Release RCU read lock BEFORE acquiring sleeping `lease_lock` mutex! */
	rcu_read_unlock();

	prof = zte_detect_mtk_profile(dev, &chip_gen);
	ret = zte_nnp_woe_resolve_pcie_bar0_bus(dev->wlan.pci_dev,
						w->is_zx279132, &bar0_bus);
	if (ret)
		goto err_put_mod;

	/* If a primary `wed` is already live on dual-HIF, reuse active profile */
	if (READ_ONCE(w->active_prof) != ZTE_WOE_PROF_NONE)
		prof = READ_ONCE(w->active_prof);

	ret = zte_nnp_woe_claim(prof, "mt76-std-wed", NULL);
	if (ret)
		goto err_put_mod;

	mutex_lock(&w->lease_lock);
	if (!w->primary_wed) {
		/*
		 * Primary `mtk_wed_device` (`&mdev->mmio.wed`):
		 * Pre-initialize all bands `[0 .. active_num_bands - 1]` so
		 * single-PCIe DBDC (`MT7916` / `MT7993`) can set up `ring 0`
		 * and `ring 1` on this single `wed`, while dual-HIF `wed_hif2`
		 * can claim the upper HIF2 band on its follow-up `attach()`.
		 */
		for (b = 0U; b < w->active_num_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
			u16 ts = 0U, tc = 0U;

			ret = zte_nnp_woe_alloc_band_tokens(w->active_prof, b,
							    &ts, &tc);
			if (ret) {
				mutex_unlock(&w->lease_lock);
				goto err_release_claim;
			}
			bc->wed = dev;
			bc->chip_gen = chip_gen;
			bc->pcie_bar0_bus_base = bar0_bus;
			bc->token_start = ts;
			bc->token_count = tc;
			bc->tx_ring_ready = false;
			bc->rx_ring_ready = false;
			bc->started = false;
			bc->rx_offload_en = true;
			bc->attached = true;
			if (b == 0U)
				span_start = ts;
			/*
			 * Tri-band Connac3 (`MT7996`): `hif2_wed` owns band 2,
			 * so cap `primary_wed`'s exported token span to bands 0..1.
			 */
			if (!(w->active_prof == ZTE_WOE_PROF_MTK_CONNAC3_3B &&
			      b >= 2U))
				span_end = (u16)(ts + tc);
		}
		zte_nnp_woe_tx_rebuild_token_map(w, w->active_num_bands);
		w->primary_wed = dev;
		base_band = 0U;
	} else if (!w->hif2_wed && w->active_num_bands >= 2U) {
		/* Secondary PCIe HIF (`&mdev->mmio.wed_hif2` on `MT7992/7996`) */
		base_band = (w->active_prof == ZTE_WOE_PROF_MTK_CONNAC3_3B) ?
			    2U : 1U;
		w->hif2_wed = dev;
		w->hif2_base_band = base_band;
		w->bands[base_band].wed = dev;
		w->bands[base_band].pcie_bar0_bus_base = bar0_bus;
		span_start = w->bands[base_band].token_start;
		span_end = (u16)(span_start + w->bands[base_band].token_count);
	} else {
		mutex_unlock(&w->lease_lock);
		ret = -ENOSPC;
		goto err_release_claim;
	}
	w->active_wed_cnt++;

	dev->hw = (struct mtk_wed_hw *)&w->bands[base_band];
	dev->dev = w->dev;
	dev->wdma_idx = base_band;
	dev->irq = (w->tx_irqs[base_band] > 0) ? w->tx_irqs[base_band] : 0;
	{
		bool rx_hw_en = !w->is_zx279132 || w->ext_rx_spa_active;

		/*
		 * ZX279132 modular 0-CPU RX (`woe132_rx_ingress` via SPA_PROG):
		 * expose WED v2 + RX_BA_OFFLOAD ONLY when Pass 1 SPA_PROG is active;
		 * if registration failed or was disabled, fall back cleanly to WED v1
		 * (TX-only direct WFDMA + native MT7916 RX NAPI).
		 */
		dev->version = rx_hw_en ?
			       ((chip_gen == NNP_WOE_CHIP_CONNAC3) ? 3U : 2U) :
			       1U;
		dev->init_done = true;

		/*
		 * Export capabilities & continuous hardware token span `[span_start .. span_end)`:
		 * On Connac2 (`MT7916`), `token_start = 4096`, `nbuf = 4096` (`[4096..8191]`),
		 * giving `mt76` full `[0..4095]` SW tokens for CPU-First multi-user slowpath
		 * while Band 0 `[4096..6143]` and Band 1 `[6144..8191]` run zero-gap HW TX!
		 */
		dev->wlan.hw_rro = false; /* FG-NNP-WED-18: Force standard +32B MT_RXD */
		dev->wlan.token_start = span_start;
		dev->wlan.nbuf = (unsigned int)(span_end - span_start);
		dev->wlan.rx_npkt = rx_hw_en ? w->ledger.rx_slab_slots : 0U;
		dev->wlan.rx_size = rx_hw_en ? ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES : 0U;
		dev->wlan.hw_caps = MTK_WED_CAP_DIRECT_WFDMA |
				    MTK_WED_CAP_HOST_TXFREE |
				    (rx_hw_en ? MTK_WED_CAP_RX_BA_OFFLOAD : 0U) |
				    ((chip_gen == NNP_WOE_CHIP_CONNAC3) ?
				     MTK_WED_CAP_MLO_LINK_STEER : 0U);
	}
	mutex_unlock(&w->lease_lock);
	{
		unsigned int fb;

		/* P0-a: arm Wi-Fi flow offload only for successfully attached bands */
		for (fb = 0U; fb < w->max_bands; ++fb)
			if (w->bands[fb].attached && w->bands[fb].wed == dev)
				zte_nnp_wed_flow_band_state((u8)fb, true);
	}

	dev_info(w->dev,
		 "zte-nnp-wed: wed attached base_band=%u prof=%u bands=%u bar0=%#x tok_span=[%u..%u]\n",
		 base_band, (u32)w->active_prof, w->active_num_bands,
		 bar0_bus, span_start, span_end - 1U);
	return 0;

err_release_claim:
	zte_nnp_woe_release(prof, "mt76-std-wed");
err_put_mod:
	module_put(THIS_MODULE);
	return ret;
}

static u32 zte_wed_calc_reg_off(const struct mtk_wed_device *dev,
				const struct mtk_wed_ring *ring,
				void __iomem *regs)
{
	if (ring && ring->reg_base != 0U)
		return ring->reg_base;
	if (dev->wlan.base && regs >= dev->wlan.base)
		return (u32)((u8 __iomem *)regs - (u8 __iomem *)dev->wlan.base);
	return 0U;
}

static int zte_nnp_wed_tx_ring_setup(struct mtk_wed_device *dev, int ring,
				     void __iomem *regs, bool reset)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, ring);
	struct mtk_wed_ring *wr;
	u32 reg_off;
	int ret;

	if (!bc || ring < 0 || ring >= MTK_WED_TX_QUEUES)
		return -EINVAL;
	wr = &dev->tx_ring[ring];
	if (wr->desc_phys == 0 || upper_32_bits(wr->desc_phys) != 0U ||
	    wr->size <= 0 || wr->size > (int)ZTE_NNP_WOE_RING_DEPTH_MAX)
		return -ERANGE;

	reg_off = zte_wed_calc_reg_off(dev, wr, regs);
	/* `CP-M3-04`: Populate `wr->reg_base` so `wed.c` `q->wed_regs` hits exact BAR0 ring! */
	wr->reg_base = reg_off;
	wr->wpdma = regs;
	wr->flags |= MTK_WED_RING_CONFIGURED;

	bc->tx_reg_off = reg_off;
	bc->wfdma_tx_regs = regs;
	bc->wfdma_tx_desc_pa = lower_32_bits(wr->desc_phys);
	bc->tx_ring_depth = (u16)wr->size;
	if (bc->parent) {
		const struct zte_nnp_woe_band_rings *br =
			&bc->parent->ledger.bands[bc->band_idx];

		if (br->wfdma_tx_dmad_pa && br->wfdma_tx_dmad_va) {
			memset_io(br->wfdma_tx_dmad_va, 0,
				  (size_t)bc->tx_ring_depth *
				  sizeof(struct zte_nnp_wfdma_desc));
			if (bc->parent->is_zx279132 && br->ext_dmad_va)
				memset_io(br->ext_dmad_va, 0,
					  (size_t)bc->tx_ring_depth *
					  sizeof(struct zte_nnp_wfdma_desc));
			if (br->cpu_dmad_va)
				memset_io(br->cpu_dmad_va, 0,
					  (size_t)ZTE_NNP_WOE_CPU_DMAD_DEPTH *
					  sizeof(struct zte_nnp_wfdma_desc));
			if (br->txwi_bounce_va)
				memset_io(br->txwi_bounce_va, 0,
					  (size_t)ZTE_NNP_WOE_CPU_DMAD_DEPTH *
					  ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES);
			if (br->txd_ring_va)
				memset_io(br->txd_ring_va, 0,
					  (size_t)ZTE_NNP_WOE_RING_DEPTH_MAX *
					  (bc->parent->is_zx279132 ? 80U :
					   ZTE_NNP_WOE_MTK_TXD_BYTES));
			wmb();
			bc->wfdma_tx_desc_pa = br->wfdma_tx_dmad_pa;
		}
	}
	bc->wfdma_tx_wr_bus = bc->pcie_bar0_bus_base + reg_off +
			      ZTE_WFDMA_RING_CIDX_OFF;
	bc->wfdma_tx_rd_bus = bc->pcie_bar0_bus_base + reg_off +
			      ZTE_WFDMA_RING_DIDX_OFF;
	bc->tx_ring_ready = true;

	/* Ensure Wi-Fi chip's own WFDMA ring registers carry `desc_phys` & `size` */
	if (regs) {
		writel(bc->wfdma_tx_desc_pa, regs + 0x00U);
		writel((u32)bc->tx_ring_depth, regs + 0x04U);
		writel(0U, regs + ZTE_WFDMA_RING_CIDX_OFF);
		writel(0U, regs + ZTE_WFDMA_RING_DIDX_OFF);
	}

	zte_nnp_woe_hw_band_apply_rings(bc);
	if (!reset || !bc->tx_seeded) {
		ret = zte_nnp_woe_tx_band_seed(bc);
		if (ret)
			return ret;
	}
	return 0;
}

static int zte_nnp_wed_rx_ring_setup(struct mtk_wed_device *dev, int ring,
				     void __iomem *regs, bool reset)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, ring);
	struct mtk_wed_ring *wr;
	u32 reg_off;

	if (!bc || ring < 0 || ring >= MTK_WED_RX_QUEUES)
		return -EINVAL;
	wr = &dev->rx_ring[ring];
	if (wr->desc_phys == 0 || upper_32_bits(wr->desc_phys) != 0U ||
	    wr->size <= 0 || wr->size > (int)ZTE_NNP_WOE_RING_DEPTH_MAX)
		return -ERANGE;

	reg_off = zte_wed_calc_reg_off(dev, wr, regs);
	wr->reg_base = reg_off;
	wr->wpdma = regs;
	wr->flags |= MTK_WED_RING_CONFIGURED;

	bc->rx_reg_off = reg_off;
	bc->wfdma_rx_regs = regs;
	bc->wfdma_rx_desc_va = wr->desc;
	bc->wfdma_rx_desc_pa = lower_32_bits(wr->desc_phys);
	bc->rx_ring_depth = (u16)wr->size;
	if (bc->parent) {
		const struct zte_nnp_woe_band_rings *br =
			&bc->parent->ledger.bands[bc->band_idx];

		if (br->wfdma_rx_desc_pa && br->wfdma_rx_desc_va) {
			if (!reset || !bc->rx_seeded) {
				memset_io(br->wfdma_rx_desc_va, 0,
					  (size_t)bc->rx_ring_depth *
					  sizeof(struct zte_nnp_wfdma_desc));
				wmb();
			}
			bc->wfdma_rx_desc_pa = br->wfdma_rx_desc_pa;
			bc->wfdma_rx_desc_va = (void __force *)br->wfdma_rx_desc_va;
		}
	}
	bc->wfdma_rx_wr_bus = bc->pcie_bar0_bus_base + reg_off +
			      ZTE_WFDMA_RING_CIDX_OFF;
	bc->wfdma_rx_rd_bus = bc->pcie_bar0_bus_base + reg_off +
			      ZTE_WFDMA_RING_DIDX_OFF;
	bc->rx_ring_ready = true;

	if (regs) {
		writel(bc->wfdma_rx_desc_pa, regs + 0x00U);
		writel((u32)bc->rx_ring_depth, regs + 0x04U);
	}

	if (!reset) {
		zte_nnp_woe_hw_band_apply_rings(bc);
		if (!bc->rx_seeded) {
			int rret = zte_nnp_woe_rx_band_seed(bc);

			if (rret)
				return rret;
		}
	}
	return 0;
}

static int zte_nnp_wed_txfree_ring_setup(struct mtk_wed_device *dev,
					 void __iomem *regs)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, 0);
	u32 reg_off;

	if (!bc)
		return -EINVAL;
	reg_off = zte_wed_calc_reg_off(dev, &dev->txfree_ring, regs);
	dev->txfree_ring.reg_base = reg_off;
	dev->txfree_ring.wpdma = regs;
	dev->txfree_ring.flags |= MTK_WED_RING_CONFIGURED;
	bc->wfdma_txfree_bus = bc->pcie_bar0_bus_base + reg_off;
	return 0;
}

static int zte_nnp_wed_msg_update(struct mtk_wed_device *dev, int cmd_id,
				  void *data, int len)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	unsigned int b;

	if (cmd_id == MTK_WED_MSG_HOST_TXFREE_BATCH) {
		if (!w || !data || len <= 0 ||
		    ((unsigned int)len & (sizeof(u16) - 1U)))
			return -EINVAL;
		return zte_nnp_woe_txfree_batch(w, (const u16 *)data,
						(u16)((unsigned int)len /
						      sizeof(u16)));
	}

	if (cmd_id == MTK_WED_MSG_DIRECT_RX_PUNT_CB) {
		zte_wed_rx_punt_fn_t cb = NULL;

		if (!w || !dev)
			return -EINVAL;
		if (data && len == (int)sizeof(cb))
			memcpy(&cb, data, sizeof(cb));
		for (b = 0U; b < w->max_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (bc->attached && bc->wed == dev)
				WRITE_ONCE(bc->rx_punt_cb, cb);
		}
		if (!cb)
			synchronize_rcu();
		return 0;
	}

	if (cmd_id == MTK_WED_MSG_DIRECT_BA_DOWNGRADE_CB) {
		zte_wed_ba_downgrade_fn_t cb = NULL;

		if (!w || !dev)
			return -EINVAL;
		if (data && len == (int)sizeof(cb))
			memcpy(&cb, data, sizeof(cb));
		for (b = 0U; b < w->max_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (bc->attached && bc->wed == dev)
				WRITE_ONCE(bc->ba_downgrade_cb, cb);
		}
		if (!cb) {
			flush_work(&w->ba_downgrade_work);
			synchronize_rcu();
		}
		return 0;
	}

	if (cmd_id == MTK_WED_MSG_DIRECT_TX_WAKE_CB) {
		zte_wed_tx_wake_fn_t cb = NULL;

		if (!w || !dev)
			return -EINVAL;
		if (data && len == (int)sizeof(cb))
			memcpy(&cb, data, sizeof(cb));
		for (b = 0U; b < w->max_bands; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (bc->attached && bc->wed == dev)
				WRITE_ONCE(bc->tx_wake_cb, cb);
		}
		if (!cb)
			synchronize_rcu();
		return 0;
	}

	if (cmd_id == MTK_WED_MSG_STA_META) {
		const struct zte_wed_sta_meta_msg *req = data;

		if (!w || !req || len != (int)sizeof(*req))
			return -EINVAL;
		zte_nnp_wed_flow_sta_meta(req);
		/*
		 * Trigger immediate VAP/bridge sync as soon as mt76 delivers
		 * a live `vap_ifindex` so same-subnet L2 Wi-Fi -> LAN uplink
		 * enables `SDT 0[16..18].L2_BRIDGE_EN` without waiting for a
		 * routed flow (`TC_SETUP_FT`).
		 */
		if (req->vap_ifindex > 0) {
			atomic_set(&w->bridge_resync_learn, 1);
			schedule_work(&w->bridge_resync_work);
		}
		return 0;
	}

	if (cmd_id == MTK_WED_MSG_STA_SET_PLCR) {
		const struct zte_wed_sta_plcr_msg *req = data;
		int ret;

		if (!w || !req || len != (int)sizeof(*req))
			return -EINVAL;
		ret = nnp_wifi_sta_set_plcr(req->wcid, req->kbps,
					    req->burst_ms);
		if (!ret)
			w->plcr_updates++;
		return ret;
	}

	if (cmd_id == MTK_WED_MSG_STA_FDB_TOUCH) {
		const struct zte_wed_sta_fdb_msg *req = data;
		int ret;

		if (!w || !req || len != (int)sizeof(*req))
			return -EINVAL;
		ret = zte_nnp_wed_flow_fdb_touch(req->wcid, req->mac,
						 req->ndev);
		if (!ret)
			w->fdb_touches++;
		return ret;
	}

	if (cmd_id == MTK_WED_MSG_WIRED_PRESSURE) {
		struct zte_wed_wired_pressure_msg *rep = data;
		struct nnp_wifi_wired_pressure wp;
		int ret;

		if (!w || !rep || len != (int)sizeof(*rep))
			return -EINVAL;
		ret = nnp_wifi_get_wired_pressure(&wp);
		if (ret)
			return ret;
		rep->bmu_free = wp.bmu_free;
		rep->bmu_total = wp.bmu_total;
		rep->qmg_wm = wp.qmg_wm;
		rep->tx_pause = wp.tx_pause;
		rep->rx_pause = wp.rx_pause;
		rep->pressure_level = wp.pressure_level;
		{
			u32 tot_inf = 0U;
			unsigned int bi;

			for (bi = 0U; bi < w->active_num_bands &&
			     bi < w->max_bands; ++bi) {
				if (w->bands[bi].attached &&
				    w->bands[bi].wed == dev)
					tot_inf += READ_ONCE(w->bands[bi].tok_inflight);
			}
			rep->tok_pressure = (u8)min_t(u32, 255U, tot_inf >> 3);
		}
		WRITE_ONCE(w->wired_pressure_lvl, wp.pressure_level);
		return 0;
	}
	return 0;
}

static void zte_nnp_wed_notify_mt76_ba_downgrade(struct zte_nnp_woe_dev *w,
						 u16 wcid, u8 tid)
{
	unsigned int b;
	struct mtk_wed_device *notified[ZTE_NNP_WOE_MAX_BANDS];
	unsigned int n_notified = 0U, k;

	rcu_read_lock();
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		zte_wed_ba_downgrade_fn_t cb;
		bool seen = false;

		if (!bc->attached || !bc->wed)
			continue;
		for (k = 0U; k < n_notified; ++k) {
			if (notified[k] == bc->wed) {
				seen = true;
				break;
			}
		}
		if (seen)
			continue;
		cb = READ_ONCE(bc->ba_downgrade_cb);
		if (cb) {
			cb(bc->wed, wcid, tid);
			notified[n_notified++] = bc->wed;
		}
	}
	rcu_read_unlock();
}

void zte_nnp_wed_ba_downgrade_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_dev *w = container_of(work, struct zte_nnp_woe_dev,
						 ba_downgrade_work);
	unsigned long flags;
	unsigned int wcid, tid;

	for (wcid = 1U; wcid < NNP_WIFI_MAX_WCID; ++wcid) {
		u8 mask;

		spin_lock_irqsave(&w->ba_downgrade_lock, flags);
		mask = w->ba_downgrade_mask[wcid];
		w->ba_downgrade_mask[wcid] = 0U;
		spin_unlock_irqrestore(&w->ba_downgrade_lock, flags);
		if (!mask)
			continue;
		for (tid = 0U; tid < 8U; ++tid) {
			struct nnp_wifi_rx_ba_req req;

			if (!(mask & BIT(tid)))
				continue;
			memset(&req, 0, sizeof(req));
			req.op = NNP_WIFI_RX_BA_TEARDOWN;
			req.primary_wcid12 = (u16)wcid;
			req.tid3 = (u8)tid;
			if (w->nnp_ops && w->nnp_ops->rx_ba_cmd)
				(void)w->nnp_ops->rx_ba_cmd(&req);
			w->rx_reo_flag9_downgrades++;
			/*
			 * V1-4: Reverse-sync RX BA ownership downgrade back to
			 * `mt76` (`mt76_rx_aggr_set_owner(dev, wcid, tid, false)`)
			 * so SW BA window immediately resumes normal ordering.
			 */
			zte_nnp_wed_notify_mt76_ba_downgrade(w, (u16)wcid,
							     (u8)tid);
		}
	}
}

int zte_nnp_wed_rx_punt_dispatch(u8 hw_vport, struct sk_buff *skb, void *ctx)
{
	struct zte_nnp_woe_dev *w = ctx;
	struct zte_nnp_woe_band_ctx *bc;
	zte_wed_rx_punt_fn_t cb;
	struct nnp_wifi_rx_punt_meta pm_copy = { 0 };
	bool has_pm = false, is_reo_trap = false;
	u8 trap_type = 0U, band_idx;

	if (!w || !skb)
		return -EINVAL;
	if (((const struct nnp_wifi_rx_punt_meta *)skb->cb)->magic ==
	    NNP_WIFI_RX_PUNT_CB_MAGIC) {
		pm_copy = *(const struct nnp_wifi_rx_punt_meta *)skb->cb;
		has_pm = true;
		trap_type = (u8)(pm_copy.m0 & 0xffU);
		is_reo_trap = (pm_copy.w1 & BIT(29)) != 0U;
	}

	band_idx = 0xffU;
	if (!w->is_zx279132 &&
	    hw_vport >= NNP_WIFI_VPORT_BAND0 &&
	    hw_vport <= NNP_WIFI_VPORT_BAND0 + 5U) {
		unsigned int bi;

		/* ZX279133 WOE RX rings map Ring 0->port 49, Ring 2->port 51, Ring 4->port 53 */
		for (bi = 0U; bi < w->max_bands; ++bi) {
			if (!w->bands[bi].attached)
				continue;
			if (hw_vport == NNP_WIFI_VPORT_BAND0 + w->bands[bi].hw_ring_idx) {
				band_idx = (u8)bi;
				break;
			}
		}
		if (band_idx == 0xffU &&
		    hw_vport < NNP_WIFI_VPORT_BAND0 + w->max_bands)
			band_idx = (u8)(hw_vport - NNP_WIFI_VPORT_BAND0);
	} else if (hw_vport >= NNP_WIFI_VPORT_BAND0 &&
		   hw_vport < NNP_WIFI_VPORT_BAND0 + w->max_bands) {
		band_idx = (u8)(hw_vport - NNP_WIFI_VPORT_BAND0);
	} else if (hw_vport >= NNP_WIFI_132_RX_VPORT_BASE &&
		   hw_vport < NNP_WIFI_132_RX_VPORT_BASE + w->max_bands) {
		band_idx = (u8)(hw_vport - NNP_WIFI_132_RX_VPORT_BASE);
	}
	if (band_idx == 0xffU &&
	    (is_reo_trap ||
	     (has_pm && (pm_copy.cpu_q >= 16U || trap_type == 0x63U))) &&
	    skb->len >= 20U) {
		u32 dw1 = get_unaligned_le32(skb->data + 4U);
		u8 vp = (u8)((dw1 >> 26) & 0x3fU);

		if (vp >= NNP_WIFI_132_RX_VPORT_BASE &&
		    vp < NNP_WIFI_132_RX_VPORT_BASE + w->max_bands)
			band_idx = (u8)(vp - NNP_WIFI_132_RX_VPORT_BASE);
		else if (!w->is_zx279132 && vp == 51U && w->max_bands > 1U)
			band_idx = 1U;
		else if (!w->is_zx279132 && vp == 53U && w->max_bands > 2U)
			band_idx = 2U;
		else
			band_idx = (u8)((dw1 >> 14) & 1U);
	}
	if (band_idx == 0xffU)
		return -EINVAL;
	if (band_idx >= w->max_bands)
		return -ERANGE;
	bc = &w->bands[band_idx];
	cb = READ_ONCE(bc->rx_punt_cb);
	if (!cb || !bc->wed) {
		bc->rx_punt_drop++;
		return -ENODEV;
	}

	/*
	 * ZX279132 WOE RX (`RX_MODE=0x20a1`, IDM BIT(13)=1 LE32 egress swap):
	 *   Case 1 (20B NPPT Reorder Trap, `w1 BIT(29)`):
	 *     dw0..dw4 LE32 (`buf_pa=dw2`, `frame_len=pktoffset+pktlen`,
	 *     `skip_recycle=((dw0 & 3)==2)`, drop BAR `dw4 & BIT(18)`,
	 *     deliver only HWReorderFlag 9/11, Flag 9 schedules SW-BA downgrade).
	 *   Case 2 (32B Pass 1 `0x62` punt from `woe132_rx_ingress`):
	 *     dw0=buf_pa at offset 0, dw1=DMA_DONE|(frame_len<<16) at offset 4.
	 *   Case 3 (Legacy un-hooked 13B raw pointer punt):
	 *     swapped `lp + 1` / `lp + 5`.
	 */
	if (w->ledger.rx_slab_va && skb->len >= 12U) {
		u32 buf_pa = 0U, frame_len = 0U;
		u32 total = min_t(u32, w->ledger.rx_slab_slots,
				  ZTE_NNP_WOE_RX_SLAB_SLOTS);
		u32 slab_end = w->ledger.rx_slab_pa +
			       total * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES;
		bool skip_recycle = false, drop_only = false;
		bool parsed = false;

		if ((is_reo_trap || (has_pm && trap_type == 0x63U)) &&
		    skb->len >= 20U) {
			u32 dw0 = get_unaligned_le32(skb->data + 0U);
			u32 dw2 = get_unaligned_le32(skb->data + 8U);
			u32 dw3 = get_unaligned_le32(skb->data + 12U);
			u32 dw4 = get_unaligned_le32(skb->data + 16U);
			u32 pktoffset = (dw3 >> 24) & 0xffU;
			u32 pktlen = (dw3 >> 10) & 0x3fffU;
			u8 reo_flag = (u8)((dw4 >> 28) & 0x0fU);

			buf_pa = dw2;
			frame_len = (pktlen && pktoffset) ?
				    (pktoffset + pktlen) : 0U;
			parsed = true;

			if (is_reo_trap) {
				skip_recycle = ((dw0 & 0x3U) == 2U);
				if (dw4 & BIT(18)) {
					/* HW-reorder BAR trap: recycle slab PA and drop */
					drop_only = true;
					skip_recycle = false;
					w->rx_reo_bar_drops++;
				} else if (((dw4 >> 24) & 0xd0U) != 0x90U) {
					/* Only HWReorderFlag 9 & 11 are delivered to SW */
					drop_only = true;
				} else if (reo_flag == 9U) {
					u16 wcid = (u16)(dw4 & 0x7ffU);
					u8 tid = (u8)((dw4 >> 11) & 0x07U);
					unsigned long flags;

					if (wcid > 0U && wcid < NNP_WIFI_MAX_WCID) {
						spin_lock_irqsave(&w->ba_downgrade_lock, flags);
						w->ba_downgrade_mask[wcid] |= BIT(tid);
						spin_unlock_irqrestore(&w->ba_downgrade_lock, flags);
						schedule_work(&w->ba_downgrade_work);
					}
				}
			}
			w->rx_reo_trap_ok++;
		} else if ((has_pm && trap_type == 0x62U) && skb->len >= 16U) {
			u32 dw0 = get_unaligned_le32(skb->data + 0U);
			u32 dw1 = get_unaligned_le32(skb->data + 4U);
			u8 rsn = (u8)((pm_copy.m0 >> 8) & 0xffU);

			switch (rsn) {
			case 0x12U: bc->rx_punt_reason[0]++; break;
			case 0x13U: bc->rx_punt_reason[1]++; break;
			case 0x14U: bc->rx_punt_reason[2]++; break;
			case 0x17U: bc->rx_punt_reason[3]++; break;
			case 0x1aU: bc->rx_punt_reason[4]++; break;
			default:    bc->rx_punt_reason[5]++; break;
			}

			if (dw0 >= w->ledger.rx_slab_pa && dw0 < slab_end &&
			    (dw1 & ZTE_WFDMA_CTL_DMA_DONE)) {
				buf_pa = dw0;
				frame_len = (dw1 >> 16) & 0x3fffU;
				parsed = true;
			}
		}

		if (!parsed && !is_reo_trap) {
			u8 lp[12];
			u32 dw0, dw1;

			put_unaligned_be32(get_unaligned_le32(skb->data + 0U), lp + 0);
			put_unaligned_be32(get_unaligned_le32(skb->data + 4U), lp + 4);
			put_unaligned_be32(get_unaligned_le32(skb->data + 8U), lp + 8);
			dw0 = get_unaligned_be32(lp + 1);
			dw1 = get_unaligned_be32(lp + 5);
			if (dw0 >= w->ledger.rx_slab_pa && dw0 < slab_end &&
			    (dw1 & ZTE_WFDMA_CTL_DMA_DONE)) {
				buf_pa = dw0;
				frame_len = (dw1 >> 16) & 0x3fffU;
				parsed = true;
			}
		}

		if (parsed && buf_pa >= w->ledger.rx_slab_pa &&
		    buf_pa < slab_end) {
			struct sk_buff *pkt = NULL;

			if (!drop_only) {
				u32 slot_off = buf_pa - w->ledger.rx_slab_pa;
				u32 slot_rem = ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES -
					       (slot_off &
						(ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES - 1U));

				if (frame_len >= 32U && frame_len <= slot_rem) {
					pkt = netdev_alloc_skb(NULL, frame_len + 64U);
					if (pkt) {
						skb_reserve(pkt, 32U);
						rmb();
						memcpy(skb_put(pkt, frame_len),
						       (__force const void *)((const u8 __iomem *)w->ledger.rx_slab_va +
									      slot_off),
						       frame_len);
					}
				}
			}
			if (!skip_recycle)
				zte_nnp_woe_rx_recycle_punt_pa(w, band_idx, buf_pa);
			dev_kfree_skb_any(skb);
			if (drop_only)
				return 0;
			if (!pkt) {
				bc->rx_punt_drop++;
				return 0;
			}
			bc->rx_punt_ok++;
			cb(bc->wed, band_idx, pkt);
			return 0;
		}
		if (is_reo_trap || (has_pm && trap_type == 0x62U)) {
			bc->rx_punt_drop++;
			dev_kfree_skb_any(skb);
			return 0;
		}
	}

	bc->rx_punt_ok++;
	cb(bc->wed, band_idx, skb);
	return 0;
}

static void zte_nnp_wed_stop(struct mtk_wed_device *dev)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	unsigned int b;
	bool any_left = false;

	if (!w || !dev)
		return;
	if (dev->wlan.offload_disable)
		dev->wlan.offload_disable(dev);
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (bc->attached && bc->wed == dev) {
			WRITE_ONCE(bc->started, false);
			zte_nnp_woe_hw_band_set_enable(bc, false);
			cancel_delayed_work_sync(&bc->tx_irq_heal_work);
			cancel_delayed_work_sync(&bc->rx_irq_heal_work);
			if (w->is_zx279132) {
				if (w->tx_irqs[b] > 0)
					synchronize_irq((unsigned int)w->tx_irqs[b]);
				if (w->rx_irqs[b] > 0)
					synchronize_irq((unsigned int)w->rx_irqs[b]);
			}
		} else if (bc->attached && bc->started) {
			any_left = true;
		}
	}
	if (!w->is_zx279132 && w->tx_irqs[0] > 0)
		synchronize_irq((unsigned int)w->tx_irqs[0]);
	if (!any_left) {
		zte_nnp_woe_rx_didx_timer_stop(w);
		zte_nnp_woe_rx_napi_disable(w);
		cancel_delayed_work_sync(&w->rx_recycle_work);
		cancel_work_sync(&w->ba_downgrade_work);
	}
	dev->running = false;
}

static void zte_nnp_wed_start(struct mtk_wed_device *dev, u32 irq_mask)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	unsigned int b;
	bool any_started = false;

	if (!w || !dev)
		return;
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || bc->wed != dev)
			continue;
		bc->irq_mask = irq_mask;
		/*
		 * Re-lock MT7916 WFDMA TX18/19 BASE to our uncached woe_ddr
		 * ring in case `mt76_dma_queue_reset` overwrote it after setup.
		 */
		if (bc->tx_ring_ready && bc->wfdma_tx_regs &&
		    bc->wfdma_tx_desc_pa) {
			writel(bc->wfdma_tx_desc_pa, bc->wfdma_tx_regs + 0x00U);
			writel((u32)bc->tx_ring_depth, bc->wfdma_tx_regs + 0x04U);
			writel(0U, bc->wfdma_tx_regs + ZTE_WFDMA_RING_CIDX_OFF);
			writel(0U, bc->wfdma_tx_regs + ZTE_WFDMA_RING_DIDX_OFF);
		}
		if (bc->rx_ring_ready && bc->wfdma_rx_regs &&
		    bc->wfdma_rx_desc_pa) {
			writel(bc->wfdma_rx_desc_pa, bc->wfdma_rx_regs + 0x00U);
			writel((u32)bc->rx_ring_depth, bc->wfdma_rx_regs + 0x04U);
		}
		zte_nnp_woe_hw_band_apply_rings(bc);
		if (bc->tx_ring_ready && !bc->tx_seeded)
			(void)zte_nnp_woe_tx_band_seed(bc);
		if (bc->rx_ring_ready && !bc->rx_seeded)
			(void)zte_nnp_woe_rx_band_seed(bc);
		WRITE_ONCE(bc->started, true);
		smp_wmb();
		zte_nnp_woe_hw_band_set_enable(bc, true);
		any_started = true;
	}
	if (any_started && dev->wlan.offload_enable)
		(void)dev->wlan.offload_enable(dev);
	dev->running = true;
	if (any_started) {
		zte_nnp_woe_rx_napi_enable(w);
		zte_nnp_woe_rx_didx_timer_start(w);
	}
	if (!w->is_zx279132 || w->ext_rx_spa_active)
		schedule_delayed_work(&w->rx_recycle_work, 1);
}

static void zte_nnp_wed_reset_dma(struct mtk_wed_device *dev)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	if (!w || !dev)
		return;
	nnp_wifi_sta_plcr_reset_all();
	zte_nnp_woe_ser_reset_exec(w, dev, false);
}

static void zte_nnp_wed_detach(struct mtk_wed_device *dev)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	enum zte_nnp_woe_profile prof;
	unsigned int b;

	if (!w || !dev)
		return;
	if (dev != w->primary_wed && dev != w->hif2_wed)
		return;

	zte_nnp_wed_stop(dev);

	mutex_lock(&w->lease_lock);
	prof = w->active_prof;
	for (b = 0U; b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || bc->wed != dev)
			continue;
		WRITE_ONCE(bc->started, false);
		WRITE_ONCE(bc->rx_punt_cb, NULL);
	}
	synchronize_rcu();
	for (b = 0U; b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (!bc->attached || bc->wed != dev)
			continue;
		cancel_delayed_work_sync(&bc->tx_irq_heal_work);
		cancel_delayed_work_sync(&bc->rx_irq_heal_work);
		zte_nnp_wed_flow_band_state(bc->band_idx, false);
		if (w->nnp_ops && w->nnp_ops->register_vport)
			(void)w->nnp_ops->register_vport(bc->band_idx,
							 bc->chip_gen, NULL,
							 false, NULL);
		zte_nnp_woe_tx_band_quiesce(bc);
		zte_nnp_woe_rx_band_quiesce(bc);
		WRITE_ONCE(bc->wfdma_tx_regs, NULL);
		WRITE_ONCE(bc->wfdma_rx_regs, NULL);
		bc->attached = false;
		bc->tx_ring_ready = false;
		bc->rx_ring_ready = false;
		bc->wed = NULL;
		WRITE_ONCE(bc->primary_br_ifindex, 0);
		WRITE_ONCE(bc->primary_vap_ifindex, 0);
		WRITE_ONCE(bc->primary_vid12, 0U);
		WRITE_ONCE(bc->primary_br_from_tc, false);
	}
	if (dev == w->hif2_wed)
		w->hif2_wed = NULL;
	if (dev == w->primary_wed)
		w->primary_wed = NULL;
	if (w->active_wed_cnt > 0U)
		w->active_wed_cnt--;
	mutex_unlock(&w->lease_lock);

	zte_nnp_woe_release(prof, "mt76-std-wed");
	dev->running = false;
	dev->init_done = false;
	dev->ops = NULL;
	module_put(THIS_MODULE);
}

static void zte_nnp_wed_ppe_check(struct mtk_wed_device *dev,
				  struct sk_buff *skb, u32 reason, u32 hash)
{
	(void)dev;
	(void)skb;
	(void)reason;
	(void)hash;
}

static u32 zte_nnp_wed_reg_read(struct mtk_wed_device *dev, u32 reg)
{
	if (!dev || !dev->wlan.base)
		return 0U;
	return readl((u8 __iomem *)dev->wlan.base + reg);
}

static void zte_nnp_wed_reg_write(struct mtk_wed_device *dev, u32 reg, u32 val)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	unsigned int b;

	if (!dev || !dev->wlan.base)
		return;

	/*
	 * `HAL-01 / CP-M3-04`: Once WOE hardware owns a Direct-WFDMA ring
	 * (`bc->started == true`), block host CPU writes to `CIDX (+0x08)` so
	 * `mt76` can never race with WOE hardware DMA doorbells, while allowing
	 * `DESC_BASE (+0x00)` and `RING_SIZE (+0x04)` setup writes cleanly.
	 */
	if (w) {
		for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
			const struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

			if (!bc->attached || bc->wed != dev || !bc->started)
				continue;
			if (bc->tx_ring_ready &&
			    reg == bc->tx_reg_off + ZTE_WFDMA_RING_CIDX_OFF)
				return;
			if (bc->rx_ring_ready &&
			    reg == bc->rx_reg_off + ZTE_WFDMA_RING_CIDX_OFF)
				return;
		}
	}
	writel(val, (u8 __iomem *)dev->wlan.base + reg);
}

static u32 zte_nnp_wed_irq_get(struct mtk_wed_device *dev, u32 mask)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, 0);

	return bc ? (bc->irq_mask & mask) : 0U;
}

static void zte_nnp_wed_irq_set_mask(struct mtk_wed_device *dev, u32 mask)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, 0);

	if (bc)
		bc->irq_mask = mask;
}

/*
 * `CP-M6-03`: Map `mt76` radio `phy_idx` (`0..2`) to the physical WOE hardware
 * band (`0..2`) backing its Direct-WFDMA TX ring:
 *   - 1-HIF `MT7996` (`!w->hif2_wed && !w->bands[2].tx_ring_ready`): `mt7996`
 *     shares WFDMA TX18 (`bands[0]`) for `phy_idx 0 & 1` and places `phy_idx 2`
 *     (6 GHz) on WFDMA TX19 (`bands[1]`).
 *   - All other topologies (2-band Connac2/3, 2-HIF 3-band `MT7996`): 1:1.
 */
static u8 zte_wed_map_phy_to_woe_band(const struct zte_nnp_woe_dev *w,
				      u8 phy_band)
{
	if (!w || w->active_num_bands == 0U)
		return 0U;
	if (w->active_prof == ZTE_WOE_PROF_MTK_CONNAC3_3B &&
	    !w->hif2_wed && !w->bands[2].tx_ring_ready) {
		if (phy_band >= 2U)
			return 1U;
		return 0U;
	}
	return (phy_band < w->active_num_bands) ? phy_band : 0U;
}

struct zte_wed_phy_ord_ctx {
	unsigned int my_phy;
	unsigned int smaller;
	bool found_self;
};

static int zte_wed_count_smaller_phy(struct device *child, void *data)
{
	struct zte_wed_phy_ord_ctx *ctx = data;
	unsigned int idx = 0U;
	char trailing;

	/* Match exact wiphy device name "phyN" only; ignore netdevs like "phyN-ap0" */
	if (sscanf(dev_name(child), "phy%u%c", &idx, &trailing) == 1) {
		if (idx == ctx->my_phy)
			ctx->found_self = true;
		else if (idx < ctx->my_phy)
			ctx->smaller++;
	}
	return 0;
}

static struct zte_nnp_woe_band_ctx *
zte_wed_resolve_netdev_band(struct zte_nnp_woe_dev *w,
			    struct mtk_wed_device *wed,
			    struct net_device *dev)
{
	unsigned int b, phy_idx = 0U;
	const char *pname = NULL;
	bool have_phy = false;

	if (dev && dev->dev.parent) {
		pname = dev_name(dev->dev.parent);
		if (pname && sscanf(pname, "phy%u", &phy_idx) == 1)
			have_phy = true;
	}
	if (!have_phy && dev && sscanf(dev->name, "phy%u-", &phy_idx) == 1)
		have_phy = true;
	if (have_phy) {
		unsigned int rel_phy = phy_idx;
		u8 target;

		if (dev && dev->dev.parent) {
			struct device *bus_dev =
				(pname && strncmp(pname, "phy", 3) == 0 &&
				 dev->dev.parent->parent) ?
				dev->dev.parent->parent : dev->dev.parent;
			struct zte_wed_phy_ord_ctx ord = {
				.my_phy = phy_idx,
			};

			device_for_each_child(bus_dev, &ord,
					      zte_wed_count_smaller_phy);
			if (ord.found_self)
				rel_phy = ord.smaller;
		}
		target = zte_wed_map_phy_to_woe_band(w, (u8)rel_phy);

		if (target < w->active_num_bands && target < w->max_bands &&
		    w->bands[target].attached && w->bands[target].wed == wed)
			return &w->bands[target];
	}
	for (b = 0U; b < w->active_num_bands && b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

		if (bc->attached && bc->wed == wed)
			return bc;
	}
	return w->bands[0].attached ? &w->bands[0] : NULL;
}

static void zte_wed_eval_sta_bridge(struct zte_nnp_woe_band_ctx *bc,
				    const struct zte_wed_sta_meta_msg *meta,
				    bool allow_learn, u16 *out_vid,
				    u8 *out_ap_iso, u8 *out_bpunt)
{
	u16 raw_vid = meta->bss_vid12 & 0x0fffU;
	u16 vid = raw_vid;
	u8 ap_iso = meta->ap_isolation ? 1U : 0U;
	u8 bpunt = (meta->bridge_punt_cpu || meta->is_4addr ||
		    meta->sw_crypto || ap_iso) ? 1U : 0U;
	int nnp_br = nnp_wifi_get_primary_br_ifindex();

	if (meta->vap_ifindex > 0) {
		struct net_device *ndev;

		rcu_read_lock();
		ndev = dev_get_by_index_rcu(&init_net, meta->vap_ifindex);
		if (!ndev || ndev->reg_state > NETREG_REGISTERED) {
			bpunt = 1U;
		} else {
			bool vlan_subdev = is_vlan_dev(ndev);

			if (netif_is_bridge_port(ndev)) {
				struct net_device *br =
					netdev_master_upper_dev_get_rcu(ndev);
				u16 br_pvid = 0U, cmp_vid;

				if (!raw_vid && !vlan_subdev && br &&
				    br_vlan_enabled(br))
					(void)br_vlan_get_pvid_rcu(ndev,
								   &br_pvid);
				cmp_vid = raw_vid ? raw_vid :
					  (vlan_subdev ?
						vlan_dev_vlan_id(ndev) :
						br_pvid);
				if (br) {
					int pbr = READ_ONCE(bc->primary_br_ifindex);
					u16 pvid = READ_ONCE(bc->primary_vid12);
					bool pbr_stale = (pbr <= 0);

					if (!pbr_stale) {
						if (nnp_br > 0) {
							pbr_stale = (pbr != nnp_br);
						} else {
							struct net_device *obr =
								dev_get_by_index_rcu(
									&init_net,
									pbr);

							if (!obr ||
							    !netif_is_bridge_master(obr))
								pbr_stale = true;
						}
					}

					/*
					 * DBDC / tri-band chips (MT7916/MT7996)
					 * use chip-global bss_idx (e.g. band1
					 * primary VAP phy1-ap0 has bss_idx=1,
					 * never 0!). Align with NNP's canonical
					 * wired LAN bridge (`nnp_br`) when known,
					 * re-adopting whenever `br-lan` is
					 * recreated (`pbr != nnp_br`) or dead,
					 * and punt guest bridges / secondary VLANs.
					 */
					if (nnp_br > 0 && br->ifindex != nnp_br) {
						bpunt = 1U;
					} else if (pbr_stale) {
						if (allow_learn) {
							WRITE_ONCE(bc->primary_br_ifindex,
								   br->ifindex);
							WRITE_ONCE(bc->primary_vid12,
								   cmp_vid & 0x0fffU);
							WRITE_ONCE(bc->primary_vap_ifindex,
								   ndev->ifindex);
							WRITE_ONCE(bc->primary_br_from_tc,
								   false);
						} else {
							bpunt = 1U;
						}
					} else if (br->ifindex != pbr ||
						   (cmp_vid & 0x0fffU) != pvid) {
						bpunt = 1U;
					}
				}
				if (br_port_flag_is_set(ndev, BR_ISOLATED)) {
					ap_iso = 1U;
					bpunt = 1U;
				}
				/*
				 * Untagged primary-bridge PVID frames arrive
				 * with `V2_CTX1_SPR[11:0]=0` (matching `SDT 1`
				 * switchdev PVID->0 normalization), so key
				 * `SDT 12` with `vid12=0` unless tagged.
				 */
				if (!raw_vid && !vlan_subdev && !bpunt)
					vid = 0U;
				else if (!vid)
					vid = cmp_vid;
			} else {
				int pbr = READ_ONCE(bc->primary_br_ifindex);
				int pvap = READ_ONCE(bc->primary_vap_ifindex);
				bool pbr_alive = false;
				bool pvap_alive = false;

				if (pbr > 0) {
					struct net_device *obr =
						dev_get_by_index_rcu(&init_net,
								     pbr);

					pbr_alive = obr &&
						    netif_is_bridge_master(obr);
				}
				if (pvap > 0) {
					struct net_device *ovap =
						dev_get_by_index_rcu(&init_net,
								     pvap);

					pvap_alive = ovap &&
						     ovap->reg_state <=
							NETREG_REGISTERED;
				}
				if (nnp_br > 0 || pbr_alive ||
				    (pvap_alive && ndev->ifindex != pvap)) {
					bpunt = 1U;
				} else if (allow_learn) {
					if (!pbr_alive && pbr > 0) {
						WRITE_ONCE(bc->primary_br_ifindex,
							   0);
						WRITE_ONCE(bc->primary_vid12, 0U);
						WRITE_ONCE(bc->primary_br_from_tc,
							   false);
					}
					if (!pvap_alive || pvap <= 0)
						WRITE_ONCE(bc->primary_vap_ifindex,
							   ndev->ifindex);
				} else {
					bpunt = 1U;
				}
			}
			if (!vid && vlan_subdev)
				vid = vlan_dev_vlan_id(ndev);
		}
		rcu_read_unlock();
	}
	*out_vid = vid & 0x0fffU;
	*out_ap_iso = ap_iso;
	*out_bpunt = bpunt;
}

static void zte_wed_resync_band_stas(struct zte_nnp_woe_dev *w,
				     struct zte_nnp_woe_band_ctx *bc,
				     bool allow_learn)
{
	int nnp_br, pbr, pvap;
	u16 wcid, hi;

	if (!w || !w->nnp_ops || !bc || !READ_ONCE(bc->attached))
		return;

	/*
	 * Refresh primary bridge & PVID state before iterating WCIDs so:
	 *  - recreated `br-lan` (`nnp_br != pbr` or `pbr == 0`) re-adopts the
	 *    remembered `primary_vap_ifindex` and its PVID first (preventing
	 *    lower-WCID secondary-VLAN VAPs from hijacking primary);
	 *  - live `vlan_filtering` toggles or `bridge vlan` PVID edits on the
	 *    same bridge (`pbr == nnp_br`) refresh `primary_vid12` immediately;
	 *  - dead bridges / departed primary VAPs are cleared cleanly.
	 */
	nnp_br = nnp_wifi_get_primary_br_ifindex();
	pbr = READ_ONCE(bc->primary_br_ifindex);
	pvap = READ_ONCE(bc->primary_vap_ifindex);
	if (nnp_br > 0) {
		bool adopted = false;
		bool drop_pvap = false;

		if (pvap > 0) {
			rcu_read_lock();
			{
				struct net_device *vndev =
					dev_get_by_index_rcu(&init_net, pvap);
				if (!vndev ||
				    vndev->reg_state > NETREG_REGISTERED) {
					drop_pvap = true;
				} else if (netif_is_bridge_port(vndev)) {
					struct net_device *vbr =
						netdev_master_upper_dev_get_rcu(
							vndev);
					if (vbr && vbr->ifindex == nnp_br) {
						u16 new_vid = 0U;

						if (is_vlan_dev(vndev))
							new_vid = vlan_dev_vlan_id(
								vndev);
						else if (br_vlan_enabled(vbr))
							(void)br_vlan_get_pvid_rcu(
								vndev, &new_vid);
						WRITE_ONCE(bc->primary_br_ifindex,
							   nnp_br);
						WRITE_ONCE(bc->primary_vid12,
							   new_vid & 0x0fffU);
						if (pbr != nnp_br)
							WRITE_ONCE(bc->primary_br_from_tc,
								   false);
						adopted = true;
					} else if (vbr &&
						   netif_is_bridge_master(vbr)) {
						drop_pvap = true;
					}
				}
			}
			rcu_read_unlock();
		}
		if (!adopted) {
			if (pbr != nnp_br) {
				WRITE_ONCE(bc->primary_br_ifindex, 0);
				WRITE_ONCE(bc->primary_vid12, 0U);
				WRITE_ONCE(bc->primary_br_from_tc, false);
			}
			if (drop_pvap)
				WRITE_ONCE(bc->primary_vap_ifindex, 0);
		}
	} else {
		bool pbr_alive = false;

		rcu_read_lock();
		if (pbr > 0) {
			struct net_device *obr =
				dev_get_by_index_rcu(&init_net, pbr);
			pbr_alive = obr && netif_is_bridge_master(obr);
		}
		if (!pbr_alive && pbr > 0) {
			WRITE_ONCE(bc->primary_br_ifindex, 0);
			WRITE_ONCE(bc->primary_vid12, 0U);
			WRITE_ONCE(bc->primary_br_from_tc, false);
			pbr = 0;
		}
		if (pvap > 0) {
			struct net_device *vndev =
				dev_get_by_index_rcu(&init_net, pvap);
			if (!vndev || vndev->reg_state > NETREG_REGISTERED) {
				WRITE_ONCE(bc->primary_vap_ifindex, 0);
			} else if (netif_is_bridge_port(vndev)) {
				struct net_device *vbr =
					netdev_master_upper_dev_get_rcu(vndev);
				if (vbr && netif_is_bridge_master(vbr) &&
				    ((pbr <= 0 && allow_learn) ||
				     (pbr > 0 && vbr->ifindex == pbr))) {
					u16 new_vid = 0U;

					if (is_vlan_dev(vndev))
						new_vid =
							vlan_dev_vlan_id(vndev);
					else if (br_vlan_enabled(vbr))
						(void)br_vlan_get_pvid_rcu(
							vndev, &new_vid);
					WRITE_ONCE(bc->primary_br_ifindex,
						   vbr->ifindex);
					WRITE_ONCE(bc->primary_vid12,
						   new_vid & 0x0fffU);
				}
			}
		}
		rcu_read_unlock();
	}

	hi = zte_nnp_wed_flow_sta_hi();
	if (hi >= NNP_WIFI_MAX_WCID)
		hi = NNP_WIFI_MAX_WCID - 1U;
	for (wcid = 1U; wcid <= hi; ++wcid) {
		struct zte_wed_sta_resync_snap snap;
		struct nnp_wifi_sta_cfg cfg;
		u16 vid = 0U;
		u8 ap_iso = 0U, bpunt = 0U;

		if (!zte_nnp_wed_flow_get_resync_snap(wcid, bc->band_idx,
						      &snap))
			continue;
		zte_wed_eval_sta_bridge(bc, &snap.drv_meta, allow_learn,
					&vid, &ap_iso, &bpunt);
		if (vid == snap.eff_vid12 &&
		    ap_iso == snap.eff_ap_isolation &&
		    bpunt == snap.eff_bridge_punt_cpu &&
		    (snap.drv_meta.vap_ifindex <= 0 ||
		     snap.drv_meta.vap_ifindex == snap.eff_vap_ifindex))
			continue;

		if (snap.drv_meta.vap_ifindex > 0 &&
		    snap.drv_meta.vap_ifindex != snap.eff_vap_ifindex &&
		    w->nnp_ops->register_vport) {
			struct net_device *vndev =
				dev_get_by_index(&init_net,
						 snap.drv_meta.vap_ifindex);

			if (vndev) {
				if (vndev->reg_state <= NETREG_REGISTERED)
					(void)w->nnp_ops->register_vport(
						bc->band_idx, bc->chip_gen,
						vndev, bc->rx_offload_en, NULL);
				dev_put(vndev);
			}
		}

		memset(&cfg, 0, sizeof(cfg));
		ether_addr_copy(cfg.sta_mac, snap.mac);
		ether_addr_copy(cfg.mld_mac,
				snap.is_mlo ? snap.mld_mac : snap.mac);
		cfg.wcid12 = wcid;
		cfg.band_idx = snap.band_idx;
		cfg.bss_idx = snap.bss_idx;
		cfg.chip_gen = bc->chip_gen;
		cfg.authorized = snap.authorized;
		cfg.is_mlo = snap.is_mlo;
		cfg.vap_ifindex = snap.drv_meta.vap_ifindex;
		cfg.bss_vid12 = vid;
		cfg.ap_isolation = ap_iso;
		cfg.bridge_punt_cpu = bpunt;
		cfg.valid_links_mask = snap.valid_links_mask ?
				       snap.valid_links_mask :
				       (u8)BIT(bc->band_idx);
		memcpy(cfg.link_wcids12, snap.link_wcids12,
		       sizeof(cfg.link_wcids12));
		if (!cfg.is_mlo && cfg.link_wcids12[bc->band_idx] == 0U)
			cfg.link_wcids12[bc->band_idx] = wcid;

		if (w->nnp_ops->sta_upsert(&cfg) == 0)
			zte_nnp_wed_flow_set_sta_effective(wcid, vid, ap_iso,
							   bpunt, NULL);
	}
}

void zte_nnp_wed_bridge_resync_work_fn(struct work_struct *work)
{
	struct zte_nnp_woe_dev *w =
		container_of(work, struct zte_nnp_woe_dev, bridge_resync_work);
	bool allow_learn;
	unsigned int b;

	/*
	 * Serialize under `rtnl_lock` (matching canonical lock order
	 * `rtnl_lock -> g_wifi_bind_lock -> datapath_lock`) so resync always
	 * observes completed `nnp_netdev_event` / `br_switchdev` state and
	 * never races `zte_nnp_wed_setup_tc()`.
	 */
	rtnl_lock();
	allow_learn = atomic_xchg(&w->bridge_resync_learn, 0) != 0;
	if (nnp_wifi_get_primary_br_ifindex() > 0)
		allow_learn = true;
	for (b = 0U; b < w->max_bands && b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
		if (READ_ONCE(w->bands[b].attached))
			zte_wed_resync_band_stas(w, &w->bands[b], allow_learn);
	}
	rtnl_unlock();
}

void zte_nnp_wed_nnp_bridge_event_cb(int primary_br_ifindex)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	if (!w)
		return;
	if (primary_br_ifindex > 0)
		atomic_set(&w->bridge_resync_learn, 1);
	schedule_work(&w->bridge_resync_work);
}

int zte_nnp_wed_netdev_event(struct notifier_block *nb,
			     unsigned long event, void *ptr)
{
	struct zte_nnp_woe_dev *w =
		container_of(nb, struct zte_nnp_woe_dev, netdev_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	unsigned int b;

	if (!dev)
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_CHANGEUPPER: {
		struct netdev_notifier_changeupper_info *info = ptr;
		struct net_device *upper = info ? info->upper_dev : NULL;

		if (!upper || !netif_is_bridge_master(upper))
			break;
		if (!info->linking) {
			for (b = 0U; b < w->max_bands &&
				     b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
				struct zte_nnp_woe_band_ctx *bc = &w->bands[b];

				if (dev->ifindex ==
				    READ_ONCE(bc->primary_vap_ifindex)) {
					/*
					 * Keep `primary_vap_ifindex` so a
					 * recreated `br-lan` re-adopts the
					 * original primary VAP before any
					 * secondary-VLAN VAP on that band.
					 */
					WRITE_ONCE(bc->primary_br_from_tc,
						   false);
					WRITE_ONCE(bc->primary_br_ifindex, 0);
					WRITE_ONCE(bc->primary_vid12, 0U);
				}
			}
		} else {
			int nnp_br = nnp_wifi_get_primary_br_ifindex();
			bool can_learn = (nnp_br > 0 &&
					  upper->ifindex == nnp_br);

			if (!can_learn) {
				for (b = 0U; b < w->max_bands &&
					     b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
					struct zte_nnp_woe_band_ctx *bc =
						&w->bands[b];
					int pvap;

					if (!READ_ONCE(bc->attached))
						continue;
					pvap = READ_ONCE(
						bc->primary_vap_ifindex);
					if (dev->ifindex == pvap ||
					    (nnp_br <= 0 && pvap <= 0 &&
					     READ_ONCE(bc->primary_br_ifindex) <=
						0)) {
						can_learn = true;
						break;
					}
				}
			}
			if (can_learn)
				atomic_set(&w->bridge_resync_learn, 1);
		}
		schedule_work(&w->bridge_resync_work);
		break;
	}
	case NETDEV_UNREGISTER: {
		bool hit = false;

		for (b = 0U; b < w->max_bands &&
			     b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
			struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
			bool match_br = (dev->ifindex ==
					 READ_ONCE(bc->primary_br_ifindex));
			bool match_vap = (dev->ifindex ==
					  READ_ONCE(bc->primary_vap_ifindex));

			if (match_br || match_vap) {
				WRITE_ONCE(bc->primary_br_from_tc, false);
				WRITE_ONCE(bc->primary_br_ifindex, 0);
				WRITE_ONCE(bc->primary_vid12, 0U);
				if (match_vap)
					WRITE_ONCE(bc->primary_vap_ifindex, 0);
				hit = true;
			}
		}
		if (hit)
			schedule_work(&w->bridge_resync_work);
		break;
	}
	default:
		break;
	}
	return NOTIFY_DONE;
}

static int zte_nnp_wed_setup_tc(struct mtk_wed_device *wed,
				struct net_device *dev,
				enum tc_setup_type type, void *type_data)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	struct zte_nnp_woe_band_ctx *bc;

	if (!w || !wed || !dev || !type_data)
		return -EOPNOTSUPP;
	{
		struct flow_block_offload *f =
			(type == TC_SETUP_FT) ? type_data : NULL;

		/*
		 * Refuse new flowtable binds on VAPs already tearing down
		 * (NETREG_UNREGISTERING after NETDEV_UNREGISTER; #576), while
		 * keeping FLOW_BLOCK_UNBIND completely unblocked so module refs
		 * and block callbacks always release cleanly.
		 */
		if (f && f->command == FLOW_BLOCK_BIND &&
		    dev->reg_state > NETREG_REGISTERED)
			return -ENODEV;

		bc = zte_wed_resolve_netdev_band(w, wed, dev);
		if (!bc)
			return -EOPNOTSUPP;
		bc->hw_vport = (u8)(NNP_WIFI_VPORT_BAND0 + bc->band_idx);
		if (f && f->command == FLOW_BLOCK_UNBIND &&
		    dev->ifindex == READ_ONCE(bc->primary_vap_ifindex)) {
			int pbr = READ_ONCE(bc->primary_br_ifindex);
			int nnp_br = nnp_wifi_get_primary_br_ifindex();
			bool still_valid = false;

			if (dev->reg_state <= NETREG_REGISTERED && pbr > 0 &&
			    (nnp_br <= 0 || pbr == nnp_br)) {
				rcu_read_lock();
				if (netif_is_bridge_port(dev)) {
					struct net_device *br =
						netdev_master_upper_dev_get_rcu(
							dev);

					still_valid = (br &&
						       br->ifindex == pbr);
				}
				rcu_read_unlock();
			}
			WRITE_ONCE(bc->primary_br_from_tc, false);
			if (!still_valid) {
				WRITE_ONCE(bc->primary_br_ifindex, 0);
				WRITE_ONCE(bc->primary_vid12, 0U);
				WRITE_ONCE(bc->primary_vap_ifindex, 0);
			}
			zte_wed_resync_band_stas(w, bc, false);
		}
		if (dev->reg_state <= NETREG_REGISTERED &&
		    f && f->command == FLOW_BLOCK_BIND) {
			struct net_device *br;
			int nnp_br = nnp_wifi_get_primary_br_ifindex();
			int old_pbr = READ_ONCE(bc->primary_br_ifindex);
			int new_br = 0;
			u16 new_vid = 0U;
			bool pbr_dead = false;

			rcu_read_lock();
			br = netdev_master_upper_dev_get_rcu(dev);
			if (br && netif_is_bridge_master(br)) {
				new_br = br->ifindex;
				if (is_vlan_dev(dev))
					new_vid = vlan_dev_vlan_id(dev);
				else if (br_vlan_enabled(br))
					(void)br_vlan_get_pvid_rcu(dev,
								   &new_vid);
			}
			if (old_pbr > 0) {
				struct net_device *obr =
					dev_get_by_index_rcu(&init_net,
							     old_pbr);

				pbr_dead = (!obr ||
					    !netif_is_bridge_master(obr));
			}
			rcu_read_unlock();
			if (new_br > 0 &&
			    (nnp_br <= 0 || new_br == nnp_br) &&
			    (!READ_ONCE(bc->primary_br_from_tc) || pbr_dead ||
			     (nnp_br > 0 && old_pbr != nnp_br))) {
				WRITE_ONCE(bc->primary_br_ifindex, new_br);
				WRITE_ONCE(bc->primary_vid12,
					   new_vid & 0x0fffU);
				WRITE_ONCE(bc->primary_vap_ifindex,
					   dev->ifindex);
				WRITE_ONCE(bc->primary_br_from_tc, true);
				zte_wed_resync_band_stas(w, bc, true);
			}
		}

		/* Direct nf_flow_table -> NPU single deduplicated block_cb */
		return nnp_wifi_flow_setup_tc(bc->band_idx, bc->chip_gen,
					      dev, bc->rx_offload_en,
					      (u32)type, type_data);
	}
}

static void zte_nnp_wed_start_hw_rro(struct mtk_wed_device *dev, u32 irq_mask,
				     bool reset)
{
	(void)dev;
	(void)irq_mask;
	(void)reset;
}

static void zte_nnp_wed_rro_rx_ring_setup(struct mtk_wed_device *dev, int ring,
					  void __iomem *regs)
{
	(void)dev;
	(void)ring;
	(void)regs;
}

static void zte_nnp_wed_msdu_pg_rx_ring_setup(struct mtk_wed_device *dev,
					      int ring, void __iomem *regs)
{
	(void)dev;
	(void)ring;
	(void)regs;
}

static int zte_nnp_wed_ind_rx_ring_setup(struct mtk_wed_device *dev,
					 void __iomem *regs)
{
	(void)dev;
	(void)regs;
	return -EOPNOTSUPP;
}

static bool zte_nnp_wed_direct_tx_has_space(struct mtk_wed_device *dev,
					    int ring)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, ring);

	return zte_nnp_woe_direct_tx_has_space(bc);
}

static int zte_nnp_wed_direct_tx_enqueue(struct mtk_wed_device *dev, int ring,
					 const void *txwi, u32 txwi_len,
					 dma_addr_t skb_dma, u32 skb_len)
{
	struct zte_nnp_woe_band_ctx *bc = zte_wed_ring_to_band(dev, ring);

	return zte_nnp_woe_direct_tx_enqueue(bc, txwi, txwi_len,
					     skb_dma, skb_len);
}

static void zte_nnp_wed_host_txfree_notify(struct mtk_wed_device *dev,
					   u16 token_id)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	(void)dev;
	if (!w)
		return;
	(void)zte_nnp_woe_txfree_token(w, token_id);
}

static int zte_nnp_wed_sta_update(struct mtk_wed_device *dev,
				  const struct mtk_wed_sta_info *info)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	struct zte_nnp_woe_band_ctx *bc;
	struct zte_wed_sta_meta_msg meta;
	struct nnp_wifi_sta_cfg cfg;
	u8 band_idx;
	unsigned int i;
	int ret;

	(void)dev;
	if (!w || !w->nnp_ops || !info)
		return -EINVAL;
	band_idx = zte_wed_map_phy_to_woe_band(w, info->band_idx);
	bc = &w->bands[band_idx];
	if (!bc->attached)
		return -ENODEV;

	memset(&cfg, 0, sizeof(cfg));
	memcpy(cfg.sta_mac, info->addr, ETH_ALEN);
	memcpy(cfg.mld_mac, info->is_mlo ? info->mld_addr : info->addr, ETH_ALEN);
	cfg.wcid12 = info->wcid;
	cfg.band_idx = band_idx;
	cfg.bss_idx = info->bss_idx;
	cfg.chip_gen = bc->chip_gen;
	cfg.authorized = info->authorize;
	cfg.is_mlo = info->is_mlo;
	cfg.remove = info->remove;
	if (!info->remove &&
	    zte_nnp_wed_flow_get_sta_meta(info->wcid, &meta)) {
		u16 vid = 0U;
		u8 ap_iso = 0U, bpunt = 0U;

		cfg.vap_ifindex = meta.vap_ifindex;
		if (meta.vap_ifindex > 0 && w->nnp_ops->register_vport) {
			struct net_device *vndev =
				dev_get_by_index(&init_net, meta.vap_ifindex);

			if (vndev) {
				if (vndev->reg_state <= NETREG_REGISTERED)
					(void)w->nnp_ops->register_vport(
						band_idx, bc->chip_gen, vndev,
						bc->rx_offload_en, NULL);
				dev_put(vndev);
			}
		}
		zte_wed_eval_sta_bridge(bc, &meta, true, &vid, &ap_iso,
					&bpunt);
		cfg.bss_vid12 = vid;
		cfg.ap_isolation = ap_iso;
		cfg.bridge_punt_cpu = bpunt;
	}
	if (!info->is_mlo) {
		cfg.valid_links_mask = (u8)BIT(band_idx);
		cfg.link_wcids12[band_idx] = info->wcid;
	} else {
		for (i = 0U; i < NNP_WIFI_MAX_MLO_LINKS; ++i) {
			u8 wb = zte_wed_map_phy_to_woe_band(w, (u8)i);

			if ((info->valid_links & BIT(i)) &&
			    info->link_wcids[i] != 0U) {
				cfg.valid_links_mask |= (u8)BIT(wb);
				if (cfg.link_wcids12[wb] == 0U)
					cfg.link_wcids12[wb] =
						info->link_wcids[i];
				else if (cfg.link_wcids12[i] == 0U)
					cfg.link_wcids12[i] =
						info->link_wcids[i];
				if (cfg.link_wcids12[i] != 0U)
					cfg.valid_links_mask |= (u8)BIT(i);
			}
		}
	}
	if (!info->remove)
		zte_nnp_wed_flow_set_sta_effective(info->wcid, cfg.bss_vid12,
						   cfg.ap_isolation,
						   cfg.bridge_punt_cpu, &cfg);

	/* Audit-17: Reject delayed remove(wcid_old) if WCID was reused by new STA */
	if (!zte_nnp_wed_flow_sta_event(info, band_idx))
		return 0;
	ret = w->nnp_ops->sta_upsert(&cfg);
	if (ret) {
		dev_warn_ratelimited(w->dev,
				     "zte-nnp-wed: sta_upsert band=%u wcid=%u auth=%u rm=%u failed: %d\n",
				     band_idx, info->wcid, info->authorize,
				     info->remove, ret);
		zte_nnp_wed_flow_sta_sync_failed(info->wcid);
	}
	return ret;
}

static void zte_nnp_wed_tx_ba_notify(struct mtk_wed_device *dev, u16 wcid,
				     u8 tid, bool start)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();

	(void)dev;
	if (!w || !w->nnp_ops)
		return;
	(void)w->nnp_ops->tx_ba_set(wcid, tid, start);
}

static int zte_nnp_wed_rx_ba_session_cmd(struct mtk_wed_device *dev,
					 struct mtk_wed_rx_ba_args *args)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	struct nnp_wifi_rx_ba_req req;
	unsigned int i;
	int ret;

	(void)dev;
	if (!w || !w->nnp_ops || !args)
		return -EINVAL;

	/*
	 * `HAL-12 / FG-NNP-WED-19`: Clamp Wi-Fi 7 EHT 512/1024 windows to <= 256
	 * in-place so `ADDBA Resp` negotiates `<= 256` (`364 KiB` BA slot).
	 * When `eht_rx_win_clamp_en` is toggled off via debugfs and `win_size > 256`,
	 * refuse hardware BA setup (`-EOPNOTSUPP`) to avoid `364 KiB` DDR overflow!
	 */
	if (args->cmd == MTK_WED_RX_BA_START && args->win_size > 256U) {
		if (!READ_ONCE(w->eht_rx_win_clamp_en))
			return -EOPNOTSUPP;
		args->win_size = 256U;
		w->eht_win_clamped_cnt++;
	}

	memset(&req, 0, sizeof(req));
	if (args->cmd == MTK_WED_RX_BA_START)
		req.op = NNP_WIFI_RX_BA_SETUP;
	else if (args->cmd == MTK_WED_RX_BA_BAR)
		req.op = NNP_WIFI_RX_BA_BAR_SSN;
	else
		req.op = NNP_WIFI_RX_BA_TEARDOWN;

	req.primary_wcid12 = args->primary_wcid;
	req.num_links = min_t(u8, args->link_cnt, NNP_WIFI_MAX_MLO_LINKS);
	for (i = 0U; i < req.num_links; ++i)
		req.link_wcids12[i] = args->link_wcids[i];
	req.tid3 = args->tid;
	req.ssn12 = args->ssn;
	req.win_size = args->win_size;
	req.is_mlo_shared = (req.num_links > 1U) ? 1U : 0U;

	ret = w->nnp_ops->rx_ba_cmd(&req);
	if (!ret && req.op == NNP_WIFI_RX_BA_SETUP) {
		if (args->win_size == 0U)
			args->win_size = 64U;
		/*
		 * V2-4: `nnp_wifi_rx_ba_cmd` already flushed & deleted the
		 * evicted HW BAID synchronously under lock; only notify `mt76`
		 * directly here (do NOT schedule async HW TEARDOWN, which could
		 * race and tear down a freshly re-added BAID for the same key).
		 */
		if (req.evicted && req.evicted_wcid12 > 0U &&
		    req.evicted_wcid12 < NNP_WIFI_MAX_WCID)
			zte_nnp_wed_notify_mt76_ba_downgrade(
				w, req.evicted_wcid12,
				(u8)(req.evicted_tid3 & 0x7U));
	}
	return ret;
}

static int zte_nnp_wed_sta_mlo_links_update(
	struct mtk_wed_device *dev,
	const struct mtk_wed_mlo_link_info *mlo)
{
	struct zte_nnp_woe_dev *w = zte_nnp_woe_get_singleton();
	struct nnp_wifi_mlo_links links;
	u8 pri_band, sec_band;

	(void)dev;
	if (!w || !w->nnp_ops || !mlo)
		return -EINVAL;
	pri_band = zte_wed_map_phy_to_woe_band(w, mlo->pri_band);
	sec_band = zte_wed_map_phy_to_woe_band(w, mlo->sec_band);

	memset(&links, 0, sizeof(links));
	links.pri_wcid12 = mlo->pri_wcid;
	links.pri_band2 = pri_band;
	links.pri_vport6 = (u8)(NNP_WIFI_VPORT_BAND0 + pri_band);
	links.pri_bss6 = mlo->pri_bss_idx;
	links.sec_valid = (mlo->sec_valid &&
			   sec_band < w->active_num_bands) ? 1U : 0U;
	links.sec_wcid12 = mlo->sec_wcid;
	links.sec_band2 = sec_band;
	links.sec_bss6 = mlo->sec_bss_idx;
	links.tid_steer_mask = mlo->tid_steer_mask;
	links.chip_gen = w->bands[pri_band].chip_gen;

	w->mlo_link_steers++;
	return w->nnp_ops->sta_mlo_update(mlo->mld_addr, &links);
}

const struct mtk_wed_ops zte_nnp_mtk_wed_ops = {
	.attach                 = zte_nnp_wed_attach,
	.tx_ring_setup          = zte_nnp_wed_tx_ring_setup,
	.rx_ring_setup          = zte_nnp_wed_rx_ring_setup,
	.txfree_ring_setup      = zte_nnp_wed_txfree_ring_setup,
	.msg_update             = zte_nnp_wed_msg_update,
	.start                  = zte_nnp_wed_start,
	.stop                   = zte_nnp_wed_stop,
	.reset_dma              = zte_nnp_wed_reset_dma,
	.detach                 = zte_nnp_wed_detach,
	.ppe_check              = zte_nnp_wed_ppe_check,
	.reg_read               = zte_nnp_wed_reg_read,
	.reg_write              = zte_nnp_wed_reg_write,
	.irq_get                = zte_nnp_wed_irq_get,
	.irq_set_mask           = zte_nnp_wed_irq_set_mask,
	.setup_tc               = zte_nnp_wed_setup_tc,
	.start_hw_rro           = zte_nnp_wed_start_hw_rro,
	.rro_rx_ring_setup      = zte_nnp_wed_rro_rx_ring_setup,
	.msdu_pg_rx_ring_setup  = zte_nnp_wed_msdu_pg_rx_ring_setup,
	.ind_rx_ring_setup      = zte_nnp_wed_ind_rx_ring_setup,
	.direct_tx_has_space    = zte_nnp_wed_direct_tx_has_space,
	.direct_tx_enqueue      = zte_nnp_wed_direct_tx_enqueue,
	.host_txfree_notify     = zte_nnp_wed_host_txfree_notify,
	.sta_update             = zte_nnp_wed_sta_update,
	.tx_ba_notify           = zte_nnp_wed_tx_ba_notify,
	.rx_ba_session_cmd      = zte_nnp_wed_rx_ba_session_cmd,
	.sta_mlo_links_update   = zte_nnp_wed_sta_mlo_links_update,
};
