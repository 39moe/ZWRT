// SPDX-License-Identifier: GPL-2.0-only
/*
 * zte_nnp_wed_debugfs.c — `L3` On-Board Forensics & Verification `debugfs`
 * Interface (`/sys/kernel/debug/zte_nnp_wed/`) for `kmod-zte-nnp-wed` (`v3.0`).
 *
 * Nodes Provided:
 *   - `status`: Global WOE lease, hardware ring / token / SER / MLO counters
 *   - `mlo_ba_table`: Live `NPPT+0x18000` `EN_REG (0x3e ECO)`, `TU_TIME`, 32 BAIDs
 *   - `conservation_check`: Atomic `EQ2` (TX Token) & `EQ3` (`4032` RX Slab) proof
 *   - `eht_rx_win_clamp`: Read/write `0` or `1` (`<= 256` EHT ADDBA Resp clamp)
 *   - `ser_trigger`: Write `L1`, `L0.5`, or `GC` to exercise SER & 256 KiB Quarantine
 *
 * Zero C bitfields (`FG-030`). Every function `< 512 B` AArch64 stack frame.
 */
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include "zte_nnp_woe_core.h"

static const char *zte_prof_name(enum zte_nnp_woe_profile p)
{
	switch (p) {
	case ZTE_WOE_PROF_MTK_CONNAC2:
		return "mtk-connac2-wifi6";
	case ZTE_WOE_PROF_MTK_CONNAC3_2B:
		return "mtk-connac3-wifi7-2band";
	case ZTE_WOE_PROF_MTK_CONNAC3_3B:
		return "mtk-connac3-wifi7-3band";
	case ZTE_WOE_PROF_QCA_ATH12K_32B:
		return "qca-ath12k-32b";
	default:
		return "none";
	}
}

