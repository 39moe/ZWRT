// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scheme B Clean-Sheet Bare-Metal NPU Driver (`kmod-zte-npu-native` v2.2.2)
 * Zero-DT-Change STAR SG350H Binding (`lan1` 2.5G XMAC0/XPCS0/Uni-SerDes
 * `phylink` `hw_port=5` + `lan2..lan4` SMAC1..3 `hw_port=2..4`), Mutual-Exclusion
 * Lock vs `npu.ko`, FG-026 RX Free-Ring Drift Guard, FG-027/FG-082 Safe DMA Quiesce
 * & ZX279133 Clock-Gate Reset Erratum Guard, FG-061 Multi-Port Clock Mux, and IDM NAPI.
 */
#include <linux/if_vlan.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/mfd/syscon.h>
#include <linux/mii.h>
#include <linux/module.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <net/gso.h>
#include "znpb_drv.h"
#include "znpb_pon.h"
#include "nnp_flow_table.h"

static char *fw_name;
module_param(fw_name, charp, 0444);
MODULE_PARM_DESC(fw_name, "NNP base firmware image path ([prefix-]nnp.bin, auto-selected per chip if unset)");

static bool hw_flow_offload;
module_param(hw_flow_offload, bool, 0644);
MODULE_PARM_DESC(hw_flow_offload, "Opt-in Linux TC_SETUP_FT hardware flowtable offload (default: false, preserving Wave-1 baseline)");

static bool mc_mode;
module_param(mc_mode, bool, 0644);
MODULE_PARM_DESC(mc_mode, "Load mathematically compressed V1 microcode from zte/mc/<chip>/ (default: false)");

static bool slota_mode;
module_param(slota_mode, bool, 0644);
MODULE_PARM_DESC(slota_mode, "Load Slot-A feature-parity V1 microcode from zte/slota/<chip>/ (default: false)");

static const char * const znpb_clock_names[ZNPB_NUM_CLOCKS] = {
	"idm-aclk", "tm-aclk", "pclk", "smac-wclk", "woe1-wclk", "mac-wclk",
};

/*
 * FG-082 ZX279133 Silicon Reset Erratum Guard:
 * Dropping NPPT bus clock `enable_count` to 0 after NPPT activity triggers a
 * whole-board ZX279133 hardware reset ~1s later (`zx279133-netdev.c:367`).
 * Only balance our `prepare_enable` reference on clocks that already had
 * `enable_count >= 1` prior to `znpb_probe()`, never gating any clock to 0.
 */
static void znpb_clocks_put_safe(struct znpb_priv *priv)
{
	u32 i;

	for (i = 0; i < ZNPB_NUM_CLOCKS; ++i) {
		if (priv->clk_was_enabled[i] && priv->clocks[i].clk)
			clk_disable_unprepare(priv->clocks[i].clk);
	}
}

static inline u32 znpb_idm_tx_doorbell_reg(unsigned int q)
{
	return q == 0U ? 0x0080U : 4U * (q + 39U);
}

static inline u32 znpb_idm_tx_done_reg(unsigned int q)
{
	return q == 0U ? 0x0084U : 4U * (q + 42U);
}

static struct net_device *znpb_ndev_for_hw_port(struct znpb_priv *priv, u8 hw_port)
{
	u8 prim = priv->primary_hw_port ?
		  priv->primary_hw_port : ZNPB_DEFAULT_PRIMARY_HW_PORT;
	struct net_device *pon_ndev = READ_ONCE(priv->pon_ndev);
	u32 i;

	if (pon_ndev && hw_port == priv->pon_hw_port)
		return pon_ndev;
	if (hw_port == prim)
		return priv->primary_ndev;
	for (i = 0; i < priv->ge_port_count; ++i) {
		if (priv->ge_ports[i].active &&
		    priv->ge_ports[i].hw_port == hw_port)
			return priv->ge_ports[i].ndev;
	}
	return priv->primary_ndev;
}

static void znpb_q0_reclaim_locked(struct znpb_priv *priv)
{
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	u16 hw_done = readl(idm + znpb_idm_tx_done_reg(ZNPB_IDM_OMCI_TX_QUEUE)) &
		      0xffffU;
	u16 delta = hw_done - priv->q0_tx_done_hw;

	if (delta > priv->q0_tx_pending)
		delta = priv->q0_tx_pending;
	priv->q0_tx_done_hw = hw_done;
	priv->q0_tx_pending -= delta;
}

int znpb_idm_q0_xmit_omci(struct znpb_priv *priv, const u8 *wire_in,
			  u16 wire_in_len, u16 omcc_gem_id, bool add_ppu_hdr)
{
	void __iomem *idm;
	struct znpb_idm_desc *desc;
	u32 addr0_le = 0U, body_le[7];
	u16 prod, slot_idx, dma_wire_len = 0U;
	u8 *slot_buf;
	dma_addr_t slot_dma;
	int err;

	if (!priv || !priv->hw_ready || !priv->q0_tx_buf || !wire_in)
		return -ENODEV;

	idm = priv->nppt_base + ZNPB_IDM_BASE;
	spin_lock_bh(&priv->q0_tx_lock);
	znpb_q0_reclaim_locked(priv);
	if (priv->q0_tx_pending >= ZNPB_IDM_Q0_SLOTS) {
		spin_unlock_bh(&priv->q0_tx_lock);
		return -ENOSPC;
	}
	prod = priv->q0_tx_prod;
	slot_idx = prod & (ZNPB_IDM_Q0_SLOTS - 1U);
	slot_buf = priv->q0_tx_buf + (size_t)slot_idx * ZNPB_IDM_Q0_SLOT_BYTES;
	slot_dma = priv->q0_tx_dma + (dma_addr_t)slot_idx * ZNPB_IDM_Q0_SLOT_BYTES;

	err = nnp_pon_stage_omci_q0_tx((u64)slot_dma, slot_buf,
				       ZNPB_IDM_Q0_SLOT_BYTES, wire_in,
				       wire_in_len, omcc_gem_id, add_ppu_hdr,
				       &dma_wire_len, &addr0_le, body_le);
	if (err) {
		spin_unlock_bh(&priv->q0_tx_lock);
		return err;
	}

	desc = &priv->tx_descs[ZNPB_IDM_OMCI_TX_QUEUE * ZNPB_IDM_TX_DEPTH + prod];
	WRITE_ONCE(desc->address, 0);
	WRITE_ONCE(desc->length_flags, (__force __le32)body_le[0]);
	memcpy(desc->metadata, &body_le[1], sizeof(desc->metadata));
	dma_wmb();
	WRITE_ONCE(desc->address, (__force __le32)addr0_le);

	priv->q0_tx_prod = (prod + 1U) & (ZNPB_IDM_TX_DEPTH - 1U);
	priv->q0_tx_pending++;
	priv->tx_q0_omci_frames++;
	dma_wmb();
	writel(1U << 17, idm + znpb_idm_tx_doorbell_reg(ZNPB_IDM_OMCI_TX_QUEUE));
	spin_unlock_bh(&priv->q0_tx_lock);
	return 0;
}