static int zte_wed_status_show(struct seq_file *m, void *v)
{
	struct zte_nnp_woe_dev *w = m->private;
	u32 en_reg;
	unsigned int b;

	(void)v;
	if (!w)
		return 0;

	en_reg = nnp_wifi_hw_reorder_read_en_reg();
	seq_printf(m, "chip=%s\n", w->is_zx279132 ? "zx279132" : "zx279133");
	seq_printf(m, "profile=%s(%u)\n",
		   zte_prof_name(w->active_prof), (u32)w->active_prof);
	seq_printf(m, "lease_owner=%s\n",
		   w->lease_owner[0] ? w->lease_owner : "none");
	seq_printf(m, "desc_mode=%u\n",
		   (w->active_prof == ZTE_WOE_PROF_QCA_ATH12K_32B) ? 1U : 0U);
	seq_printf(m, "dts_force_32b_ext=%u\n", w->dts_force_32b_ext ? 1U : 0U);
	seq_printf(m, "active_bands=%u/%u\n", w->active_num_bands, w->max_bands);
	seq_printf(m, "woe_ddr_base=0x%08x\n", w->ledger.base_pa);
	seq_printf(m, "woe_ddr_bytes=0x%08x\n", w->ledger.total_bytes);
	seq_printf(m, "reorder_en_reg=0x%08x eco_0x3e_ok=%u\n",
		   en_reg, ((en_reg & 0x3eU) == 0x3eU) ? 1U : 0U);
	seq_printf(m, "eht_rx_win_clamp_en=%u clamped_cnt=%llu\n",
		   READ_ONCE(w->eht_rx_win_clamp_en) ? 1U : 0U,
		   w->eht_win_clamped_cnt);
	seq_printf(m, "mlo_link_steers=%llu\n", w->mlo_link_steers);
	seq_printf(m, "ser_in_progress=%u ser_l1_resets=%llu ser_l05_resets=%llu\n",
		   READ_ONCE(w->ser_in_progress) ? 1U : 0U,
		   w->ser_l1_resets, w->ser_l05_resets);
	seq_printf(m, "ser_quar_chunk_releases=%llu ser_quar_timeout_releases=%llu\n",
		   w->ser_quar_chunk_releases, w->ser_quar_timeout_releases);
	seq_printf(m, "plcr_upd=%llu fdb_touch=%llu wired_press=%u\n",
		   w->plcr_updates, w->fdb_touches,
		   READ_ONCE(w->wired_pressure_lvl));
	seq_printf(m, "rx_reo_trap_ok=%llu rx_reo_bar_drops=%llu rx_reo_flag9=%llu rx_bad_pa=%llu\n",
		   w->rx_reo_trap_ok, w->rx_reo_bar_drops,
		   w->rx_reo_flag9_downgrades, w->rx_bad_pa_drops);

	for (b = 0U; b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		unsigned long flags;
		u32 tf, ti, tq;
		u64 tkp, txf, edef, eres, dup, bad, cdm, rxr, rxf;

		spin_lock_irqsave(&bc->tx_lock, flags);
		tf = bc->tok_free;
		ti = bc->tok_inflight;
		tq = bc->tok_quarantined;
		tkp = bc->tx_tkpla_harvested;
		txf = bc->tx_host_txfree_ok;
		edef = bc->tx_early_txfree_deferred;
		eres = bc->tx_early_txfree_resolved;
		dup = bc->tx_dup_txfree_drops;
		bad = bc->tx_bad_token_drops;
		cdm = bc->tx_cpu_dmad_pkts;
		rxr = bc->rx_recycled_slots;
		rxf = bc->rx_refilled_descs;
		spin_unlock_irqrestore(&bc->tx_lock, flags);

		{
			u32 tx_drd = bc->tx_dmad_rd;
			u32 woe_trd = bc->woe_txd_rd;
			u32 cpu_dn = bc->cpu_txd_done;

			if (!w->is_zx279132 && w->regs && bc->attached) {
				u32 r = bc->hw_ring_idx;

				tx_drd = readl(w->regs +
					       ZX133_WOE_TX_DMAD_RING_RD(r)) &
					 0xfffU;
				woe_trd = readl(w->regs +
						ZX133_WOE_TX_TXD_RING_RD(r)) &
					  0xfffU;
			}
			seq_printf(m,
				   "band%u: attached=%u started=%u ring=%u vport=%u bar0=0x%08x tok=[%u..%u](%u) free=%u inflight=%u quar=%u tkpla=%llu txfree=%llu early_def=%llu early_res=%llu dup_drop=%llu bad_drop=%llu cpu_dmad=%llu didx_fwd=%llu rx_recycled=%llu rx_refilled=%llu",
				   b, bc->attached ? 1U : 0U, bc->started ? 1U : 0U,
				   bc->hw_ring_idx, bc->hw_vport,
				   bc->pcie_bar0_bus_base, bc->token_start,
				   bc->token_count ?
				   (u32)(bc->token_start + bc->token_count - 1U) : 0U,
				   bc->token_count, tf, ti, tq,
				   tkp, txf, edef, eres, dup, bad, cdm,
				   bc->rx_didx_fwd, rxr, rxf);
			seq_printf(m,
				   " tx_irq=%llu rx_irq=%llu punt_ok=%llu punt_drop=%llu punt_r=12:%llu,13:%llu,14:%llu,17:%llu,1a:%llu,oth:%llu tx_dmad_rd=%u woe_txd_rd=%u tx_wait=%u bad_didx=%u cpu_prod=%u cpu_done=%u cpu_peak=%u cpu_full=%u cpu_kick=%u tx_heal=%u rx_heal=%u tx_batch=%llu dup_tok=%u/%u rx_napi=%llu ddone_wait=%llu ddone_max_us=%u rx_pend=%u\n",
				   bc->tx_irq_cnt, bc->rx_irq_cnt,
				   bc->rx_punt_ok, bc->rx_punt_drop,
				   bc->rx_punt_reason[0], bc->rx_punt_reason[1],
				   bc->rx_punt_reason[2], bc->rx_punt_reason[3],
				   bc->rx_punt_reason[4], bc->rx_punt_reason[5],
				   tx_drd, woe_trd,
				   bc->tx_space_wait, bc->tx_bad_didx,
				   bc->cpu_dmad_prod, cpu_dn,
				   bc->cpu_dmad_inflight_peak, bc->cpu_dmad_full,
				   bc->cpu_dmad_kick, bc->tx_irq_heals,
				   bc->rx_irq_heals, bc->tx_batch_calls,
				   bc->tx_last_dup_tok, bc->tx_last_dup_state,
				   w->rx_napi_polls, bc->rx_ddone_wait_cnt,
				   bc->rx_ddone_max_us, bc->rx_pend_cnt);
		}
		if (w->is_zx279132 && w->regs && b < 2U) {
			u32 cb = b * ZX132_WOE_CORE_STRIDE;
			u32 rx_wr = readl(w->regs + cb + ZX132_WOE_RX_DESC_Q_WR);
			u32 rx_rd = readl(w->regs + cb + ZX132_WOE_RX_DESC_Q_RD);
			u32 wfdma_didx = (bc->wfdma_rx_regs && bc->rx_ring_depth) ?
				readl(bc->wfdma_rx_regs + 0x0cU) : 0U;
			u32 wfdma_bl = bc->rx_ring_depth ?
				((wfdma_didx + bc->rx_ring_depth -
				  (bc->rx_woe_wr % bc->rx_ring_depth)) %
				 bc->rx_ring_depth) : 0U;
			u32 woe_bl = bc->rx_ring_depth ?
				((rx_wr + bc->rx_ring_depth -
				  (rx_rd % bc->rx_ring_depth)) %
				 bc->rx_ring_depth) : 0U;

			seq_printf(m,
				   "band%u_hw: ctrl=0x%x tx_desc=0x%08x rx_desc=0x%08x tx_wr=0x%08x tx_rd=0x%08x rx_wr=0x%08x cpu=%u/%u/%u txdmad=%u/%u",
				   b,
				   readl(w->regs + cb + ZX132_WOE_CTRL),
				   bc->wfdma_tx_desc_pa,
				   bc->wfdma_rx_desc_pa,
				   readl(w->regs + cb + ZX132_WOE_TX_TRIGGERQ_WR_ADDR),
				   readl(w->regs + cb + ZX132_WOE_TX_DMAD_RD_PTR_ADDR),
				   readl(w->regs + cb + ZX132_WOE_RX_PCIE_WR_ADDR),
				   readl(w->regs + cb + ZX132_WOE_CPU_DMAD_WR),
				   readl(w->regs + cb + ZX132_WOE_CPU_DMAD_RD),
				   readl(w->regs + cb + ZX132_WOE_CPU_DMAD_RD_UPD),
				   readl(w->regs + cb + ZX132_WOE_TX_DMAD_WR),
				   readl(w->regs + cb + ZX132_WOE_TX_DMAD_RD));
			seq_printf(m,
				   " txd=%u/%u rx=%u/%u/%u rx_bl=%u/%u buf=%u/%u tok=%u/%u tx_sta=0x%x\n",
				   readl(w->regs + cb + ZX132_WOE_TX_TXD_RING_WR),
				   readl(w->regs + cb + ZX132_WOE_TX_TXD_RING_RD),
				   rx_wr, rx_rd,
				   readl(w->regs + cb + ZX132_WOE_RX_DESC_Q_CPU_RD_PTR),
				   wfdma_bl, woe_bl,
				   readl(w->regs + cb + ZX132_WOE_TX_BUF_RING_WR),
				   readl(w->regs + cb + ZX132_WOE_TX_BUF_RING_RD),
				   readl(w->regs + cb + ZX132_WOE_TX_TOK_RING_WR),
				   readl(w->regs + cb + ZX132_WOE_TX_TOK_RING_RD),
				   readl(w->regs + cb + ZX132_WOE_TX_INT_STATUS));
		}
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_wed_status);

static int zte_wed_mlo_ba_table_show(struct seq_file *m, void *v)
{
	struct nnp_wifi_ba_dump_entry *entries;
	u32 en_reg = 0U, tu_reg = 0U, sta_bmap = 0U;
	int cnt, i;

	(void)v;
	entries = kcalloc(NNP_WIFI_MAX_HW_BAIDS, sizeof(*entries), GFP_KERNEL);
	if (!entries)
		return -ENOMEM;

	cnt = nnp_wifi_dump_ba_table(entries, NNP_WIFI_MAX_HW_BAIDS,
				     &en_reg, &tu_reg, &sta_bmap);
	seq_printf(m, "reorder_en_reg=0x%08x eco_0x3e=%u tu_aging=%u hw_sta_bmap=0x%08x\n",
		   en_reg, ((en_reg & 0x3eU) == 0x3eU) ? 1U : 0U,
		   tu_reg, sta_bmap);
	if (cnt > 0) {
		for (i = 0; i < cnt; ++i) {
			const struct nnp_wifi_ba_dump_entry *e = &entries[i];

			if (!e->in_use)
				continue;
			seq_printf(m,
				   "baid=%u mlo_shared=%u tid=%u pri_wcid=%u links=%u[%u,%u,%u] ssn=%u win_size=%u win_code=%u\n",
				   e->baid, e->is_mlo_shared, e->tid3,
				   e->primary_wcid12, e->num_links,
				   e->link_wcids12[0], e->link_wcids12[1],
				   e->link_wcids12[2], e->ssn12,
				   e->win_size, e->win_code3);
		}
	}
	kfree(entries);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_wed_mlo_ba_table);

static int zte_wed_conservation_check_show(struct seq_file *m, void *v)
{
	struct zte_nnp_woe_dev *w = m->private;
	unsigned long flags;
	u32 tok_sum = 0U, tok_budget = 0U, b, c;
	u32 rx_free, rx_wfdma, rx_ppu, rx_quar, rx_sum, rx_total, draining = 0U;
	bool eq2_ok = true, eq3_ok;

	(void)v;
	if (!w)
		return 0;

	for (b = 0U; b < w->max_bands; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		u32 b_sum, b_cap;

		if (!bc->attached || !bc->tx_seeded)
			continue;
		spin_lock_irqsave(&bc->tx_lock, flags);
		b_sum = bc->tok_free + bc->tok_inflight + bc->tok_quarantined;
		b_cap = bc->token_count;
		spin_unlock_irqrestore(&bc->tx_lock, flags);

		if (b_sum != b_cap)
			eq2_ok = false;
		tok_sum += b_sum;
		tok_budget += b_cap;
	}
	if (tok_budget > ZTE_NNP_WOE_TKPLA_DEPTH)
		eq2_ok = false;

	rx_total = min_t(u32, w->ledger.rx_slab_slots, ZTE_NNP_WOE_RX_SLAB_SLOTS);
	spin_lock_irqsave(&w->rx_slab_lock, flags);
	rx_free = w->rx_free_top;
	rx_wfdma = w->rx_in_wfdma;
	rx_ppu = w->rx_in_ppu_ba;
	rx_quar = w->rx_quarantined_slots;
	for (c = 0U; c < ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS; ++c) {
		if (w->quar_chunks[c].draining)
			draining++;
	}
	spin_unlock_irqrestore(&w->rx_slab_lock, flags);

	rx_sum = rx_free + rx_wfdma + rx_ppu + rx_quar;
	eq3_ok = (rx_sum == rx_total);

	seq_printf(m, "EQ2_TOKEN_SUM=%u EQ2_TOKEN_BUDGET=%u TKPLA_MAX=%u EQ2_CONSERVATION=%s\n",
		   tok_sum, tok_budget, ZTE_NNP_WOE_TKPLA_DEPTH,
		   eq2_ok ? "PASS" : "FAIL");
	seq_printf(m,
		   "EQ3_RX_FREE=%u EQ3_RX_IN_WFDMA=%u EQ3_RX_IN_PPU_BA=%u EQ3_RX_QUARANTINED=%u EQ3_RX_SUM=%u EQ3_RX_TOTAL=%u DRAINING_CHUNKS=%u EQ3_CONSERVATION=%s\n",
		   rx_free, rx_wfdma, rx_ppu, rx_quar, rx_sum, rx_total,
		   draining, eq3_ok ? "PASS" : "FAIL");
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_wed_conservation_check);

static ssize_t zte_wed_clamp_read(struct file *file, char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct zte_nnp_woe_dev *w = file->private_data;
	char buf[8];
	int len;

	len = scnprintf(buf, sizeof(buf), "%u\n",
			(w && READ_ONCE(w->eht_rx_win_clamp_en)) ? 1U : 0U);
	return simple_read_from_buffer(ubuf, count, ppos, buf, (size_t)len);
}

static ssize_t zte_wed_clamp_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct zte_nnp_woe_dev *w = file->private_data;
	bool val;
	int ret;

	(void)ppos;
	if (!w)
		return -ENODEV;
	ret = kstrtobool_from_user(ubuf, count, &val);
	if (ret)
		return ret;
	WRITE_ONCE(w->eht_rx_win_clamp_en, val);
	return (ssize_t)count;
}