int znpb_idm_q0_xmit_epon_oam(struct znpb_priv *priv, const u8 *oam_frame,
			      u16 frame_len, u16 llid_idx)
{
	void __iomem *idm;
	struct znpb_idm_desc *desc;
	u32 addr0_le = 0U, body_le[7];
	u16 prod, slot_idx, dma_wire_len = 0U;
	u8 *slot_buf;
	dma_addr_t slot_dma;
	int err;

	if (!priv || !priv->hw_ready || !priv->q0_tx_buf || !oam_frame)
		return -ENODEV;

	idm = priv->nppt_base + ZNPB_IDM_BASE;
	spin_lock_bh(&priv->q0_tx_lock);
	znpb_q0_reclaim_locked(priv);
	if (priv->q0_tx_pending >= ZNPB_IDM_Q0_SLOTS) {
		spin_unlock_bh(&priv->q0_tx_lock);
		return -ENOSPC;
	}
	prod = priv->q0_tx_prod;
	slot_idx = prod & (ZNPB_IDM_Q0_SLOTS - 1U);
	slot_buf = priv->q0_tx_buf + (size_t)slot_idx * ZNPB_IDM_Q0_SLOT_BYTES;
	slot_dma = priv->q0_tx_dma + (dma_addr_t)slot_idx * ZNPB_IDM_Q0_SLOT_BYTES;

	err = nnp_pon_stage_epon_oam_q0_tx((u64)slot_dma, slot_buf,
					   ZNPB_IDM_Q0_SLOT_BYTES, oam_frame,
					   frame_len, llid_idx, &dma_wire_len,
					   &addr0_le, body_le);
	if (err) {
		spin_unlock_bh(&priv->q0_tx_lock);
		return err;
	}

	desc = &priv->tx_descs[ZNPB_IDM_OMCI_TX_QUEUE * ZNPB_IDM_TX_DEPTH + prod];
	WRITE_ONCE(desc->address, 0);
	WRITE_ONCE(desc->length_flags, (__force __le32)body_le[0]);
	memcpy(desc->metadata, &body_le[1], sizeof(desc->metadata));
	dma_wmb();
	WRITE_ONCE(desc->address, (__force __le32)addr0_le);

	priv->q0_tx_prod = (prod + 1U) & (ZNPB_IDM_TX_DEPTH - 1U);
	priv->q0_tx_pending++;
	priv->tx_q0_oam_frames++;
	dma_wmb();
	writel(1U << 17, idm + znpb_idm_tx_doorbell_reg(ZNPB_IDM_OMCI_TX_QUEUE));
	spin_unlock_bh(&priv->q0_tx_lock);
	return 0;
}

static void znpb_tx_reclaim_locked(struct znpb_priv *priv)
{
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	u16 hw_done = readl(idm + znpb_idm_tx_done_reg(ZNPB_IDM_CPU_TX_QUEUE)) &
		      0xffffU;
	u16 delta = hw_done - priv->tx_done_hw;

	if (delta > priv->tx_pending)
		delta = priv->tx_pending;
	priv->tx_done_hw = hw_done;

	while (delta--) {
		struct znpb_tx_slot *sl = &priv->tx_slots[priv->tx_cons];

		if (sl->skb) {
			dma_unmap_single(priv->dev, sl->dma, sl->len,
					 DMA_TO_DEVICE);
			dev_consume_skb_any(sl->skb);
		}
		memset(sl, 0, sizeof(*sl));
		priv->tx_cons = (priv->tx_cons + 1U) & (ZNPB_IDM_TX_DEPTH - 1U);
		priv->tx_pending--;
	}
}

static void znpb_idm_post_rx_buf(struct znpb_priv *priv, unsigned int idx)
{
	struct znpb_rx_buf *rb = &priv->rx_pool[idx];

	WRITE_ONCE(priv->rx_normal_bp[priv->rx_bp_prod],
		   cpu_to_be32(lower_32_bits(rb->dma)));
	priv->rx_bp_prod = (priv->rx_bp_prod + 1U) & (ZNPB_IDM_BP_RING_SIZE - 1U);
	rb->in_hw = true;
}

static inline u32 znpb_rx_dma_hash(u32 dma32)
{
	return ((dma32 >> 11) ^ (dma32 >> 20)) & ZNPB_RX_DMA_HT_MASK;
}

static void znpb_rx_dma_ht_build(struct znpb_priv *priv)
{
	u32 i;

	memset(priv->rx_dma_ht, 0xff, sizeof(priv->rx_dma_ht));
	for (i = 0; i < ZNPB_IDM_RX_BUF_COUNT; ++i) {
		u32 h = znpb_rx_dma_hash(lower_32_bits(priv->rx_pool[i].dma));

		while (priv->rx_dma_ht[h] != ZNPB_RX_DMA_HT_EMPTY)
			h = (h + 1U) & ZNPB_RX_DMA_HT_MASK;
		priv->rx_dma_ht[h] = (u16)i;
	}
}

static inline int znpb_rx_dma_ht_lookup(const struct znpb_priv *priv, u32 dma32)
{
	u32 h = znpb_rx_dma_hash(dma32);
	u32 probes;

	for (probes = 0; probes < ZNPB_RX_DMA_HT_SIZE; ++probes) {
		u16 idx = priv->rx_dma_ht[h];

		if (idx == ZNPB_RX_DMA_HT_EMPTY)
			return -1;
		if (priv->rx_pool[idx].in_hw &&
		    lower_32_bits(priv->rx_pool[idx].dma) == dma32)
			return (int)idx;
		h = (h + 1U) & ZNPB_RX_DMA_HT_MASK;
	}
	return -1;
}

static int znpb_idm_rings_prepare(struct znpb_priv *priv)
{
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	u32 val, i;

	memset(priv->rx_descs, 0,
	       sizeof(*priv->rx_descs) * ZNPB_IDM_RX_QUEUES * ZNPB_IDM_RX_RING_SIZE);
	memset(priv->tx_descs, 0,
	       sizeof(*priv->tx_descs) * ZNPB_IDM_TX_QUEUES * ZNPB_IDM_TX_DEPTH);
	memset(priv->rx_normal_bp, 0, 0x4000U);
	memset(priv->rx_cons, 0, sizeof(priv->rx_cons));
	priv->rx_bp_prod = 0;

	/* Program IDM cold-boot watermarks & BP depths BEFORE ring base addresses (FG-024)! */
	/* FG-086: `SYS_SOFT_RESET BIT(31)` clears `IDM+0x0000` low `[2:0]` on ZX279133 too! */
	val = readl(idm + 0x0000U) | 0x00000007U;
	val = ((val | 0x000f3000U) & 0xf00fffffU) | 0x00f00000U;
	writel(val, idm + 0x0000U);
	writel(0x06060606U, idm + 0x0054U);
	writel(0x00060606U, idm + 0x0058U);
	writel(0x07070707U, idm + 0x005cU);
	writel(0x07070707U, idm + 0x0060U);
	if (!priv->is_zx279132)
		writel(7U, idm + 0x05c0U);
	writel(20U, idm + 0x0090U);
	writel(1U, idm + 0x0094U);
	writel(0x00000f49U, idm + 0x03fcU);
	writel(0x00000210U, idm + 0x0074U);
	for (i = 0x14U; i <= 0x34U; i += 4U)
		writel(0x00800080U, idm + i);
	writel(50000U, idm + 0x0038U);
	writel(128U, idm + 0x0010U);
	writel(0U, idm + 0x0124U);
	writel(0x00003d00U, idm + 0x010cU);
	writel(0x00003d00U, idm + 0x0110U);
	if (!priv->is_zx279132)
		writel(0x00003d00U, idm + 0x040cU);

	writel(lower_32_bits(priv->rx_normal_bp_dma), idm + 0x0104U);
	writel(lower_32_bits(priv->idm_phys + ZNPB_IDM_FREE_RING1), idm + 0x0108U);
	writel(lower_32_bits(priv->idm_phys + ZNPB_IDM_FREE_RING2), idm + 0x0118U);
	writel(lower_32_bits(priv->idm_phys + ZNPB_IDM_FREE_RING3), idm + 0x011cU);
	if (!priv->is_zx279132)
		writel(lower_32_bits(priv->idm_phys + ZNPB_IDM_FREE_RING4),
		       idm + 0x0408U);

	writel(0U, idm + 0x00c0U);
	writel((val & 0x8fffffffU) | (1U << 28), idm + 0x0000U);
	writel(ZNPB_IDM_RX_RING_SIZE - 1U, idm + 0x0070U);
	writel(lower_32_bits(priv->rx_descs_dma), idm + 0x0008U);
	writel(0U, idm + 0x000cU);
	writel(lower_32_bits(priv->tx_descs_dma), idm + 0x0004U);

	priv->tx_done_hw = readl(idm + znpb_idm_tx_done_reg(ZNPB_IDM_CPU_TX_QUEUE)) &
			   0xffffU;
	priv->tx_prod = priv->tx_done_hw & (ZNPB_IDM_TX_DEPTH - 1U);
	priv->tx_cons = priv->tx_prod;
	priv->tx_pending = 0;

	priv->q0_tx_done_hw =
		readl(idm + znpb_idm_tx_done_reg(ZNPB_IDM_OMCI_TX_QUEUE)) &
		0xffffU;
	priv->q0_tx_prod = priv->q0_tx_done_hw & (ZNPB_IDM_TX_DEPTH - 1U);
	priv->q0_tx_pending = 0;

	znpb_rx_dma_ht_build(priv);
	for (i = 0; i < ZNPB_IDM_RX_BUF_COUNT; ++i)
		znpb_idm_post_rx_buf(priv, i);
	dma_wmb();
	writel(ZNPB_IDM_RX_BUF_COUNT, idm + 0x0100U);

	priv->idm_int_mask = priv->is_zx279132 ? 0x03ffffffU : 0x07ffffffU;
	writel(0xf0ffU, idm + 0x0044U);
	writel(0x0f00U, idm + 0x0050U);
	if (!priv->is_zx279132)
		writel(0x000007c1U, idm + 0x006cU);
	priv->idm_int_mask &= ~0xffffU;
	writel(priv->idm_int_mask, idm + 0x0040U);
	return 0;
}

static int znpb_napi_poll(struct napi_struct *napi, int budget)
{
	struct znpb_priv *priv = container_of(napi, struct znpb_priv, napi);
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	int work = 0;
	unsigned int q;

	priv->rx_poll_calls++;

	for (q = 0; q < 16U && work < budget; ++q) {
		u16 q_work = 0;
		u16 bp_reposted = 0;

		while (work < budget) {
			struct znpb_idm_desc *desc =
				&priv->rx_descs[q * ZNPB_IDM_RX_RING_SIZE +
						priv->rx_cons[q]];
			u32 dma32 = le32_to_cpu(READ_ONCE(desc->address));
			struct nnp_idm_rx_info rx_info;
			u32 w1, m3;
			struct net_device *rx_dev;
			struct sk_buff *skb;
			int found;

			if (!dma32)
				break;
			priv->rx_cons[q] = (priv->rx_cons[q] + 1U) &
					   (ZNPB_IDM_RX_RING_SIZE - 1U);
			dma_rmb();
			w1 = le32_to_cpu(READ_ONCE(desc->length_flags));
			m3 = le32_to_cpu(READ_ONCE(desc->metadata[3]));
			priv->rx_last_dma = dma32;
			priv->rx_last_w1 = w1;
			priv->rx_last_m3 = m3;
			(void)nnp_idm_classify_rx_desc(
				w1, m3, priv->primary_hw_port,
				ZNPB_RX_BUF_BYTES, &rx_info);
			if (rx_info.is_wiretap_mirror)
				priv->rx_wiretap_frames++;

			found = znpb_rx_dma_ht_lookup(priv, dma32);
			if (likely(found >= 0))
				prefetch(priv->rx_pool[found].virt);
			/*
			 * FG-026 & FG-W3-031a: Sync full 64B cachelines (`sync_len64`),
			 * ALWAYS return cache ownership to device before reposting even
			 * on runt/oversized/OOM frames, and advance `IDM+0x0100` strictly
			 * by `bp_reposted`!
			 */
			if (found >= 0) {
				priv->rx_desc_hits++;
				priv->rx_pool[found].in_hw = false;

				/*
				 * FG-W3-060a / FG-W3-061: Intercept 48B ITU-T G.988 OMCI
				 * (`w1 & BIT(15)`) & EPON 0x8809 OAM BEFORE `<60B` Ethernet
				 * runt filtering so baseline 48B OMCI PDUs never drop!
				 */
				if (priv->has_pon_port &&
				    ((w1 & NNP_PON_IDM_RX_OMCI_FLAG) ||
				     priv->pon_is_epon)) {
					struct nnp_pon_rx_ctrl_info cinfo;
					u32 pre_sync = ALIGN(
						min_t(u32, (w1 & 0x3fffU) + 64U,
						      ZNPB_RX_BUF_BYTES), 64U);

					dma_sync_single_for_cpu(
						priv->dev,
						priv->rx_pool[found].dma,
						pre_sync, DMA_FROM_DEVICE);
					(void)nnp_pon_classify_rx_ctrl(
						w1, priv->rx_pool[found].virt,
						ZNPB_RX_BUF_BYTES,
						priv->pon_is_epon, &cinfo);
					if (cinfo.kind == NNP_PON_RX_CTRL_ITU_OMCI ||
					    cinfo.kind == NNP_PON_RX_CTRL_EPON_OAM) {
						znpb_pon_rx_ctrl_ingest(
							priv, &cinfo,
							(const u8 *)priv->rx_pool[found].virt +
							cinfo.payload_off, w1);
						goto repost_rx_buf;
					}
					if (cinfo.kind == NNP_PON_RX_CTRL_MALFORMED) {
						priv->rx_runt_drops++;
						goto repost_rx_buf;
					}
				}

				if (rx_info.valid_frame) {
					u16 len = rx_info.frame_len;

					dma_sync_single_for_cpu(
						priv->dev,
						priv->rx_pool[found].dma,
						rx_info.sync_len64,
						DMA_FROM_DEVICE);
					{
						u8 raw_port = (u8)((w1 >> 16) & 0x3fU);
						u8 eff_port = rx_info.src_hw_port;

						if (priv->has_pon_port &&
						    priv->pon_hw_port == 0U &&
						    raw_port == 0U &&
						    !(rx_info.is_wiretap_mirror &&
						      (m3 & 0x3fU) != 0U))
							eff_port = 0U;
						rx_dev = znpb_ndev_for_hw_port(
							priv, eff_port);
					}
					skb = napi_alloc_skb(napi, len + NET_IP_ALIGN);
					if (skb) {
						skb_reserve(skb, NET_IP_ALIGN);
						skb_put_data(skb,
							     priv->rx_pool[found].virt,
							     len);
						if (unlikely(rx_dev == READ_ONCE(priv->pon_ndev))) {
							if (priv->pon_has_vlan_rewrite &&
							    znpb_pon_rx_vlan_fixup(priv, skb)) {
								dev_kfree_skb_any(skb);
								goto repost_rx_buf;
							}
							if (znpb_pon_should_drop_bcast_echo(priv, skb)) {
								dev_kfree_skb_any(skb);
								goto repost_rx_buf;
							}
						}
						if (rx_info.is_fakeip_tun) {
							priv->rx_fakeip_frames++;
							skb->mark = rx_info.skb_mark;
						} else if (rx_info.is_acl_audit) {
							priv->rx_acl_audit_frames++;
							skb->mark = rx_info.skb_mark;
						} else if (rx_info.is_woe_ba_warmup) {
							priv->rx_woe_warmup_frames++;
							skb->mark = rx_info.skb_mark;
						}
						if (unlikely(rx_info.is_wiretap_mirror)) {
							struct net_device *tap =
								READ_ONCE(priv->tap_ndev);

							if (tap && (tap->flags & IFF_UP)) {
								struct sk_buff *tskb =
									skb_clone(skb, GFP_ATOMIC);

								if (tskb) {
									if (tap->tstats)
										dev_sw_netstats_rx_add(
											tap, tskb->len);
									tskb->protocol =
										eth_type_trans(tskb, tap);
									tskb->pkt_type =
										PACKET_OTHERHOST;
									netif_receive_skb(tskb);
								}
							}
						}
						if ((rx_dev->features & NETIF_F_RXCSUM) &&
						    !(w1 & BIT(15)) &&
						    nnp_idm_check_rx_l4_csum(skb->data, skb->len)) {
							skb->ip_summed = CHECKSUM_UNNECESSARY;
							priv->rx_hw_csum_ok++;
						}
						skb->protocol =
							eth_type_trans(skb, rx_dev);
						if (rx_dev->tstats)
							dev_sw_netstats_rx_add(
								rx_dev, skb->len + ETH_HLEN);
						priv->rx_packets_ok++;
						napi_gro_receive(napi, skb);
					}
				} else {
					priv->rx_runt_drops++;
				}
repost_rx_buf:
				dma_sync_single_for_device(
					priv->dev, priv->rx_pool[found].dma,
					ZNPB_RX_BUF_BYTES, DMA_FROM_DEVICE);
				znpb_idm_post_rx_buf(priv, (unsigned int)found);
				bp_reposted++;
			} else {
				priv->rx_desc_misses++;
			}
			WRITE_ONCE(desc->address, 0);
			q_work++;
			work++;
		}
		if (q_work) {
			dma_wmb();
			writel((u32)q_work | (q << 12), idm + 0x0088U);
			if (bp_reposted)
				writel((u32)bp_reposted, idm + 0x0100U);
		}
	}

	if (READ_ONCE(priv->tx_pending)) {
		spin_lock_bh(&priv->tx_lock);
		znpb_tx_reclaim_locked(priv);
		spin_unlock_bh(&priv->tx_lock);
	}
	if (READ_ONCE(priv->q0_tx_pending)) {
		spin_lock_bh(&priv->q0_tx_lock);
		znpb_q0_reclaim_locked(priv);
		spin_unlock_bh(&priv->q0_tx_lock);
	}

	if (work < budget && napi_complete_done(napi, work)) {
		unsigned long flags;

		spin_lock_irqsave(&priv->irq_lock, flags);
		priv->idm_int_mask &= ~0xffffU;
		writel(priv->idm_int_mask, idm + 0x0040U);
		spin_unlock_irqrestore(&priv->irq_lock, flags);
	}
	return work;
}