static const struct file_operations zte_wed_clamp_fops = {
	.owner  = THIS_MODULE,
	.open   = simple_open,
	.read   = zte_wed_clamp_read,
	.write  = zte_wed_clamp_write,
	.llseek = default_llseek,
};

static ssize_t zte_wed_ser_read(struct file *file, char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct zte_nnp_woe_dev *w = file->private_data;
	char buf[96];
	int len;

	if (!w)
		return -ENODEV;
	len = scnprintf(buf, sizeof(buf), "l1=%llu l05=%llu quar_slots=%u\n",
			w->ser_l1_resets, w->ser_l05_resets,
			READ_ONCE(w->rx_quarantined_slots));
	return simple_read_from_buffer(ubuf, count, ppos, buf, (size_t)len);
}

static ssize_t zte_wed_ser_write(struct file *file, const char __user *ubuf,
				 size_t count, loff_t *ppos)
{
	struct zte_nnp_woe_dev *w = file->private_data;
	char cmd[16];
	size_t n;

	(void)ppos;
	if (!w)
		return -ENODEV;
	n = min_t(size_t, count, sizeof(cmd) - 1U);
	if (copy_from_user(cmd, ubuf, n))
		return -EFAULT;
	cmd[n] = '\0';
	strim(cmd);

	if (sysfs_streq(cmd, "L1") || sysfs_streq(cmd, "l1") ||
	    sysfs_streq(cmd, "1")) {
		zte_nnp_woe_ser_reset_exec(w, w->primary_wed, false);
	} else if (sysfs_streq(cmd, "L0.5") || sysfs_streq(cmd, "l0.5") ||
		   sysfs_streq(cmd, "l05") || sysfs_streq(cmd, "2")) {
		zte_nnp_woe_ser_reset_exec(w, NULL, true);
	} else if (sysfs_streq(cmd, "GC") || sysfs_streq(cmd, "gc")) {
		schedule_delayed_work(&w->ser_quar_gc_work, 0);
	} else {
		return -EINVAL;
	}
	return (ssize_t)count;
}