static irqreturn_t znpb_rx_irq(int irq, void *data)
{
	struct znpb_priv *priv = data;
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	unsigned long flags;

	spin_lock_irqsave(&priv->irq_lock, flags);
	priv->idm_int_mask |= 0xffffU;
	writel(priv->idm_int_mask, idm + 0x0040U);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
	napi_schedule_irqoff(&priv->napi);
	return IRQ_HANDLED;
}

netdev_features_t znpb_features_check(struct sk_buff *skb,
				      struct net_device *dev,
				      netdev_features_t features)
{
	(void)dev;
	features &= ~(NETIF_F_GSO_MASK | NETIF_F_SG | NETIF_F_FRAGLIST);
	if (skb->encapsulation || skb_csum_is_sctp(skb))
		features &= ~NETIF_F_CSUM_MASK;
	return features;
}

static netdev_tx_t znpb_xmit_one_skb(struct sk_buff *skb,
				     struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;
	void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
	struct znpb_idm_desc *desc;
	dma_addr_t dma;
	u32 pon_meta4 = NNP_PON_TX_IDLE_META4;
	u16 prod;
	bool hw_csum = false;
	u8 csum_l3_off = 0U, csum_l4_off = 0U;

	if (unlikely(!priv->hw_ready)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	/* FG-002 hardware law: 1 BD = 1 contiguous physical frame! */
	if (skb_linearize(skb)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (unlikely(np->is_pon_port)) {
		if (priv->pon_is_epon && skb->len >= 18U &&
		    skb->data[12] == 0x88U && skb->data[13] == 0x09U &&
		    skb->data[14] == NNP_PON_SLOW_SUBTYPE_OAM) {
			if (!znpb_idm_q0_xmit_epon_oam(priv, skb->data,
						       (u16)skb->len, 0U) &&
			    ndev->tstats)
				dev_sw_netstats_tx_add(ndev, 1, skb->len);
			dev_consume_skb_any(skb);
			return NETDEV_TX_OK;
		}
		if (!znpb_pon_select_tx_meta4(priv, skb, &pon_meta4)) {
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
	}

	/*
	 * W3-G59 (`FG-132`): Decide `hw_csum` BEFORE `skb_put_padto(skb, ETH_ZLEN)`
	 * and BEFORE PON VLAN push! `is_pon_tx` forces software checksum first.
	 */
	if (skb->ip_summed == CHECKSUM_PARTIAL) {
		int net_off = skb_network_offset(skb);
		int tr_off = skb_transport_offset(skb);
		int cs_start = skb_checksum_start_offset(skb);

		if (!np->is_pon_port &&
		    net_off >= ETH_HLEN && net_off <= 63 &&
		    tr_off >= net_off + 20 && tr_off <= 63 &&
		    cs_start == tr_off) {
			struct nnp_idm_tx_csum_in cin;

			memset(&cin, 0, sizeof(cin));
			cin.frame_data = skb->data;
			cin.skb_len = skb->len;
			cin.eth_proto_host = ntohs(skb_protocol(skb, true));
			cin.l3_off = (u16)net_off;
			cin.l4_off = (u16)tr_off;
			cin.csum_start = (u16)cs_start;
			cin.csum_offset = skb->csum_offset;
			cin.is_zx279132 = priv->is_zx279132 ? 1U : 0U;
			cin.is_pon_tx = np->is_pon_port ? 1U : 0U;
			cin.has_encapsulation = skb->encapsulation ? 1U : 0U;
			cin.is_sctp_csum = skb_csum_is_sctp(skb) ? 1U : 0U;
			if (nnp_idm_check_tx_hw_csum(&cin)) {
				hw_csum = true;
				csum_l3_off = (u8)net_off;
				csum_l4_off = (u8)tr_off;
			}
		}
		if (hw_csum) {
			priv->tx_hw_csum_ok++;
		} else {
			if (skb_checksum_help(skb)) {
				dev_kfree_skb_any(skb);
				return NETDEV_TX_OK;
			}
			priv->tx_sw_csum_fallback++;
		}
	}

	if (unlikely(np->is_pon_port)) {
		if (priv->pon_has_vlan_rewrite &&
		    znpb_pon_tx_vlan_fixup(priv, &skb)) {
			if (skb)
				dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
		znpb_pon_record_bcast_tx(priv, skb);
	}

	if (skb->len < ETH_ZLEN) {
		if (skb_put_padto(skb, ETH_ZLEN))
			return NETDEV_TX_OK;
	}
	dma = dma_map_single(priv->dev, skb->data, skb->len, DMA_TO_DEVICE);
	if (dma_mapping_error(priv->dev, dma)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	spin_lock_bh(&priv->tx_lock);
	if (priv->tx_pending >= 16U)
		znpb_tx_reclaim_locked(priv);
	if (priv->tx_pending >= ZNPB_IDM_TX_DEPTH - 1U) {
		znpb_tx_reclaim_locked(priv);
		if (priv->tx_pending >= ZNPB_IDM_TX_DEPTH - 1U) {
			spin_unlock_bh(&priv->tx_lock);
			dma_unmap_single(priv->dev, dma, skb->len, DMA_TO_DEVICE);
			return NETDEV_TX_BUSY;
		}
	}

	{
		u32 addr0_le = 0U;
		u32 body_le[7];
		int st_err;

		if (unlikely(np->is_pon_port))
			st_err = nnp_pon_stage_data_tx_desc(
				(u64)dma, (u16)skb->len, np->hw_port,
				pon_meta4, &addr0_le, body_le);
		else
			st_err = nnp_idm_stage_tx_desc_csum(
				(u64)dma, (u16)skb->len, np->hw_port,
				false, 0x08000000U, hw_csum,
				csum_l3_off, csum_l4_off,
				&addr0_le, body_le);
		if (unlikely(st_err != 0)) {
			spin_unlock_bh(&priv->tx_lock);
			dma_unmap_single(priv->dev, dma, skb->len, DMA_TO_DEVICE);
			dev_kfree_skb_any(skb);
			return NETDEV_TX_OK;
		}
		if (unlikely(np->is_pon_port))
			priv->tx_pon_data_frames++;
		prod = priv->tx_prod;
		desc = &priv->tx_descs[ZNPB_IDM_CPU_TX_QUEUE * ZNPB_IDM_TX_DEPTH + prod];
		/* FG-W3-031b: Stage words 1..7 while ownership `address` is 0! */
		WRITE_ONCE(desc->address, 0);
		WRITE_ONCE(desc->length_flags, (__force __le32)body_le[0]);
		memcpy(desc->metadata, &body_le[1], sizeof(desc->metadata));
		dma_wmb();
		WRITE_ONCE(desc->address, (__force __le32)addr0_le);
	}

	priv->tx_slots[prod].skb = skb;
	priv->tx_slots[prod].dma = dma;
	priv->tx_slots[prod].len = skb->len;
	priv->tx_prod = (prod + 1U) & (ZNPB_IDM_TX_DEPTH - 1U);
	priv->tx_pending++;
	priv->tx_xmit_calls++;
	priv->tx_packets_ok++;

	if (ndev->tstats)
		dev_sw_netstats_tx_add(ndev, 1, skb->len);
	dma_wmb();
	writel(1U << 17, idm + znpb_idm_tx_doorbell_reg(ZNPB_IDM_CPU_TX_QUEUE));
	spin_unlock_bh(&priv->tx_lock);
	return NETDEV_TX_OK;
}

netdev_tx_t znpb_netdev_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;
	struct sk_buff *segs, *curr, *next;
	netdev_features_t feats;

	if (likely(!skb_is_gso(skb)))
		return znpb_xmit_one_skb(skb, ndev);

	feats = netif_skb_features(skb) &
		~(NETIF_F_GSO_MASK | NETIF_F_SG | NETIF_F_FRAGLIST);
	segs = skb_gso_segment(skb, feats);
	if (IS_ERR_OR_NULL(segs)) {
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	dev_consume_skb_any(skb);
	priv->tx_gso_sw_segmented++;

	skb_list_walk_safe(segs, curr, next) {
		skb_mark_not_on_list(curr);
		if (znpb_xmit_one_skb(curr, ndev) == NETDEV_TX_BUSY) {
			dev_kfree_skb_any(curr);
			while (next) {
				curr = next;
				next = next->next;
				skb_mark_not_on_list(curr);
				dev_kfree_skb_any(curr);
			}
			break;
		}
	}
	return NETDEV_TX_OK;
}

static void znpb_ge_adjust_link(struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct phy_device *phydev = ndev->phydev;

	if (!phydev)
		return;
	if (phydev->link) {
		znpb_smac_link_up(np->core, np->mac_idx, phydev->speed,
				  phydev->duplex);
		netif_carrier_on(ndev);
	} else {
		netif_carrier_off(ndev);
		znpb_smac_link_down(np->core, np->mac_idx);
		znpb_flow_offload_flush_port(np->core, np->hw_port);
	}
}

static bool znpb_is_internal_ge_phy(const struct phy_device *phydev)
{
	u32 oui;

	if (!phydev || phydev->is_c45)
		return false;
	oui = phydev->phy_id & 0xfffffc00U;
	return oui != 0x001cc800U && oui != 0x4f51e800U &&
	       oui != 0x67c9dc00U && oui != 0x01410c00U && oui != 0x03a2a400U;
}

static int znpb_netdev_open(struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	u32 i;
	int ret;

	if (!np->is_primary_xmac) {
		for (i = 0; i < np->core->ge_port_count; ++i) {
			struct znpb_ge_subport *gp = &np->core->ge_ports[i];

			if (gp->ndev == ndev && gp->phy_np && !ndev->phydev) {
				struct phy_device *p = of_phy_find_device(gp->phy_np);

				if (!p)
					return -EPROBE_DEFER;
				if (phy_connect_direct(ndev, p, znpb_ge_adjust_link,
						       gp->phy_mode)) {
					put_device(&p->mdio.dev);
					return -ENODEV;
				}
				put_device(&p->mdio.dev);
				gp->phydev = p;
				if (znpb_is_internal_ge_phy(p)) {
					phy_write(p, 0x17, 0x2448);
					phy_write(p, 0x15, 0x0000);
				}
			}
		}
		if (ndev->phydev)
			phy_start(ndev->phydev);
	} else {
		ret = znpb_xmac_open(np->core, ndev);
		if (ret)
			return ret;
	}
	netif_start_queue(ndev);
	return 0;
}

static int znpb_netdev_stop(struct net_device *ndev)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);

	netif_stop_queue(ndev);
	if (np->is_primary_xmac) {
		znpb_xmac_stop(np->core);
	} else if (ndev->phydev) {
		phy_stop(ndev->phydev);
		phy_disconnect(ndev->phydev);
	}
	netif_carrier_off(ndev);
	znpb_flow_offload_flush_port(np->core, np->hw_port);
	return 0;
}

static const struct net_device_ops znpb_netdev_ops = {
	.ndo_open = znpb_netdev_open,
	.ndo_stop = znpb_netdev_stop,
	.ndo_start_xmit = znpb_netdev_xmit,
	.ndo_features_check = znpb_features_check,
	.ndo_get_stats64 = dev_get_tstats64,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_setup_tc = znpb_ndo_setup_tc,
};

static void znpb_setup_netdev_offload_features(const struct znpb_priv *priv,
					       struct net_device *ndev,
					       bool is_pon)
{
	netdev_features_t csum_feats = NETIF_F_RXCSUM;

	/*
	 * FG-132b Live Silicon Guard (SG350H): nnp.bin `cpu_tx_pc` + current
	 * `SPA[15]` attr config does not execute hardware L4 TX checksum on
	 * CPU-originated TCP frames (drops TCP SYN-ACK on peer NIC). Keep
	 * `NETIF_F_IP_CSUM` disabled by default until `cpu_tx_pc`/`SPA[15]`
	 * hardware TX CSUM is verified on real silicon.
	 */
	(void)priv;
	(void)is_pon;
	ndev->hw_features |= csum_feats | NETIF_F_HW_TC;
	ndev->features |= csum_feats | NETIF_F_HW_TC;
	ndev->vlan_features |= csum_feats;
}


static int znpb_tap_open(struct net_device *ndev)
{
	netif_carrier_on(ndev);
	netif_start_queue(ndev);
	return 0;
}

static int znpb_tap_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	netif_carrier_off(ndev);
	return 0;
}

static netdev_tx_t znpb_tap_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	/* Passive capture sink (`FG-130` / `M7`): never inject back into hardware! */
	ndev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops znpb_tap_netdev_ops = {
	.ndo_open = znpb_tap_open,
	.ndo_stop = znpb_tap_stop,
	.ndo_start_xmit = znpb_tap_xmit,
	.ndo_get_stats64 = dev_get_tstats64,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static int znpb_register_tap_netdev(struct znpb_priv *priv)
{
	struct net_device *tap;
	int ret;

	tap = alloc_etherdev(0);
	if (!tap)
		return -ENOMEM;
	SET_NETDEV_DEV(tap, priv->dev);
	strscpy(tap->name, "nnp-tap0", IFNAMSIZ);
	tap->tstats = devm_netdev_alloc_pcpu_stats(priv->dev,
						   struct pcpu_sw_netstats);
	if (!tap->tstats) {
		free_netdev(tap);
		return -ENOMEM;
	}
	eth_hw_addr_random(tap);
	tap->flags |= IFF_NOARP;
	tap->netdev_ops = &znpb_tap_netdev_ops;
	ret = register_netdev(tap);
	if (ret) {
		free_netdev(tap);
		return ret;
	}
	netif_carrier_off(tap);
	WRITE_ONCE(priv->tap_ndev, tap);
	return 0;
}

/* Bind SG350H child `ge-ports` (`lan2..lan4` -> `SMAC1..3`, `hw_port=2..4`) with zero DT changes! */
static int znpb_register_sg350h_ge_ports(struct znpb_priv *priv)
{
	struct device_node *ge_np, *port_np;

	ge_np = of_get_child_by_name(priv->dev->of_node, "ge-ports");
	if (!ge_np || !of_device_is_available(ge_np)) {
		of_node_put(ge_np);
		return 0;
	}

	for_each_available_child_of_node(ge_np, port_np) {
		struct znpb_ge_subport *gp;
		struct znpb_netdev_priv *np;
		struct net_device *ndev;
		const char *label = NULL;
		u32 reg = 0;
		u8 mac_idx, hw_port;

		if (!of_node_name_eq(port_np, "port") ||
		    priv->ge_port_count >= ZNPB_MAX_GE_PORTS)
			continue;
		if (of_property_read_u32(port_np, "reg", &reg) || reg < 1U || reg > 3U)
			continue;

		mac_idx = (u8)reg;
		hw_port = (u8)(reg + 1U); /* reg 1->hw 2 (lan2), 2->hw 3 (lan3), 3->hw 4 (lan4) */

		ndev = alloc_etherdev(sizeof(*np));
		if (!ndev) {
			of_node_put(port_np);
			of_node_put(ge_np);
			return -ENOMEM;
		}
		SET_NETDEV_DEV(ndev, priv->dev);
		if (!of_property_read_string(port_np, "label", &label) &&
		    label && label[0] && dev_valid_name(label))
			strscpy(ndev->name, label, IFNAMSIZ);
		ndev->tstats = devm_netdev_alloc_pcpu_stats(priv->dev,
							    struct pcpu_sw_netstats);
		if (!ndev->tstats) {
			free_netdev(ndev);
			of_node_put(port_np);
			of_node_put(ge_np);
			return -ENOMEM;
		}
		eth_hw_addr_random(ndev);
		ndev->netdev_ops = &znpb_netdev_ops;
		ndev->ethtool_ops = &znpb_ethtool_ops;
		znpb_setup_netdev_offload_features(priv, ndev, false);
		np = netdev_priv(ndev);
		np->core = priv;
		np->hw_port = hw_port;
		np->mac_idx = mac_idx;
		np->is_primary_xmac = false;

		gp = &priv->ge_ports[priv->ge_port_count];
		gp->priv = priv;
		gp->ndev = ndev;
		gp->hw_port = hw_port;
		gp->mac_idx = mac_idx;
		if (of_get_phy_mode(port_np, &gp->phy_mode))
			gp->phy_mode = PHY_INTERFACE_MODE_GMII;
		gp->phy_np = of_parse_phandle(port_np, "phy-handle", 0);

		if (register_netdev(ndev)) {
			dev_err(priv->dev, "failed to register GE netdev '%s'\n",
				ndev->name);
			of_node_put(gp->phy_np);
			gp->phy_np = NULL;
			free_netdev(ndev);
			gp->ndev = NULL;
			continue;
		}
		gp->active = true;
		priv->ge_port_count++;
	}
	of_node_put(ge_np);
	return 0;
}

static void znpb_unregister_ge_ports(struct znpb_priv *priv)
{
	u32 i;

	for (i = priv->ge_port_count; i > 0U; --i) {
		struct znpb_ge_subport *gp = &priv->ge_ports[i - 1U];

		if (gp->active && gp->ndev) {
			unregister_netdev(gp->ndev);
			free_netdev(gp->ndev);
			gp->ndev = NULL;
			gp->active = false;
		}
		of_node_put(gp->phy_np);
		gp->phy_np = NULL;
	}
	priv->ge_port_count = 0;
}

static int znpb_map_rmem(struct device *dev, int idx, phys_addr_t min_sz,
			 phys_addr_t *base_out, phys_addr_t *sz_out,
			 void __iomem **mem_out)
{
	struct device_node *np = of_parse_phandle(dev->of_node, "memory-region", idx);
	struct reserved_mem *rm;

	if (!np)
		return -EINVAL;
	rm = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rm || rm->size < min_sz || upper_32_bits(rm->base + rm->size - 1U))
		return -ERANGE;
	*base_out = rm->base;
	*sz_out = rm->size;
	*mem_out = devm_ioremap_wc(dev, rm->base, rm->size);
	return *mem_out ? 0 : -ENOMEM;
}

static int znpb_oc_notify(struct notifier_block *nb, unsigned long action,
			  void *data)
{
	struct znpb_priv *priv = container_of(nb, struct znpb_priv, oc_nb);

	(void)action;
	(void)data;
	znpb_oc_recalibrate(priv);
	return NOTIFY_OK;
}

static int znpb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *child_np;
	struct net_device *ndev;
	struct znpb_netdev_priv *np;
	struct znpb_priv *priv;
	const struct firmware *fw = NULL;
	const char *eff_fw;
	const char *label = NULL;
	u32 prop_hw_port = 5U, prop_xmac = 0U;
	u32 i;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;
	priv->is_zx279132 = of_device_is_compatible(dev->of_node,
						    "zte,zx279132-nppt");
	(void)of_property_read_u32(dev->of_node, "zte,primary-xmac",
				   &prop_xmac);
	priv->primary_xmac_idx = (prop_xmac <= 1U) ? prop_xmac : 0U;
	(void)of_property_read_u32(dev->of_node, "zte,primary-hw-port",
				   &prop_hw_port);
	priv->primary_hw_port = (prop_hw_port >= 1U && prop_hw_port <= 6U) ?
				(u8)prop_hw_port : ZNPB_DEFAULT_PRIMARY_HW_PORT;

	/* FG-061: Detect SG350H multi-port & PON topology directly from DT */
	priv->multi_port_mode = of_property_read_bool(dev->of_node,
						      "zte,direct-multi-port");
	child_np = of_get_child_by_name(dev->of_node, "ge-ports");
	if (child_np && of_device_is_available(child_np))
		priv->multi_port_mode = true;
	of_node_put(child_np);

	child_np = of_get_child_by_name(dev->of_node, "pon");
	if (child_np && of_device_is_available(child_np))
		priv->has_pon_port = true;
	of_node_put(child_np);

	priv->mc_mode = mc_mode;
	priv->slota_mode = slota_mode;
	eff_fw = (fw_name && fw_name[0]) ? fw_name :
		 (slota_mode ? (priv->is_zx279132 ? "zte/slota/zx279132/nnp.bin" :
						    "zte/slota/zx279133/nnp.bin") :
		  (mc_mode ? (priv->is_zx279132 ? "zte/mc/zx279132/nnp.bin" :
						  "zte/mc/zx279133/nnp.bin") :
			     (priv->is_zx279132 ? "zte/zx279132/nnp.bin" :
						  "zte/zx279133/nnp.bin")));
	ret = nnp_validate_fw_relpath(eff_fw, true);
	if (ret)
		return dev_err_probe(dev, ret, "invalid NNP base fw_name '%s'\n", eff_fw);
	(void)nnp_pon_resolve_hw_port(priv->primary_hw_port,
				      &priv->pon_hw_port);
	(void)nnp_runtime_init(&priv->nnp_rt,
			       priv->is_zx279132 ? PPU_CHIP_ZX279132 : PPU_CHIP_ZX279133);
	priv->nnp_rt.reserved_top_slots =
		priv->has_pon_port ? NNP_PON_RESERVED_TOP_SLOTS : 0U;

	mutex_init(&priv->xmac_lock);
	mutex_init(&priv->datapath_lock);
	mutex_init(&priv->np_ind_lock);
	spin_lock_init(&priv->gate_lock);
	spin_lock_init(&priv->tx_lock);
	spin_lock_init(&priv->q0_tx_lock);
	spin_lock_init(&priv->irq_lock);

	for (i = 0; i < ZNPB_NUM_CLOCKS; ++i)
		priv->clocks[i].id = znpb_clock_names[i];
	ret = devm_clk_bulk_get(dev, ZNPB_NUM_CLOCKS, priv->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get NPPT clocks\n");
	for (i = 0; i < ZNPB_NUM_CLOCKS; ++i)
		priv->clk_was_enabled[i] = __clk_is_enabled(priv->clocks[i].clk);
	ret = clk_bulk_prepare_enable(ZNPB_NUM_CLOCKS, priv->clocks);
	if (ret)
		return ret;

	priv->nppt_base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->nppt_base)) {
		ret = PTR_ERR(priv->nppt_base);
		goto err_clk;
	}
	priv->pps_base = devm_platform_ioremap_resource_byname(pdev, "pps");
	if (IS_ERR(priv->pps_base)) {
		ret = PTR_ERR(priv->pps_base);
		goto err_clk;
	}

	ret = znpb_map_rmem(dev, 0, ZNPB_BMU_MIN_MEM_SIZE, &priv->bmu_phys,
			    &priv->bmu_size, &priv->bmu_mem);
	if (ret)
		goto err_clk;
	priv->bmu_normal_count = (priv->bmu_size >= ZNPB_BMU_ONU_MEM_SIZE) ?
				 ZNPB_BMU_ONU_NORMAL_COUNT : ZNPB_BMU_NORMAL_COUNT;

	ret = znpb_map_rmem(dev, 1, ZNPB_SE_HASH_REQ_SIZE, &priv->se_hash_phys,
			    &priv->se_hash_size, &priv->se_hash_mem);
	if (ret)
		goto err_clk;
	ret = znpb_map_rmem(dev, 2, ZNPB_IDM_REQ_SIZE, &priv->idm_phys,
			    &priv->idm_size, &priv->idm_mem);
	if (ret)
		goto err_clk;
	/* FG-106: SE-DDR is permanently banned in NNP; rmem[3] unused */

	priv->pon_route = syscon_regmap_lookup_by_phandle(dev->of_node,
							  "zte,pon-route");
	if (IS_ERR(priv->pon_route))
		priv->pon_route = NULL;
	priv->idm_cci = syscon_regmap_lookup_by_phandle(dev->of_node,
							"zte,idm-cci");
	if (IS_ERR(priv->idm_cci))
		priv->idm_cci = NULL;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_clk;

	priv->rx_descs = dmam_alloc_coherent(
		dev, sizeof(*priv->rx_descs) * ZNPB_IDM_RX_QUEUES * ZNPB_IDM_RX_RING_SIZE,
		&priv->rx_descs_dma, GFP_KERNEL);
	priv->rx_normal_bp = dmam_alloc_coherent(
		dev, 0x4000U, &priv->rx_normal_bp_dma, GFP_KERNEL);
	priv->tx_descs = dmam_alloc_coherent(
		dev, sizeof(*priv->tx_descs) * ZNPB_IDM_TX_QUEUES * ZNPB_IDM_TX_DEPTH,
		&priv->tx_descs_dma, GFP_KERNEL);
	if (priv->has_pon_port) {
		priv->q0_tx_buf = dmam_alloc_coherent(
			dev, ZNPB_IDM_Q0_SLOTS * ZNPB_IDM_Q0_SLOT_BYTES,
			&priv->q0_tx_dma, GFP_KERNEL);
	}
	if (!priv->rx_descs || !priv->rx_normal_bp || !priv->tx_descs ||
	    (priv->has_pon_port && !priv->q0_tx_buf)) {
		ret = -ENOMEM;
		goto err_clk;
	}

	for (i = 0; i < ZNPB_IDM_RX_BUF_COUNT; ++i) {
		priv->rx_pool[i].virt = kmalloc(ZNPB_RX_BUF_BYTES, GFP_KERNEL);
		if (!priv->rx_pool[i].virt) {
			ret = -ENOMEM;
			goto err_rx_pool;
		}
		priv->rx_pool[i].dma = dma_map_single(dev, priv->rx_pool[i].virt,
						      ZNPB_RX_BUF_BYTES,
						      DMA_FROM_DEVICE);
		if (dma_mapping_error(dev, priv->rx_pool[i].dma) ||
		    nnp_idm_validate_rx_dma_buf((u64)priv->rx_pool[i].dma,
						ZNPB_RX_BUF_BYTES) != 0) {
			if (!dma_mapping_error(dev, priv->rx_pool[i].dma))
				dma_unmap_single(dev, priv->rx_pool[i].dma,
						 ZNPB_RX_BUF_BYTES,
						 DMA_FROM_DEVICE);
			kfree(priv->rx_pool[i].virt);
			priv->rx_pool[i].virt = NULL;
			ret = -ENOMEM;
			goto err_rx_pool;
		}
	}

	/* Load & pre-flight validate self-describing `[prefix-]nnp.bin` Base Image! */
	ret = request_firmware(&fw, eff_fw, dev);
	if (ret) {
		dev_err(dev, "failed to load NNP base image '%s': %d\n", eff_fw, ret);
		goto err_rx_pool;
	}
	ret = znpb_hw_bringup_nnp_base(priv, fw->data, fw->size);
	release_firmware(fw);
	if (ret) {
		dev_err(dev, "NNP base bare-metal bringup ('%s') failed: %d\n",
			eff_fw, ret);
		goto err_rx_pool;
	}

	ndev = alloc_etherdev(sizeof(*np));
	if (!ndev) {
		ret = -ENOMEM;
		goto err_quiesce;
	}
	SET_NETDEV_DEV(ndev, dev);
	if (!of_property_read_string(dev->of_node, "label", &label) &&
	    label && label[0] && dev_valid_name(label))
		strscpy(ndev->name, label, IFNAMSIZ);
	(void)of_property_read_u32(dev->of_node, "zte,primary-hw-port",
				   &prop_hw_port);
	ndev->tstats = devm_netdev_alloc_pcpu_stats(dev, struct pcpu_sw_netstats);
	if (!ndev->tstats) {
		ret = -ENOMEM;
		goto err_free_ndev;
	}
	if (of_get_ethdev_address(dev->of_node, ndev))
		eth_hw_addr_random(ndev);
	ndev->netdev_ops = &znpb_netdev_ops;
	ndev->ethtool_ops = &znpb_ethtool_ops;
	znpb_setup_netdev_offload_features(priv, ndev, false);
	np = netdev_priv(ndev);
	np->core = priv;
	np->hw_port = (u8)prop_hw_port;
	np->mac_idx = (u8)priv->primary_xmac_idx;
	np->is_primary_xmac = true;
	priv->primary_ndev = ndev;

	/* FG-062: Initialize STAR SG350H `lan1` 2.5G XMAC0/XPCS0/Uni-SerDes phylink */
	ret = znpb_xmac_probe_init(priv, ndev);
	if (ret) {
		dev_err(dev, "znpb_xmac_probe_init failed: %d\n", ret);
		goto err_free_ndev;
	}

	netif_napi_add_weight(ndev, &priv->napi, znpb_napi_poll, 128);
	napi_enable(&priv->napi);

	ret = znpb_idm_rings_prepare(priv);
	if (ret) {
		dev_err(dev, "znpb_idm_rings_prepare failed: %d\n", ret);
		goto err_napi;
	}

	priv->rx_irq = platform_get_irq_byname(pdev, "rx");
	priv->local_irq = platform_get_irq_byname(pdev, "local-test");
	if (priv->rx_irq > 0) {
		ret = request_irq(priv->rx_irq, znpb_rx_irq, 0,
				  "zte-npu-native-rx", priv);
		if (ret) {
			dev_err(dev, "request_irq(rx=%d) failed: %d\n",
				priv->rx_irq, ret);
			priv->rx_irq = -1;
			goto err_napi;
		}
		if (num_online_cpus() > 1)
			irq_set_affinity_hint(priv->rx_irq, cpumask_of(1));
	}
	if (priv->local_irq > 0) {
		ret = request_irq(priv->local_irq, znpb_rx_irq, 0,
				  "zte-npu-native-local", priv);
		if (ret) {
			dev_err(dev, "request_irq(local=%d) failed: %d\n",
				priv->local_irq, ret);
			priv->local_irq = -1;
			goto err_rx_irq;
		}
	}

	/*
	 * FG-092: Initialize `ft_state` BEFORE `register_netdev()` so
	 * `NETDEV_REGISTER` -> `nf_tables_flowtable_event(TC_SETUP_FT)` sees a
	 * valid `block_cb_list` on `lan1..lan4`!
	 */
	ret = znpb_flow_offload_init(priv, hw_flow_offload);
	if (ret) {
		dev_err(dev, "znpb_flow_offload_init failed: %d\n", ret);
		goto err_local_irq;
	}

	ret = register_netdev(ndev);
	if (ret) {
		dev_err(dev, "register_netdev('%s') failed: %d\n",
			ndev->name, ret);
		goto err_local_irq;
	}

	ret = znpb_register_sg350h_ge_ports(priv);
	if (ret) {
		dev_err(dev, "znpb_register_sg350h_ge_ports failed: %d\n", ret);
		goto err_unreg_primary;
	}

	platform_set_drvdata(pdev, priv);
	ret = znpb_pon_populate_child(priv);
	if (ret) {
		dev_err(dev, "znpb_pon_populate_child failed: %d\n", ret);
		goto err_unreg_primary;
	}
	ret = znpb_register_tap_netdev(priv);
	if (ret)
		dev_warn(dev, "nnp-tap0 mirror netdev skipped: %d\n", ret);
	znpb_debugfs_init(priv);
	priv->oc_nb.notifier_call = znpb_oc_notify;
	if (!zx279133_p1376_notifier_register(&priv->oc_nb))
		priv->oc_nb_registered = true;

	dev_info(dev,
		 "nnp: ready fw=%s crc32=0x%08x pool=[%u..%u) sdts=%u ge=%u pon=%u\n",
		 eff_fw, priv->fw_crc32, priv->fw_first_pc,
		 priv->nnp_rt.base_hdr.offload_pool_end -
		 priv->nnp_rt.reserved_top_slots,
		 priv->custom_sdt_count,
		 priv->ge_port_count, priv->pon_ndev ? 1U : 0U);
	return 0;

err_unreg_primary:
	znpb_unregister_ge_ports(priv);
	unregister_netdev(ndev);
err_local_irq:
	if (priv->local_irq > 0)
		free_irq(priv->local_irq, priv);
err_rx_irq:
	if (priv->rx_irq > 0) {
		irq_set_affinity_hint(priv->rx_irq, NULL);
		free_irq(priv->rx_irq, priv);
	}
err_napi:
	writel(0x07ffffffU, priv->nppt_base + ZNPB_IDM_BASE + 0x0040U);
	napi_disable(&priv->napi);
	netif_napi_del(&priv->napi);
	znpb_xmac_remove_cleanup(priv);
err_free_ndev:
	free_netdev(ndev);
	priv->primary_ndev = NULL;
err_quiesce:
	znpb_hw_quiesce(priv);
err_rx_pool:
	for (i = 0; i < ZNPB_IDM_RX_BUF_COUNT; ++i) {
		if (priv->rx_pool[i].virt) {
			dma_unmap_single(dev, priv->rx_pool[i].dma,
					 ZNPB_RX_BUF_BYTES, DMA_FROM_DEVICE);
			kfree(priv->rx_pool[i].virt);
		}
	}
err_clk:
	znpb_clocks_put_safe(priv);
	return ret;
}

/*
 * FG-027 / FG-062 / FG-082 Safe Reverse-Activation Teardown:
 *   1. Remove debugfs control files
 *   2. Unregister `lan2..lan4` + `lan1` netdevs FIRST (halting `ndo_start_xmit` & `phylink`)
 *   3. Mask IDM IRQs + `free_irq` (synchronizing in-flight handlers) BEFORE NAPI teardown
 *   4. `napi_disable` + `netif_napi_del`
 *   5. `znpb_hw_quiesce` (halts XMAC0/1, SMAC0..3, ROUTE_CTRL, SPA, IDM RX/TX DMA,
 *      PPU IRAM, and BMU) BEFORE unmapping/freeing TX/RX DMA buffers!
 *   6. `znpb_xmac_remove_cleanup`, reclaim TX/RX DMA buffers, and balance clocks
 *      via `znpb_clocks_put_safe` without dropping NPPT clock `enable_count` to 0!
 */
static void znpb_remove(struct platform_device *pdev)
{
	struct znpb_priv *priv = platform_get_drvdata(pdev);
	struct net_device *tap;
	u32 i;

	if (!priv)
		return;

	if (priv->oc_nb_registered) {
		zx279133_p1376_notifier_unregister(&priv->oc_nb);
		priv->oc_nb_registered = false;
	}
	tap = READ_ONCE(priv->tap_ndev);
	WRITE_ONCE(priv->tap_ndev, NULL);
	znpb_debugfs_remove(priv);
	if (tap)
		unregister_netdev(tap);
	znpb_pon_depopulate_child(priv);
	znpb_unregister_ge_ports(priv);
	if (priv->primary_ndev)
		unregister_netdev(priv->primary_ndev);

	writel(0x07ffffffU, priv->nppt_base + ZNPB_IDM_BASE + 0x0040U);
	if (priv->local_irq > 0)
		free_irq(priv->local_irq, priv);
	if (priv->rx_irq > 0) {
		irq_set_affinity_hint(priv->rx_irq, NULL);
		free_irq(priv->rx_irq, priv);
	}

	napi_disable(&priv->napi);
	netif_napi_del(&priv->napi);

	znpb_hw_quiesce(priv);
	znpb_xmac_remove_cleanup(priv);
	if (tap)
		free_netdev(tap);
	if (priv->primary_ndev) {
		free_netdev(priv->primary_ndev);
		priv->primary_ndev = NULL;
	}

	spin_lock_bh(&priv->tx_lock);
	for (i = 0; i < ZNPB_IDM_TX_DEPTH; ++i) {
		if (priv->tx_slots[i].skb) {
			dma_unmap_single(priv->dev, priv->tx_slots[i].dma,
					 priv->tx_slots[i].len, DMA_TO_DEVICE);
			dev_kfree_skb_any(priv->tx_slots[i].skb);
			priv->tx_slots[i].skb = NULL;
		}
	}
	spin_unlock_bh(&priv->tx_lock);

	for (i = 0; i < ZNPB_IDM_RX_BUF_COUNT; ++i) {
		if (priv->rx_pool[i].virt) {
			dma_unmap_single(priv->dev, priv->rx_pool[i].dma,
					 ZNPB_RX_BUF_BYTES, DMA_FROM_DEVICE);
			kfree(priv->rx_pool[i].virt);
			priv->rx_pool[i].virt = NULL;
		}
	}

	znpb_clocks_put_safe(priv);
}