static const struct file_operations zte_wed_ser_fops = {
	.owner  = THIS_MODULE,
	.open   = simple_open,
	.read   = zte_wed_ser_read,
	.write  = zte_wed_ser_write,
	.llseek = default_llseek,
};

static int zte_wed_tx_inspect_show(struct seq_file *m, void *v)
{
	struct zte_nnp_woe_dev *w = m->private;
	unsigned int b;

	if (!w || !w->regs)
		return 0;
	if (w->is_zx279132) {
		seq_puts(m, "tx_inspect: zx279132 not implemented\n");
		return 0;
	}
	seq_printf(m,
		   "woe133: mode=0x%08x ring_en=0x%08x band_sel=0x%08x qmap0=0x%08x qmap1=0x%08x tkpla_wr=0x%08x tkpla_rd=0x%08x\n",
		   readl(w->regs + ZX133_WOE_TX_MODE_EN),
		   readl(w->regs + ZX133_WOE_TX_RING_EN),
		   readl(w->regs + ZX133_WOE_TX_RING_BAND_SEL),
		   readl(w->regs + ZX133_WOE_EXT_QUE_MAP0),
		   readl(w->regs + ZX133_WOE_EXT_QUE_MAP1),
		   readl(w->regs + ZX133_WOE_TKPLA_WRP),
		   readl(w->regs + ZX133_WOE_TKPLA_RDP));

	for (b = 0U; b < w->max_bands && b < ZTE_NNP_WOE_MAX_BANDS; ++b) {
		struct zte_nnp_woe_band_ctx *bc = &w->bands[b];
		const struct zte_nnp_woe_band_rings *br = &w->ledger.bands[b];
		u32 r = bc->hw_ring_idx;
		u32 txd_wr, txd_rd, dmad_wr, dmad_rd, tok_wr, tok_rd, cpu_wr, cpu_rd;
		unsigned int k, idx;

		if (!bc->attached)
			continue;
		txd_wr = readl(w->regs + ZX133_WOE_TX_TXD_RING_WR(r));
		txd_rd = readl(w->regs + ZX133_WOE_TX_TXD_RING_RD(r));
		dmad_wr = readl(w->regs + ZX133_WOE_TX_DMAD_RING_WR(r));
		dmad_rd = readl(w->regs + ZX133_WOE_TX_DMAD_RING_RD(r));
		tok_wr = readl(w->regs + ZX133_WOE_TX_TOK_RING_WR(b));
		tok_rd = readl(w->regs + ZX133_WOE_TX_TOK_RING_RD(b));
		cpu_wr = readl(w->regs + ZX133_WOE_TX_CPU_DMAD_WR(b));
		cpu_rd = readl(w->regs + ZX133_WOE_TX_CPU_DMAD_RD(b));
		seq_printf(m,
			   "band%u(r=%u): txd=%u/%u dmad=%u/%u tok=%u/%u cpu=%u/%u\n",
			   b, r, txd_wr, txd_rd, dmad_wr, dmad_rd,
			   tok_wr, tok_rd, cpu_wr, cpu_rd);

		if (!br->txd_ring_va || !br->tx_pool_va)
			continue;
		for (k = 1U; k <= 2U; ++k) {
			u32 dw[19];
			u32 pa;
			unsigned int i;

			idx = (txd_wr - k) & (ZTE_NNP_WOE_RING_DEPTH_MAX - 1U);
			for (i = 0U; i < 19U; ++i)
				dw[i] = readl((u8 __iomem *)br->txd_ring_va +
					      idx * ZTE_NNP_WOE_MTK_TXD_BYTES +
					      i * 4U);
			if (!dw[0] && !dw[8] && !dw[9] && !dw[10])
				continue;
			seq_printf(m,
				   "  txd[%u]: dw0=%08x dw1=%08x dw8=%08x dw9=%08x dw10=%08x dw16=%08x\n",
				   idx, dw[0], dw[1], dw[8], dw[9], dw[10], dw[16]);
			pa = dw[10];
			if (pa >= br->tx_pool_pa &&
			    pa + 64U <= br->tx_pool_pa + br->tx_pool_bytes) {
				u32 off = pa - br->tx_pool_pa;

				seq_printf(m, "  pkt@%08x:", pa);
				for (i = 0U; i < 16U; ++i)
					seq_printf(m, " %08x",
						   readl((u8 __iomem *)br->tx_pool_va +
							 off + i * 4U));
				seq_putc(m, '\n');
			}
		}
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(zte_wed_tx_inspect);

void zte_nnp_wed_debugfs_init(struct zte_nnp_woe_dev *w)
{
	struct dentry *dir;

	if (!w || w->debugfs_dir)
		return;
	dir = debugfs_create_dir("zte_nnp_wed", NULL);
	if (IS_ERR_OR_NULL(dir))
		return;

	w->debugfs_dir = dir;
	debugfs_create_file("status", 0444, dir, w, &zte_wed_status_fops);
	debugfs_create_file("mlo_ba_table", 0444, dir, w,
			    &zte_wed_mlo_ba_table_fops);
	debugfs_create_file("conservation_check", 0444, dir, w,
			    &zte_wed_conservation_check_fops);
	debugfs_create_file("eht_rx_win_clamp", 0644, dir, w,
			    &zte_wed_clamp_fops);
	debugfs_create_file("ser_trigger", 0644, dir, w, &zte_wed_ser_fops);
	debugfs_create_file("tx_inspect", 0444, dir, w,
			    &zte_wed_tx_inspect_fops);
}

void zte_nnp_wed_debugfs_exit(struct zte_nnp_woe_dev *w)
{
	if (!w || !w->debugfs_dir)
		return;
	debugfs_remove_recursive(w->debugfs_dir);
	w->debugfs_dir = NULL;
}