static void znpb_shutdown(struct platform_device *pdev)
{
	struct znpb_priv *priv = platform_get_drvdata(pdev);

	if (priv)
		znpb_hw_quiesce(priv);
}

static const struct of_device_id znpb_of_match[] = {
	{ .compatible = "zte,zx279133-nppt" },
	{ .compatible = "zte,zx279132-nppt" },
	{ }
};
MODULE_DEVICE_TABLE(of, znpb_of_match);

static struct platform_driver znpb_platform_driver = {
	.probe = znpb_probe,
	.remove = znpb_remove,
	.shutdown = znpb_shutdown,
	.driver = {
		.name = "zte-npu-native",
		.of_match_table = znpb_of_match,
	},
};

/* Strict mutual exclusion with `npu.ko` & `npu-pon.ko` on `&nppt` and `&pon_port`! */
static int __init znpb_module_init(void)
{
	const char * const compats[] = {
		"zte,zx279133-nppt", "zte,zx279132-nppt",
		"zte,zx279133-pon", "zte,zx279132-pon"
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(compats); ++i) {
		struct device_node *np =
			of_find_compatible_node(NULL, NULL, compats[i]);

		if (!np)
			continue;
		if (of_device_is_available(np)) {
			struct platform_device *pdev = of_find_device_by_node(np);

			if (pdev) {
				bool busy = READ_ONCE(pdev->dev.driver) != NULL;
				char pdev_name[32];

				strscpy(pdev_name, dev_name(&pdev->dev),
					sizeof(pdev_name));
				put_device(&pdev->dev);
				if (busy) {
					of_node_put(np);
					pr_err("zte-npu-native: hardware (%s) is bound to legacy driver; unbind %s first\n",
					       pdev_name, pdev_name);
					return -EBUSY;
				}
			}
		}
		of_node_put(np);
	}

	ret = znpb_pon_driver_register();
	if (ret)
		return ret;
	ret = platform_driver_register(&znpb_platform_driver);
	if (ret)
		znpb_pon_driver_unregister();
	return ret;
}

static void __exit znpb_module_exit(void)
{
	platform_driver_unregister(&znpb_platform_driver);
	znpb_pon_driver_unregister();
}

module_init(znpb_module_init);
module_exit(znpb_module_exit);

MODULE_FIRMWARE("zte/zx279133/nnp.bin");
MODULE_FIRMWARE("zte/zx279133/nat-nnp.bin");
MODULE_FIRMWARE("zte/zx279133/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/zx279133/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/zx279133/ddos-nnp.bin");
MODULE_FIRMWARE("zte/zx279133/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/zx279133/l2-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/nnp.bin");
MODULE_FIRMWARE("zte/zx279132/nat-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/ddos-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/zx279132/l2-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/nat-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/ddos-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279133/l2-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/nat-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/ddos-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/mc/zx279132/l2-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/nat-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/ddos-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279133/l2-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/nat-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/pppoe-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/vxlan-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/ddos-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/wiretap-nnp.bin");
MODULE_FIRMWARE("zte/slota/zx279132/l2-nnp.bin");
MODULE_DESCRIPTION("ZTE ZX279133/132 Native NPU Programmable Microcode Offload Driver");
MODULE_LICENSE("GPL");
