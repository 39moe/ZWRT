// SPDX-License-Identifier: GPL-2.0-only
/*
 * Native NPU (`zte-npu-native.ko`) Live Hardware Snapshotter (`nnp-hw-dump-v1`),
 * Base `[prefix-]nnp.bin` Hot-Swapper (`base_ctl`), `.nnp` Offload Controller
 * (`nnp_ctl` / `nnp_slots` / `nnp_caps`), Custom ERAM-16B/ZCAM SDT Writer
 * (`sdt_write`), Single-Port SPA Sandbox (`sandbox_ctl`), and 8-ME Telemetry
 * (`me_stats`) (`/sys/kernel/debug/zte-npu-native/`, < 512B stack frames).
 */
#include <linux/ctype.h>
#include <linux/ethtool.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "znpb_drv.h"
#include "nnp_flow_table.h"

int znpb_capture_live_snapshot(struct znpb_priv *priv,
			       struct znpb_hw_snapshot *snap)
{
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	u32 agclk, pc, p;
	int ret = 0;

	if (!priv || !snap)
		return -EINVAL;

	memset(snap, 0, sizeof(*snap));
	snap->magic = ZNP_HWDUMP_MAGIC;
	snap->version = ZNP_HWDUMP_VERSION;
	snap->is_zx279132 = priv->is_zx279132 ? 1U : 0U;
	snap->active_rom_crc32 = priv->fw_crc32;
	snap->iram_slots = max_pc;

	/* FG-W3-032c: Strict lock partial order `datapath_lock -> np_ind_lock` */
	mutex_lock(&priv->datapath_lock);
	snap->active_flows = znpb_flow_offload_active_flows_locked(priv);
	snap->rx_packets = READ_ONCE(priv->rx_packets_ok);
	snap->tx_packets = READ_ONCE(priv->tx_packets_ok);
	snap->rx_wiretap_frames = READ_ONCE(priv->rx_wiretap_frames);

	mutex_lock(&priv->np_ind_lock);
	snap->custom_sdt_count = priv->custom_sdt_count;
	snap->loaded_nnp_count = priv->nnp_rt.loaded_mod_count;
	snap->builtin_caps_mask = priv->nnp_rt.base_hdr.builtin_caps_mask;
	snap->active_caps_mask = priv->nnp_rt.base_hdr.builtin_caps_mask |
				 priv->nnp_rt.active_mod_caps_mask;
	strscpy(snap->base_profile,
		priv->nnp_rt.base_loaded ?
		priv->nnp_rt.base_hdr.profile_prefix : "unloaded",
		sizeof(snap->base_profile));

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	for (pc = 0; pc < max_pc; pc += 4U) {
		ret = znpb_ppu_read_block4(priv, pc, &snap->iram[pc]);
		if (ret)
			break;
	}
	znpb_pps_agclk_put(priv, agclk);

	if (!ret) {
		for (p = 0; p < ZNP_HWDUMP_SPA_PORTS; ++p) {
			u32 v = 0;

			if (!znpb_spa_indirect_read(priv, p, 0, &v))
				snap->spa_port_addr0[p] = v;
		}
		snap->bmu_free_buffers =
			readl(priv->nppt_base + ZNPB_BMU_BPPE_CNT) & 0x3fffU;
	}
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_format_hwdump_v1_json(const struct znpb_hw_snapshot *snap,
			       const char *fw_tag, char *out_buf,
			       size_t out_cap)
{
	u32 max_pc, tail_pc, pc, non_idle = 0U;
	u32 crc_b, crc_g, crc_e1, crc_e2a, crc_e2b, crc_132_hi, crc_tail, crc_full;
	int n;

	if (!snap || !out_buf || !out_cap || snap->magic != ZNP_HWDUMP_MAGIC)
		return -EINVAL;
	max_pc = snap->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	if (snap->iram_slots != max_pc)
		return -EINVAL;
	tail_pc = max_pc - ZNPB_TAIL80_SLOTS;

	crc_b = znpb_crc32_words59(&snap->iram[0], 5272U);
	crc_g = znpb_crc32_words59(&snap->iram[5272], 8192U - 5272U);
	crc_e1 = znpb_crc32_words59(&snap->iram[8192], 10800U - 8192U);
	crc_e2a = znpb_crc32_words59(&snap->iram[10800], 11800U - 10800U);
	crc_e2b = znpb_crc32_words59(&snap->iram[11800], 12208U - 11800U);
	crc_132_hi = snap->is_zx279132 ?
		     znpb_crc32_words59(&snap->iram[12208], 16304U - 12208U) : 0U;
	crc_tail = znpb_crc32_words59(&snap->iram[tail_pc], ZNPB_TAIL80_SLOTS);
	crc_full = znpb_crc32_words59(&snap->iram[0], max_pc);

	for (pc = 0; pc < tail_pc; ++pc) {
		if ((snap->iram[pc] & ZNPB_PPU_VALID_59BIT_MASK) !=
		    ZNPB_PPU_INST_IDLE)
			non_idle++;
	}

	n = scnprintf(
		out_buf, out_cap,
		"{"
		"\"schema\":\"nnp-hw-dump-v1\","
		"\"module\":\"%s\","
		"\"chip\":\"%s\","
		"\"rom_crc32\":\"0x%08x\","
		"\"iram_crc32\":\"0x%08x\","
		"\"tail80_crc32\":\"0x%08x\","
		"\"base_profile\":\"%.23s\","
		"\"builtin_caps_mask\":\"0x%016llx\","
		"\"active_caps_mask\":\"0x%016llx\","
		"\"loaded_nnp_count\":%u,"
		"\"active_flows\":%u,"
		"\"rx_packets\":%llu,"
		"\"tx_packets\":%llu,"
		"\"rx_wiretap_frames\":%llu,"
		"\"iram_slots\":%u,"
		"\"active_non_idle_slots\":%u,"
		"\"bmu_free_buffers\":%u,"
		"\"custom_sdt_count\":%u,"
		"\"zone_crc32\":{"
			"\"zone_b\":\"0x%08x\","
			"\"zone_g\":\"0x%08x\","
			"\"zone_e1\":\"0x%08x\","
			"\"zone_e2a\":\"0x%08x\","
			"\"zone_e2b\":\"0x%08x\","
			"\"zone_132_hi\":\"0x%08x\","
			"\"tail_80\":\"0x%08x\","
			"\"full_iram\":\"0x%08x\""
		"},"
		"\"sg350h_spa_ports\":{"
			"\"cpu0_addr0\":\"0x%08x\","
			"\"lan1_hw5_addr0\":\"0x%08x\","
			"\"lan2_hw2_addr0\":\"0x%08x\","
			"\"lan3_hw3_addr0\":\"0x%08x\","
			"\"lan4_hw4_addr0\":\"0x%08x\""
		"}"
		"}\n",
		fw_tag ? fw_tag : "zte-npu-native",
		snap->is_zx279132 ? "zx279132" : "zx279133",
		snap->active_rom_crc32,
		crc_full,
		crc_tail,
		snap->base_profile[0] ? snap->base_profile : "nnp",
		(unsigned long long)snap->builtin_caps_mask,
		(unsigned long long)snap->active_caps_mask,
		snap->loaded_nnp_count,
		snap->active_flows,
		(unsigned long long)snap->rx_packets,
		(unsigned long long)snap->tx_packets,
		(unsigned long long)snap->rx_wiretap_frames,
		max_pc,
		non_idle,
		snap->bmu_free_buffers,
		snap->custom_sdt_count,
		crc_b, crc_g, crc_e1, crc_e2a, crc_e2b, crc_132_hi,
		crc_tail, crc_full,
		snap->spa_port_addr0[0],
		snap->spa_port_addr0[5],
		snap->spa_port_addr0[2],
		snap->spa_port_addr0[3],
		snap->spa_port_addr0[4]);
	return n;
}

#ifdef CONFIG_DEBUG_FS
static int znpb_dbg_hwdump_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;
	struct znpb_hw_snapshot *snap;
	char *json;
	int ret;

	snap = kvzalloc(sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;
	json = kzalloc(2048U, GFP_KERNEL);
	if (!json) {
		kvfree(snap);
		return -ENOMEM;
	}
	ret = znpb_capture_live_snapshot(priv, snap);
	if (!ret) {
		znpb_format_hwdump_v1_json(snap, "zte-npu-native", json, 2048U);
		seq_puts(m, json);
	}
	kfree(json);
	kvfree(snap);
	return ret;
}
DEFINE_SHOW_ATTRIBUTE(znpb_dbg_hwdump);



static inline u64 znpb_read_pair64(void __iomem *addr)
{
	u32 lo = readl(addr);
	u32 hi = readl(addr + 4U);

	return ((u64)hi << 32) | (u64)lo;
}

/*
 * FG-063 Live 8-ME PPU & MAC Hardware Telemetry (`debugfs/me_stats`):
 * Reads PPU 8-ME `not_idle` mask (`PPS+0x90018`), per-ME 64-bit ingress/egress
 * SOP/EOP/valid counters (`PPS+0x922e0`), active microthread bitmap (`PPS+0x92720`),
 * cluster grant bitmap (`PPS+0x92768`), BMU free buffers, `NPPT_GLB_LINK_STATUS`,
 * and `XMAC0` / `SMAC1..3` MMC frame/octet counters!
 */
static int znpb_dbg_me_stats_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;
	void __iomem *xmac = priv->nppt_base +
			     (priv->primary_xmac_idx == 0U ? ZNPB_XMAC0_BASE :
							     ZNPB_XMAC1_BASE);
	u32 agclk, me_not_idle, glb_link, bmu_free;
	u64 thread_act, cluster_gnt;
	unsigned int me, sm;

	mutex_lock(&priv->np_ind_lock);
	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);

	me_not_idle = readl(priv->pps_base + ZNPB_PPU_ME_NOT_IDLE) & 0xffU;
	thread_act = znpb_read_pair64(priv->pps_base + ZNPB_PPU_THREAD_ACTIVE_LO);
	cluster_gnt = znpb_read_pair64(priv->pps_base + ZNPB_PPU_CLUSTER_GRANT_LO);
	glb_link = readl(priv->nppt_base + ZNPB_GLB_LINK_STATUS);
	bmu_free = readl(priv->nppt_base + ZNPB_BMU_BPPE_CNT) & 0x3fffU;

	seq_printf(m,
		   "{\"schema\":\"znpb-me-stats-v1\",\"chip\":\"%s\","
		   "\"me_not_idle_mask\":\"0x%02x\","
		   "\"thread_active\":\"0x%016llx\","
		   "\"cluster_grant\":\"0x%016llx\","
		   "\"glb_link_status\":\"0x%08x\","
		   "\"bmu_free_buffers\":%u,"
		   "\"bmu_capacity\":%u,"
		   "\"me\":[",
		   priv->is_zx279132 ? "zx279132" : "zx279133",
		   me_not_idle, thread_act, cluster_gnt, glb_link,
		   bmu_free, priv->bmu_normal_count);

	for (me = 0; me < 8U; ++me) {
		void __iomem *mb = priv->pps_base + ZNPB_PPU_ME_CNT_BASE +
				   8U * me;
		u64 in_v = znpb_read_pair64(mb + 0x00U);
		u64 in_s = znpb_read_pair64(mb + 0x40U);
		u64 in_e = znpb_read_pair64(mb + 0x80U);
		u64 out_v = znpb_read_pair64(mb + 0xc0U);
		u64 out_s = znpb_read_pair64(mb + 0x100U);
		u64 out_e = znpb_read_pair64(mb + 0x140U);

		seq_printf(m,
			   "%s{\"id\":%u,\"in_valid\":%llu,\"in_sop\":%llu,"
			   "\"in_eop\":%llu,\"out_valid\":%llu,"
			   "\"out_sop\":%llu,\"out_eop\":%llu}",
			   me ? "," : "", me,
			   in_v, in_s, in_e, out_v, out_s, out_e);
	}

	znpb_pps_agclk_put(priv, agclk);

	seq_printf(m,
		   "],\"xmac%u\":{\"tx_frames\":%u,\"tx_octets\":%u,"
		   "\"rx_frames\":%u,\"rx_octets\":%u},\"smac\":[",
		   priv->primary_xmac_idx,
		   readl(xmac + ZNPB_XMAC_MMC_TX_FRAMES),
		   readl(xmac + ZNPB_XMAC_MMC_TX_OCTETS),
		   readl(xmac + ZNPB_XMAC_MMC_RX_FRAMES),
		   readl(xmac + ZNPB_XMAC_MMC_RX_OCTETS));

	for (sm = 0U; sm <= 3U; ++sm) {
		void __iomem *sb = priv->nppt_base + ZNPB_SMAC_BASE(sm);

		seq_printf(m,
			   "%s{\"idx\":%u,\"tx_frames\":%u,\"tx_octets\":%u,"
			   "\"rx_frames\":%u,\"rx_octets\":%u}",
			   (sm > 0U) ? "," : "", sm,
			   readl(sb + ZNPB_SMAC_MMC_TX_FRAMES),
			   readl(sb + ZNPB_SMAC_MMC_TX_OCTETS),
			   readl(sb + ZNPB_SMAC_MMC_RX_FRAMES),
			   readl(sb + ZNPB_SMAC_MMC_RX_OCTETS));
	}
	{
		void __iomem *idm = priv->nppt_base + ZNPB_IDM_BASE;
		u32 in_hw_cnt = 0U, q;

		for (q = 0U; q < ZNPB_IDM_RX_BUF_COUNT; ++q)
			if (priv->rx_pool[q].in_hw)
				in_hw_cnt++;
		seq_printf(m,
			   "],\"idm\":{\"cfg0\":\"0x%08x\",\"int_mask\":\"0x%08x\","
			   "\"int_cpu\":\"0x%08x\",\"int_local\":\"0x%08x\","
			   "\"tx_done_reg\":\"0x%08x\",\"tx_done_hw\":%u,"
			   "\"tx_prod\":%u,\"tx_cons\":%u,\"tx_pending\":%u,"
			   "\"tx_xmit_calls\":%llu,\"rx_bp_prod\":%u,"
			   "\"rx_in_hw\":%u,\"rx_poll_calls\":%llu,"
			   "\"rx_hits\":%llu,\"rx_misses\":%llu,"
			   "\"rx_wiretap\":%llu,\"rx_fakeip\":%llu,\"rx_acl_audit\":%llu,"
			   "\"rx_last_dma\":\"0x%08x\",\"rx_last_w1\":\"0x%08x\","
			   "\"rx_last_m3\":\"0x%08x\",\"napi_state\":\"0x%lx\","
			   "\"rx_qcnt\":[",
			   readl(idm + 0x0000U), readl(idm + 0x0040U),
			   readl(idm + 0x0044U), readl(idm + 0x0050U),
			   readl(idm + 4U * (ZNPB_IDM_CPU_TX_QUEUE + 42U)),
			   priv->tx_done_hw, priv->tx_prod, priv->tx_cons,
			   priv->tx_pending, priv->tx_xmit_calls,
			   priv->rx_bp_prod, in_hw_cnt, priv->rx_poll_calls,
			   priv->rx_desc_hits, priv->rx_desc_misses,
			   priv->rx_wiretap_frames, priv->rx_fakeip_frames,
			   priv->rx_acl_audit_frames,
			   priv->rx_last_dma, priv->rx_last_w1, priv->rx_last_m3,
			   priv->napi.state);
		for (q = 0U; q < 16U; ++q) {
			u32 r1 = readl(idm + 4U * (((q & 7U) >> 1) + 49U));
			u32 r2 = readl(idm + 4U * (((q & 7U) >> 1) + 53U));
			u32 c = (q < 8U) ? ((q & 1U) ? (r1 >> 16) : (r1 & 0xffffU))
					 : ((q & 1U) ? (r2 >> 16) : (r2 & 0xffffU));
			seq_printf(m, "%s%u", q ? "," : "", c);
		}
		seq_puts(m, "],\"rx_cons\":[");
		for (q = 0U; q < 16U; ++q)
			seq_printf(m, "%s%u", q ? "," : "", priv->rx_cons[q]);
		seq_printf(m,
			   "],\"diag\":{\"red_c0\":\"0x%08x\",\"red_bc\":\"0x%08x\","
			   "\"smct_c0f0\":\"0x%08x\",\"smct_c0f4\":\"0x%08x\","
			   "\"smct_c108\":\"0x%08x\",\"idm_r124\":\"0x%08x\","
			   "\"idm_r114\":\"0x%08x\",\"idm_r120\":\"0x%08x\","
			   "\"se_st0\":\"0x%08x\",\"se_st1\":\"0x%08x\","
			   "\"se_ekey1\":%u,\"se_rsp1\":%u,\"smmu1_depth\":\"0x%08x\"}}}\n",
			   readl(priv->nppt_base + 0x200c0U),
			   readl(priv->nppt_base + 0x200bcU),
			   readl(priv->nppt_base + 0x0c0f0U),
			   readl(priv->nppt_base + 0x0c0f4U),
			   readl(priv->nppt_base + 0x0c108U),
			   readl(idm + 0x0124U), readl(idm + 0x0114U),
			   readl(idm + 0x0120U),
			   readl(priv->pps_base + ZNPB_SE_PARSER_ST0),
			   readl(priv->pps_base + ZNPB_SE_PARSER_ST1),
			   readl(priv->pps_base + ZNPB_SE_EKEY_SMMU1_CNT),
			   readl(priv->pps_base + ZNPB_SE_SMMU1_DIR_RSP_CNT),
			   readl(priv->pps_base + ZNPB_SE_SMMU1_DIR_DEPTH));
	}

	mutex_unlock(&priv->np_ind_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(znpb_dbg_me_stats);

static const struct znpb_parsed_sdt *
znpb_find_manifest_sdt(const struct znpb_priv *priv, u32 sdt_no)
{
	u32 i;

	for (i = 0; i < priv->custom_sdt_count; ++i) {
		if (priv->custom_sdts[i].sdt_no == sdt_no)
			return &priv->custom_sdts[i];
	}
	return NULL;
}

static int znpb_hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int znpb_parse_hex_bytes(const char *hex_str, u8 *out, unsigned int len)
{
	unsigned int i;

	while (*hex_str == ' ' || *hex_str == '\t')
		hex_str++;
	if (hex_str[0] == '0' && (hex_str[1] == 'x' || hex_str[1] == 'X'))
		hex_str += 2;

	for (i = 0; i < len; ++i) {
		int hi = znpb_hex_nibble(hex_str[2U * i]);
		int lo = znpb_hex_nibble(hex_str[2U * i + 1U]);

		if (hi < 0 || lo < 0)
			return -EINVAL;
		out[i] = (u8)((hi << 4) | lo);
	}
	return 0;
}

static int znpb_write_verify_eram_blk16(struct znpb_priv *priv, u32 blk_addr,
					const u8 raw16[16])
{
	return znpb_eram_write_verify_blk16(priv, blk_addr, raw16);
}

struct znpb_sdt_write_scratch {
	char cmd[256];
	char keyhex[100];
	char hexbuf[140];
	u8 key[48];
	u8 row[64];
};

static ssize_t znpb_dbg_sdt_write(struct file *file,
				  const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	const struct znpb_parsed_sdt *sdt;
	struct znpb_sdt_write_scratch *sc;
	u32 sdt_no = 0, idx = 0;
	int ret;

	if (!count)
		return 0;
	if (count >= sizeof(sc->cmd))
		return -EINVAL;
	/* FG-054: Heap-allocate command scratch so stack frame stays < 512 B! */
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->cmd, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->cmd[count] = '\0';

	if (sscanf(sc->cmd, "write_eram %u %u %136s",
		   &sdt_no, &idx, sc->hexbuf) == 3) {
		u32 blk, b_idx, blks;

		mutex_lock(&priv->np_ind_lock);
		sdt = znpb_find_manifest_sdt(priv, sdt_no);
		if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ERAM) {
			mutex_unlock(&priv->np_ind_lock);
			kfree(sc);
			return -ENOENT;
		}
		if (idx >= sdt->depth) {
			mutex_unlock(&priv->np_ind_lock);
			kfree(sc);
			return -ERANGE;
		}
		ret = nnp_ft_validate_eram_region(priv->is_zx279132,
						  sdt->row_bytes,
						  sdt->base_blk, sdt->depth,
						  NULL);
		if (ret) {
			mutex_unlock(&priv->np_ind_lock);
			kfree(sc);
			return ret;
		}
		ret = znpb_parse_hex_bytes(sc->hexbuf, sc->row, sdt->row_bytes);
		if (!ret) {
			blks = (u32)(sdt->row_bytes / 16U);
			blk = sdt->base_blk + idx * blks;
			for (b_idx = 0; b_idx < blks && !ret; ++b_idx)
				ret = znpb_write_verify_eram_blk16(
					priv, blk + b_idx,
					sc->row + 16U * b_idx);
		}
		mutex_unlock(&priv->np_ind_lock);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}


	if (sscanf(sc->cmd, "write_zcam %u %96s %136s",
		   &sdt_no, sc->keyhex, sc->hexbuf) == 3) {
		/* FG-W3-033b: Protect active TC_SETUP_FT SDT 2..4 under `datapath_lock -> np_ind_lock` */
		mutex_lock(&priv->datapath_lock);
		if (priv->hw_flow_offload_en && sdt_no >= 2U && sdt_no <= 4U) {
			mutex_unlock(&priv->datapath_lock);
			kfree(sc);
			return -EBUSY;
		}
		mutex_lock(&priv->np_ind_lock);
		sdt = znpb_find_manifest_sdt(priv, sdt_no);
		if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ZCAM_HASH) {
			mutex_unlock(&priv->np_ind_lock);
			mutex_unlock(&priv->datapath_lock);
			kfree(sc);
			return -ENOENT;
		}
		ret = znpb_parse_hex_bytes(sc->keyhex, sc->key, sdt->key_bytes);
		if (!ret)
			ret = znpb_parse_hex_bytes(sc->hexbuf, sc->row,
						   sdt->row_bytes);
		if (!ret)
			ret = znpb_zcam_write_entry(priv, sdt, sc->key,
						    sc->row, true);
		mutex_unlock(&priv->np_ind_lock);
		mutex_unlock(&priv->datapath_lock);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}

	if (sscanf(sc->cmd, "del_zcam %u %96s", &sdt_no, sc->keyhex) == 2) {
		mutex_lock(&priv->datapath_lock);
		if (priv->hw_flow_offload_en && sdt_no >= 2U && sdt_no <= 4U) {
			mutex_unlock(&priv->datapath_lock);
			kfree(sc);
			return -EBUSY;
		}
		mutex_lock(&priv->np_ind_lock);
		sdt = znpb_find_manifest_sdt(priv, sdt_no);
		if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ZCAM_HASH) {
			mutex_unlock(&priv->np_ind_lock);
			mutex_unlock(&priv->datapath_lock);
			kfree(sc);
			return -ENOENT;
		}
		ret = znpb_parse_hex_bytes(sc->keyhex, sc->key, sdt->key_bytes);
		if (!ret)
			ret = znpb_zcam_write_entry(priv, sdt, sc->key,
						    sc->row, false);
		mutex_unlock(&priv->np_ind_lock);
		mutex_unlock(&priv->datapath_lock);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}

	kfree(sc);
	return -EINVAL;
}

static ssize_t znpb_dbg_sandbox_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	char cmd[64];
	u32 port = 0, pc = 0, cur = 0;
	int ret;

	if (!count)
		return 0;
	if (count >= sizeof(cmd))
		return -EINVAL;
	if (copy_from_user(cmd, ubuf, count))
		return -EFAULT;
	cmd[count] = '\0';

	if (sscanf(cmd, "probe_port %u %u", &port, &pc) == 2) {
		if (port >= 64U || port == ZNPB_SPA_RESERVED_MEM_ID || port == 5U)
			return -EPERM;
		if ((pc & 3U) ||
		    pc >= max_pc - ZNPB_TAIL80_SLOTS - ZNPB_SILICON_ADAPTER_SLOTS)
			return -ERANGE;
		mutex_lock(&priv->np_ind_lock);
		ret = znpb_sandbox_prologue_arm(priv, port, pc);
		if (!ret)
			ret = znpb_spa_indirect_read(priv, port, 0, &cur);
		if (!ret) {
			u32 pro_pc = znpb_sandbox_prologue_pc(priv);

			if (!priv->spa_sandbox_armed[port]) {
				priv->spa_sandbox_saved[port] = cur;
				priv->spa_sandbox_armed[port] = true;
			}
			cur = (cur & ~0x00007fffU) | ((pro_pc & 0x3fffU) << 1) |
			      BIT(0);
			ret = znpb_spa_indirect_write(priv, port, 0, cur);
		}
		mutex_unlock(&priv->np_ind_lock);
		return ret ? ret : (ssize_t)count;
	}
	if (sscanf(cmd, "restore_port %u", &port) == 1) {
		if (port >= 64U || port == ZNPB_SPA_RESERVED_MEM_ID)
			return -EINVAL;
		mutex_lock(&priv->np_ind_lock);
		if (priv->spa_sandbox_armed[port]) {
			ret = znpb_spa_indirect_write(
				priv, port, 0, priv->spa_sandbox_saved[port]);
			if (!ret) {
				priv->spa_sandbox_armed[port] = false;
				udelay(20);
				ret = znpb_sandbox_prologue_scrub(priv);
			}
		} else {
			ret = 0;
		}
		mutex_unlock(&priv->np_ind_lock);
		return ret ? ret : (ssize_t)count;
	}
	return -EINVAL;
}

/*
 * FG-063 Guarded Dynamic IRAM Echo-Probe Injector (`debugfs/iram_probe`):
 *   - `write_cluster4 <pc> <w0_hex> <w1_hex> <w2_hex> <w3_hex>`:
 *     Strictly enforces `pc >= priv->fw_first_pc` AND `pc + 4 <= tail_base`
 *     AND `(pc & 3) == 0` AND `(w_i & ~ZNPB_PPU_VALID_59BIT_MASK) == 0`,
 *     then writes & `BIT(12)`-verifies the 4-slot cluster in live IRAM!
 *     Never touches active firmware `[0, fw_first_pc)` or `tail_80`!
 *   - `scrub_probe <pc> <count>`:
 *     Scrubs `[pc, pc + count)` inside `[fw_first_pc, tail_base)` back to
 *     `ZNPB_PPU_INST_IDLE` with `BIT(12)` readback verification!
 */
struct znpb_iram_probe_scratch {
	char cmd[192];
	u64 words[4];
};

static ssize_t znpb_dbg_iram_probe_write(struct file *file,
					 const char __user *ubuf,
					 size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	u32 tail_base = max_pc - ZNPB_TAIL80_SLOTS - ZNPB_SILICON_ADAPTER_SLOTS;
	struct znpb_iram_probe_scratch *sc;
	unsigned long long w0 = 0, w1 = 0, w2 = 0, w3 = 0;
	u32 pc = 0, cnt = 0, agclk;
	int ret;

	if (!count)
		return 0;
	if (count >= 192U)
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->cmd, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->cmd[count] = '\0';

	if (sscanf(sc->cmd, "write_cluster4 %u %llx %llx %llx %llx",
		   &pc, &w0, &w1, &w2, &w3) == 5) {
		sc->words[0] = (u64)w0;
		sc->words[1] = (u64)w1;
		sc->words[2] = (u64)w2;
		sc->words[3] = (u64)w3;
		if (((sc->words[0] | sc->words[1] | sc->words[2] | sc->words[3]) &
		     ~ZNPB_PPU_VALID_59BIT_MASK) != 0ULL) {
			kfree(sc);
			return -EINVAL;
		}
		mutex_lock(&priv->np_ind_lock);
		if ((pc & 3U) || pc < priv->fw_first_pc || pc + 4U > tail_base) {
			mutex_unlock(&priv->np_ind_lock);
			kfree(sc);
			return -EPERM;
		}
		agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
		ret = znpb_ppu_write_block4_verified(priv, pc, sc->words);
		znpb_pps_agclk_put(priv, agclk);
		mutex_unlock(&priv->np_ind_lock);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}

	if (sscanf(sc->cmd, "scrub_probe %u %u", &pc, &cnt) == 2) {
		mutex_lock(&priv->np_ind_lock);
		if ((pc & 3U) || !cnt || (cnt & 3U) ||
		    pc < priv->fw_first_pc ||
		    (u64)pc + (u64)cnt > (u64)tail_base) {
			mutex_unlock(&priv->np_ind_lock);
			kfree(sc);
			return -EPERM;
		}
		agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
		ret = znpb_ppu_scrub_idle_range(priv, pc, cnt);
		znpb_pps_agclk_put(priv, agclk);
		mutex_unlock(&priv->np_ind_lock);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}

	kfree(sc);
	return -EINVAL;
}


static int znpb_dbg_nnp_slots_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;
	u32 i;

	mutex_lock(&priv->np_ind_lock);
	seq_printf(m,
		   "chip=%s base_loaded=%u profile=%.23s first_pc=%u offload_pool=[%u..%u) loaded_mods=%u reloads=%u\n",
		   priv->is_zx279132 ? "zx279132" : "zx279133",
		   priv->nnp_rt.base_loaded ? 1U : 0U,
		   priv->nnp_rt.base_hdr.profile_prefix,
		   priv->nnp_rt.base_hdr.base_zone_end_pc,
		   priv->nnp_rt.base_hdr.offload_pool_start,
		   priv->nnp_rt.base_hdr.offload_pool_end,
		   priv->nnp_rt.loaded_mod_count,
		   priv->reload_generation);
	for (i = 0U; i < NNP_MAX_LOADED_MODS; ++i) {
		const struct nnp_loaded_mod *mod = &priv->nnp_rt.mods[i];

		if (!mod->active)
			continue;
		seq_printf(m,
			   "  slot[%u]: seq=%u name=%s prio=%u pool=%u pc=[%u..%u) anchors=%u sdts=%u disarmed=%u\n",
			   i, mod->load_seq, mod->name,
			   mod->anchor_cnt ? mod->anchors[0].priority : 100U,
			   mod->slot_pool_id,
			   mod->alloc_start_pc,
			   (u32)mod->alloc_start_pc + (u32)mod->alloc_slot_count,
			   mod->anchor_cnt, mod->sdt_cnt,
			   mod->anchors_disarmed ? 1U : 0U);
	}
	mutex_unlock(&priv->np_ind_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(znpb_dbg_nnp_slots);

static int znpb_dbg_nnp_caps_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;
	char *human;
	u64 b_caps, m_caps, a_caps;
	u32 i;

	human = kzalloc(256U, GFP_KERNEL);
	if (!human)
		return -ENOMEM;

	mutex_lock(&priv->np_ind_lock);
	b_caps = priv->nnp_rt.base_hdr.builtin_caps_mask;
	m_caps = priv->nnp_rt.active_mod_caps_mask;
	a_caps = b_caps | m_caps;
	(void)nnp_format_caps_human(b_caps, human, 256U);
	seq_printf(m, "base_profile=%.23s\nbuiltin_caps_mask=0x%016llx (%s)\n",
		   priv->nnp_rt.base_hdr.profile_prefix,
		   (unsigned long long)b_caps, human);
	(void)nnp_format_caps_human(m_caps, human, 256U);
	seq_printf(m, "active_mod_caps_mask=0x%016llx (%s)\n",
		   (unsigned long long)m_caps, human);
	(void)nnp_format_caps_human(a_caps, human, 256U);
	seq_printf(m, "active_caps_mask=0x%016llx (%s)\n",
		   (unsigned long long)a_caps, human);

	for (i = 0U; i < NNP_MAX_LOADED_MODS; ++i) {
		const struct nnp_loaded_mod *mod = &priv->nnp_rt.mods[i];

		if (!mod->active)
			continue;
		seq_printf(m,
			   "  mod[%s]: req=0x%016llx conf=0x%016llx prov=0x%016llx\n",
			   mod->name,
			   (unsigned long long)mod->requires_caps_mask,
			   (unsigned long long)mod->conflicts_caps_mask,
			   (unsigned long long)mod->provided_caps_mask);
	}
	mutex_unlock(&priv->np_ind_lock);
	kfree(human);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(znpb_dbg_nnp_caps);

struct znpb_nnp_cmd_scratch {
	char cmd[256];
	char arg1[192];
	char arg2[32];
};

static ssize_t znpb_dbg_base_ctl_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	struct znpb_nnp_cmd_scratch *sc;
	bool force_unload = false;
	int n, ret;

	if (!count)
		return 0;
	if (count >= 240U)
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->cmd, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->cmd[count] = '\0';

	n = sscanf(sc->cmd, "load_base %191s %31s", sc->arg1, sc->arg2);
	if (n < 1) {
		kfree(sc);
		return -EINVAL;
	}
	if (n == 2) {
		if (strcmp(sc->arg2, "force_unload") == 0) {
			force_unload = true;
		} else {
			kfree(sc);
			return -EINVAL;
		}
	}
	ret = znpb_load_base_live(priv, sc->arg1, force_unload);
	kfree(sc);
	return ret ? ret : (ssize_t)count;
}

static ssize_t znpb_dbg_nnp_ctl_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	struct znpb_nnp_cmd_scratch *sc;
	int ret;

	if (!count)
		return 0;
	if (count >= 240U)
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->cmd, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->cmd[count] = '\0';

	if (sscanf(sc->cmd, "load_nnp %191s %31s", sc->arg1, sc->arg2) == 1) {
		ret = znpb_load_nnp_live(priv, sc->arg1);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}
	if (sscanf(sc->cmd, "unload_nnp %191s %31s", sc->arg1, sc->arg2) == 1) {
		ret = znpb_unload_nnp_live(priv, sc->arg1);
		kfree(sc);
		return ret ? ret : (ssize_t)count;
	}

	kfree(sc);
	return -EINVAL;
}

static int znpb_dbg_priv_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations znpb_dbg_sandbox_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_sandbox_write,
	.llseek = noop_llseek,
};

static const struct file_operations znpb_dbg_iram_probe_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_iram_probe_write,
	.llseek = noop_llseek,
};

static const struct file_operations znpb_dbg_sdt_write_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_sdt_write,
	.llseek = noop_llseek,
};

static int znpb_dbg_ft_state_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;

	return znpb_flow_offload_debugfs_show(m, priv);
}

static int znpb_dbg_ft_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, znpb_dbg_ft_state_show, inode->i_private);
}

static const struct file_operations znpb_dbg_ft_state_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_ft_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t znpb_dbg_ft_ctl_write(struct file *file,
				     const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	char buf[32];
	int ret;

	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';
	if (strncmp(buf, "1", 1) == 0 || strncmp(buf, "enable", 6) == 0)
		ret = znpb_flow_offload_set_enabled(priv, true);
	else if (strncmp(buf, "0", 1) == 0 || strncmp(buf, "disable", 7) == 0)
		ret = znpb_flow_offload_set_enabled(priv, false);
	else if (strncmp(buf, "auto", 4) == 0)
		ret = znpb_flow_offload_set_auto(priv);
	else if (strncmp(buf, "bump", 4) == 0) {
		znpb_flow_offload_bump_gen4(priv);
		ret = 0;
	} else
		ret = -EINVAL;
	return ret ? ret : (ssize_t)count;
}

static const struct file_operations znpb_dbg_ft_ctl_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_ft_ctl_write,
	.llseek = noop_llseek,
};

/*
 * W3-G58 (`FG-W3-058` — M12 ZFP4 O(1) Zero-Drop Roam Redir `debugfs/nh_redir`):
 *   - `nh <nh_idx> <dst_hw_port> [vid]`
 *   - `mac <xx:xx:xx:xx:xx:xx> <dst_hw_port> [vid]`
 * (`vid` omitted -> preserve VLAN; `0` -> untagged; `1..4094` -> 0x8100 PUSH)
 */
static ssize_t znpb_dbg_nh_redir_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	struct znpb_priv *priv = file->private_data;
	char buf[64];
	u32 a = 0, b = 0, c = 0xffffU, m[6];
	u8 mac[ETH_ALEN];
	int n, ret;

	if (!count || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	n = sscanf(buf, "nh %u %u %u", &a, &b, &c);
	if (n >= 2) {
		if (a > 0xffffU || b > 6U || (n == 3 && c >= 0x0fffU))
			return -EINVAL;
		ret = znpb_flow_offload_update_nh_port(
			priv, (u16)a, (u8)b, (n == 3) ? (u16)c : 0xffffU);
		return ret ? ret : (ssize_t)count;
	}

	c = 0xffffU;
	n = sscanf(buf, "mac %x:%x:%x:%x:%x:%x %u %u",
		   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &b, &c);
	if (n >= 7) {
		unsigned int k;

		if (b > 6U || (n == 8 && c >= 0x0fffU))
			return -EINVAL;
		for (k = 0U; k < ETH_ALEN; ++k) {
			if (m[k] > 0xffU)
				return -EINVAL;
			mac[k] = (u8)m[k];
		}
		ret = znpb_flow_offload_roam_redirect(
			priv, mac, (u8)b, (n == 8) ? (u16)c : 0xffffU, NULL);
		return ret ? ret : (ssize_t)count;
	}
	return -EINVAL;
}

static const struct file_operations znpb_dbg_nh_redir_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_nh_redir_write,
	.llseek = noop_llseek,
};

static const struct file_operations znpb_dbg_base_ctl_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_base_ctl_write,
	.llseek = noop_llseek,
};

static const struct file_operations znpb_dbg_nnp_ctl_fops = {
	.owner = THIS_MODULE,
	.open = znpb_dbg_priv_open,
	.write = znpb_dbg_nnp_ctl_write,
	.llseek = noop_llseek,
};

static int znpb_dbg_sdt_dump_show(struct seq_file *m, void *v)
{
	struct znpb_priv *priv = m->private;
	u32 i;

	mutex_lock(&priv->np_ind_lock);
	seq_printf(m,
		   "chip=%s profile=%.23s builtin_caps=0x%016llx mod_caps=0x%016llx custom_sdts=%u\n",
		   priv->is_zx279132 ? "zx279132" : "zx279133",
		   priv->nnp_rt.base_hdr.profile_prefix,
		   (unsigned long long)priv->nnp_rt.base_hdr.builtin_caps_mask,
		   (unsigned long long)priv->nnp_rt.active_mod_caps_mask,
		   priv->custom_sdt_count);
	for (i = 0U; i < priv->custom_sdt_count; ++i) {
		const struct znpb_parsed_sdt *s = &priv->custom_sdts[i];

		if (s->storage_kind == ZNPB_STORAGE_ERAM)
			seq_printf(m,
				   "  sdt[%u]: ERAM-16B key=%uB row=%uB blk=[%u..%u) node=0x%08x:0x%08x\n",
				   s->sdt_no, s->key_bytes, s->row_bytes,
				   s->base_blk, s->base_blk + s->depth,
				   s->node_w0, s->node_w1);
		else
			seq_printf(m,
				   "  sdt[%u]: ZCAM-64B width=%u tid=%u key=%uB row=%uB cell=%uB/64B node=0x%08x:0x%08x\n",
				   s->sdt_no, s->zcam_width, s->zcam_tid,
				   s->key_bytes, s->row_bytes,
				   1U + (u32)s->key_bytes + (u32)s->row_bytes,
				   s->node_w0, s->node_w1);
	}
	mutex_unlock(&priv->np_ind_lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(znpb_dbg_sdt_dump);


static int znpb_dbg_tm_ctl_show(struct seq_file *s, void *unused)
{
	struct znpb_priv *priv = s->private;
	u32 plcr_base;
	unsigned int p;

	if (!priv)
		return -ENODEV;
	plcr_base = priv->is_zx279132 ? NNP_PLCR_ERAM_BASE_ZX279132 :
				    NNP_PLCR_ERAM_BASE_ZX279133;
	seq_printf(s, "{\"plcr_eram_base\":%u,\"plcr_configured\":%u,\"uni_ports\":[",
		   plcr_base, priv->plcr_configured_count);
	for (p = 0; p < NNP_TM_UNI_HW_PORT_MAX; ++p) {
		seq_printf(s, "%s{\"hw_port\":%u,\"ssch_port\":%u,\"rate_kbps\":%u,\"sp_mask\":\"0x%02x\"}",
			   p ? "," : "", p + 1U, p,
			   priv->ssch_port_rate_kbps[p],
			   priv->ssch_port_sp_mask[p]);
	}
	seq_puts(s, "]}\n");
	return 0;
}

static int znpb_dbg_tm_ctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, znpb_dbg_tm_ctl_show, inode->i_private);
}

static ssize_t znpb_dbg_tm_ctl_write(struct file *file,
				     const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct znpb_priv *priv = seq ? seq->private : NULL;
	char kbuf[96];
	char cmd[24];
	u32 a = 0U, b = 0U, c = 0U, d = 0U;
	size_t n;
	int parsed, ret;

	if (!priv)
		return -ENODEV;
	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	n = strcspn(kbuf, "\r\n");
	kbuf[n] = '\0';

	parsed = sscanf(kbuf, "%23s %u %u %u %u", cmd, &a, &b, &c, &d);
	if (parsed < 3)
		return -EINVAL;

	if (!strcmp(cmd, "port_shaper")) {
		if (a > 255U)
			return -EINVAL;
		ret = znpb_tm_configure_port_shaper(priv, (u8)a, b);
	} else if (!strcmp(cmd, "queue_shaper")) {
		if (parsed < 4 || a > 255U || b > 255U || d > 0xffffU)
			return -EINVAL;
		ret = znpb_tm_configure_queue_shaper(priv, (u8)a, (u8)b, c,
						     (u16)d);
	} else if (!strcmp(cmd, "ssch_mode")) {
		u32 mask_hex = 0U;

		if (sscanf(kbuf, "%23s %u %x", cmd, &a, &mask_hex) != 3 ||
		    a > 255U || mask_hex > 0xffU)
			return -EINVAL;
		ret = znpb_tm_set_ssch_mode(priv, (u8)a, (u8)mask_hex);
	} else if (!strcmp(cmd, "plcr_meter")) {
		if (parsed < 5 || a > 0xffffU)
			return -EINVAL;
		ret = znpb_plcr_configure_meter(priv, (u16)a, b, c, d);
	} else {
		return -EINVAL;
	}
	if (ret)
		return ret;
	*ppos += count;
	return (ssize_t)count;
}

static const struct file_operations znpb_dbg_tm_ctl_fops = {
	.owner   = THIS_MODULE,
	.open    = znpb_dbg_tm_ctl_open,
	.read    = seq_read,
	.write   = znpb_dbg_tm_ctl_write,
	.llseek  = seq_lseek,
	.release = single_release,
};


struct znpb_acl_hw_ctx {
	struct znpb_priv *priv;
	const struct znpb_parsed_sdt *sdt;
};

static int znpb_acl_zcam_hw_write_cb(void *hw_ctx, uint8_t sdt_no,
				     uint8_t zblock, uint8_t zaddr,
				     const uint8_t key_rw16[16],
				     const uint8_t val_le16[16],
				     bool valid)
{
	struct znpb_acl_hw_ctx *ctx = hw_ctx;

	if (!ctx || !ctx->priv || !ctx->sdt || sdt_no != NNP_SDT14_ACL_NO)
		return -EINVAL;
	return znpb_zcam_write_entry_slot(ctx->priv, ctx->sdt,
					  zblock, 0U, zaddr,
					  key_rw16, val_le16, valid);
}

static struct nnp_acl_zcam_mgr *
znpb_ensure_acl_mgr_locked(struct znpb_priv *priv, u8 zcam_tid)
{
	if (!priv->acl_mgr) {
		priv->acl_mgr = devm_kzalloc(priv->dev, sizeof(*priv->acl_mgr),
					     GFP_KERNEL);
		if (!priv->acl_mgr)
			return NULL;
		nnp_acl_mgr_init(priv->acl_mgr, zcam_tid);
	} else if (priv->acl_mgr->zcam_tid != (zcam_tid & 0x1fU)) {
		nnp_acl_mgr_init(priv->acl_mgr, zcam_tid);
	}
	return priv->acl_mgr;
}

struct znpb_acl_sqm_cmd_scratch {
	char kbuf[160];
	char cmd[24];
	struct nnp_acl_rule_spec acl_spec;
	struct nnp_sqm_policy_spec sqm_spec;
	u32 ext_dst_port;
	u32 ext_qid3;
	u32 ext_punt_tag32;
	u8 row16[16];
};

static int znpb_dbg_acl_ctl_show(struct seq_file *s, void *unused)
{
	struct znpb_priv *priv = s->private;
	const struct znpb_parsed_sdt *sdt;
	u32 active = 0U, coll = 0U, upd = 0U;
	bool ready = false;

	if (!priv)
		return -ENODEV;
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT14_ACL_NO);
	ready = sdt && sdt->storage_kind == ZNPB_STORAGE_ZCAM_HASH;
	if (priv->acl_mgr) {
		active = priv->acl_mgr->active_rules;
		coll = priv->acl_mgr->collisions;
		upd = priv->acl_mgr->in_place_updates;
	}
	mutex_unlock(&priv->np_ind_lock);
	seq_printf(s, "{\"sdt\":%u,\"ready\":%s,\"active_rules\":%u,\"collisions\":%u,\"in_place_updates\":%u}\n",
		   NNP_SDT14_ACL_NO, ready ? "true" : "false",
		   active, coll, upd);
	return 0;
}

static int znpb_dbg_acl_ctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, znpb_dbg_acl_ctl_show, inode->i_private);
}

static ssize_t znpb_dbg_acl_ctl_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct znpb_priv *priv = seq ? seq->private : NULL;
	struct znpb_acl_sqm_cmd_scratch *sc;
	const struct znpb_parsed_sdt *sdt;
	struct nnp_acl_zcam_mgr *mgr;
	struct znpb_acl_hw_ctx hw_ctx;
	u32 a = 0U, b = 0U, c = 0U, d = 0U, e = 0U, f = 0U, g = 0U, h = 0U;
	u32 i = 0U, j = 0U, k = 0U;
	size_t n;
	int ret;

	if (!priv)
		return -ENODEV;
	if (count == 0 || count >= sizeof(sc->kbuf))
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->kbuf, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->kbuf[count] = '\0';
	n = strcspn(sc->kbuf, "\r\n");
	sc->kbuf[n] = '\0';

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT14_ACL_NO);
	if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ZCAM_HASH ||
	    sdt->key_bytes != 16U || sdt->row_bytes != 16U) {
		ret = -ENOENT;
		goto out_unlock;
	}
	mgr = znpb_ensure_acl_mgr_locked(priv, sdt->zcam_tid);
	if (!mgr) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	hw_ctx.priv = priv;
	hw_ctx.sdt = sdt;

	if (!strcmp(sc->kbuf, "flush")) {
		(void)nnp_acl_mgr_flush_all(mgr, znpb_acl_zcam_hw_write_cb,
					    &hw_ctx);
		ret = 0;
	} else if (sscanf(sc->kbuf, "v4_src %x %u %u %u %u %u %u %u %x",
			  &a, &b, &c, &d, &e, &f, &g, &h, &i) >= 2) {
		sc->acl_spec.kind = NNP_ACL_KIND_IPV4_SRC_WILDCARD;
		sc->acl_spec.v4_sip = a;
		sc->acl_spec.action = (u8)b;
		sc->acl_spec.remark_dscp = (u8)c;
		sc->acl_spec.new_dscp6 = (u8)d;
		sc->acl_spec.plcr_enable = (u8)e;
		sc->acl_spec.plcr_meter_id = (u16)f;
		sc->acl_spec.dst_hw_port = (u8)g;
		sc->acl_spec.qid3 = (u8)h;
		sc->acl_spec.acl_punt_tag32 = i;
		ret = nnp_acl_mgr_upsert(mgr, &sc->acl_spec,
					 znpb_acl_zcam_hw_write_cb, &hw_ctx,
					 NULL, NULL);
	} else if (sscanf(sc->kbuf,
			  "v4_exact %x %x %u %u %u %u %u %u %u %u %u %u %u %x",
			  &a, &b, &c, &d, &e, &f, &g, &h, &i, &j, &k,
			  &sc->ext_dst_port,
			  &sc->ext_qid3,
			  &sc->ext_punt_tag32) >= 7) {
		sc->acl_spec.kind = NNP_ACL_KIND_IPV4_EXACT;
		sc->acl_spec.v4_sip = a;
		sc->acl_spec.v4_dip = b;
		sc->acl_spec.sport = (u16)c;
		sc->acl_spec.dport = (u16)d;
		sc->acl_spec.proto = (u8)e;
		sc->acl_spec.src_hw_port = (u8)f;
		sc->acl_spec.action = (u8)g;
		sc->acl_spec.remark_dscp = (u8)h;
		sc->acl_spec.new_dscp6 = (u8)i;
		sc->acl_spec.plcr_enable = (u8)j;
		sc->acl_spec.plcr_meter_id = (u16)k;
		sc->acl_spec.dst_hw_port = (u8)sc->ext_dst_port;
		sc->acl_spec.qid3 = (u8)sc->ext_qid3;
		sc->acl_spec.acl_punt_tag32 = sc->ext_punt_tag32;
		ret = nnp_acl_mgr_upsert(mgr, &sc->acl_spec,
					 znpb_acl_zcam_hw_write_cb, &hw_ctx,
					 NULL, NULL);
	} else if (sscanf(sc->kbuf, "del_v4_src %x", &a) == 1) {
		sc->acl_spec.kind = NNP_ACL_KIND_IPV4_SRC_WILDCARD;
		sc->acl_spec.v4_sip = a;
		ret = nnp_acl_mgr_delete(mgr, &sc->acl_spec,
					 znpb_acl_zcam_hw_write_cb, &hw_ctx);
	} else {
		ret = -EINVAL;
	}

out_unlock:
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	kfree(sc);
	if (ret)
		return ret;
	*ppos += count;
	return (ssize_t)count;
}

static const struct file_operations znpb_dbg_acl_ctl_fops = {
	.owner   = THIS_MODULE,
	.open    = znpb_dbg_acl_ctl_open,
	.read    = seq_read,
	.write   = znpb_dbg_acl_ctl_write,
	.llseek  = seq_lseek,
	.release = single_release,
};

static int znpb_dbg_sqm_ctl_show(struct seq_file *s, void *unused)
{
	struct znpb_priv *priv = s->private;
	const struct znpb_parsed_sdt *sdt;
	bool ready = false;
	u32 base_blk = 0U;

	if (!priv)
		return -ENODEV;
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT11_SQM_POLICY_NO);
	if (sdt && sdt->storage_kind == ZNPB_STORAGE_ERAM) {
		ready = true;
		base_blk = sdt->base_blk;
	}
	seq_printf(s, "{\"sdt\":%u,\"ready\":%s,\"base_blk\":%u,\"active_mask\":\"0x%016llx\"}\n",
		   NNP_SDT11_SQM_POLICY_NO, ready ? "true" : "false",
		   base_blk, (unsigned long long)priv->sqm_configured_mask64);
	mutex_unlock(&priv->np_ind_lock);
	return 0;
}

static int znpb_dbg_sqm_ctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, znpb_dbg_sqm_ctl_show, inode->i_private);
}

static ssize_t znpb_dbg_sqm_ctl_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct znpb_priv *priv = seq ? seq->private : NULL;
	struct znpb_acl_sqm_cmd_scratch *sc;
	const struct znpb_parsed_sdt *sdt;
	u32 a = 0U, b = 0U, c = 0U, d = 0U, e = 0U, f = 0U, g = 0U;
	u32 h = 0U, i = 0U, j = 0U, k = 0U, l = 0U, m = 0U;
	size_t n;
	int ret;

	if (!priv)
		return -ENODEV;
	if (count == 0 || count >= sizeof(sc->kbuf))
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->kbuf, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->kbuf[count] = '\0';
	n = strcspn(sc->kbuf, "\r\n");
	sc->kbuf[n] = '\0';

	if (sscanf(sc->kbuf, "clear %u", &a) == 1) {
		sc->sqm_spec.dscp6 = (u8)a;
		sc->sqm_spec.valid = 0U;
	} else if (sscanf(sc->kbuf,
			  "set %u %u %u %u %u %u %u %u %u %u %u %u %u",
			  &a, &b, &c, &d, &e, &f, &g, &h, &i, &j, &k, &l, &m) == 13) {
		sc->sqm_spec.dscp6 = (u8)a;
		sc->sqm_spec.valid = 1U;
		sc->sqm_spec.dst_hw_port = (u8)b;
		sc->sqm_spec.pon_uplink = (u8)c;
		sc->sqm_spec.remark_dscp = (u8)d;
		sc->sqm_spec.new_dscp6 = (u8)e;
		sc->sqm_spec.chain_next_anchor = (u8)f;
		sc->sqm_spec.plcr_enable = (u8)g;
		sc->sqm_spec.qid9 = (u16)h;
		sc->sqm_spec.plcr_meter_id = (u16)i;
		sc->sqm_spec.pon_gem_id = (u16)j;
		sc->sqm_spec.alt_wan_hw_port = (u8)k;
		sc->sqm_spec.alt_is_pon = (u8)l;
		sc->sqm_spec.alt_pon_qid9 = (u16)m;
	} else {
		kfree(sc);
		return -EINVAL;
	}

	ret = nnp_ft_compile_sdt11_sqm_policy(&sc->sqm_spec, sc->row16);
	if (ret) {
		kfree(sc);
		return ret;
	}

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT11_SQM_POLICY_NO);
	if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ERAM ||
	    sdt->row_bytes != 16U || sc->sqm_spec.dscp6 >= sdt->depth) {
		ret = -ENOENT;
		goto out_sqm_unlock;
	}
	ret = nnp_ft_validate_eram_region(priv->is_zx279132, 16U,
					  sdt->base_blk, sdt->depth, NULL);
	if (ret)
		goto out_sqm_unlock;
	ret = znpb_write_verify_eram_blk16(priv,
					   sdt->base_blk + sc->sqm_spec.dscp6,
					   sc->row16);
	if (!ret) {
		if (sc->sqm_spec.valid)
			priv->sqm_configured_mask64 |= BIT_ULL(sc->sqm_spec.dscp6);
		else
			priv->sqm_configured_mask64 &= ~BIT_ULL(sc->sqm_spec.dscp6);
	}
out_sqm_unlock:
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	kfree(sc);
	if (ret)
		return ret;
	*ppos += count;
	return (ssize_t)count;
}

static const struct file_operations znpb_dbg_sqm_ctl_fops = {
	.owner   = THIS_MODULE,
	.open    = znpb_dbg_sqm_ctl_open,
	.read    = seq_read,
	.write   = znpb_dbg_sqm_ctl_write,
	.llseek  = seq_lseek,
	.release = single_release,
};

static int znpb_woe_zcam_hw_write_cb(void *hw_ctx, uint8_t sdt_no,
				     uint8_t zblock, uint8_t zaddr,
				     const uint8_t key_rw8[8],
				     const uint8_t val_le16[16],
				     bool valid)
{
	struct znpb_acl_hw_ctx *ctx = hw_ctx;

	if (!ctx || !ctx->priv || !ctx->sdt || sdt_no != NNP_SDT12_WOE_STA_NO)
		return -EINVAL;
	return znpb_zcam_write_entry_slot(ctx->priv, ctx->sdt,
					  zblock, 0U, zaddr,
					  key_rw8, val_le16, valid);
}

static struct nnp_woe_zcam_mgr *
znpb_ensure_woe_mgr_locked(struct znpb_priv *priv, u8 zcam_tid)
{
	if (!priv->woe_mgr) {
		priv->woe_mgr = devm_kzalloc(priv->dev, sizeof(*priv->woe_mgr),
					     GFP_KERNEL);
		if (!priv->woe_mgr)
			return NULL;
		nnp_woe_mgr_init(priv->woe_mgr, zcam_tid);
	} else if (priv->woe_mgr->zcam_tid != (zcam_tid & 0x1fU)) {
		nnp_woe_mgr_init(priv->woe_mgr, zcam_tid);
	}
	return priv->woe_mgr;
}

struct znpb_woe_cmd_scratch {
	char kbuf[160];
	struct nnp_woe_sta_spec spec;
};

static int znpb_dbg_woe_ctl_show(struct seq_file *s, void *unused)
{
	struct znpb_priv *priv = s->private;
	const struct znpb_parsed_sdt *sdt;
	u32 active = 0U, coll = 0U, upd = 0U, ba_upd = 0U;
	u64 warmup_rx = 0ULL;
	bool ready = false;

	if (!priv)
		return -ENODEV;
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT12_WOE_STA_NO);
	ready = sdt && sdt->storage_kind == ZNPB_STORAGE_ZCAM_HASH;
	if (priv->woe_mgr) {
		active = priv->woe_mgr->active_stas;
		coll = priv->woe_mgr->collisions;
		upd = priv->woe_mgr->in_place_updates;
		ba_upd = priv->woe_mgr->ba_mask_updates;
	}
	warmup_rx = READ_ONCE(priv->rx_woe_warmup_frames);
	mutex_unlock(&priv->np_ind_lock);
	seq_printf(s, "{\"sdt\":%u,\"ready\":%s,\"active_stas\":%u,\"collisions\":%u,\"in_place_updates\":%u,\"ba_mask_updates\":%u,\"rx_woe_warmup_frames\":%llu}\n",
		   NNP_SDT12_WOE_STA_NO, ready ? "true" : "false",
		   active, coll, upd, ba_upd, (unsigned long long)warmup_rx);
	return 0;
}

static int znpb_dbg_woe_ctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, znpb_dbg_woe_ctl_show, inode->i_private);
}

static void znpb_pack_mac48(u32 hi32, u32 lo16, u8 out_mac[6])
{
	out_mac[0] = (u8)((hi32 >> 24) & 0xffU);
	out_mac[1] = (u8)((hi32 >> 16) & 0xffU);
	out_mac[2] = (u8)((hi32 >> 8) & 0xffU);
	out_mac[3] = (u8)(hi32 & 0xffU);
	out_mac[4] = (u8)((lo16 >> 8) & 0xffU);
	out_mac[5] = (u8)(lo16 & 0xffU);
}

static ssize_t znpb_dbg_woe_ctl_write(struct file *file,
				      const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct seq_file *seq = file->private_data;
	struct znpb_priv *priv = seq ? seq->private : NULL;
	struct znpb_woe_cmd_scratch *sc;
	const struct znpb_parsed_sdt *sdt;
	struct nnp_woe_zcam_mgr *mgr;
	struct znpb_acl_hw_ctx hw_ctx;
	u32 mac_hi = 0U, mac_lo = 0U, vid = 0U, vport = 0U, auth = 0U;
	u32 use_dscp = 0U, def_tid = 0U, wcid = 0U, ba_mask = 0U;
	u32 bss_idx = 0U, plcr_en = 0U, meter = 0U;
	size_t n;
	int ret;

	if (!priv)
		return -ENODEV;
	if (count == 0 || count >= sizeof(sc->kbuf))
		return -EINVAL;
	sc = kzalloc(sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;
	if (copy_from_user(sc->kbuf, ubuf, count)) {
		kfree(sc);
		return -EFAULT;
	}
	sc->kbuf[count] = '\0';
	n = strcspn(sc->kbuf, "\r\n");
	sc->kbuf[n] = '\0';

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);
	sdt = znpb_find_manifest_sdt(priv, NNP_SDT12_WOE_STA_NO);
	if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ZCAM_HASH ||
	    sdt->key_bytes != 8U || sdt->row_bytes != 16U) {
		ret = -ENOENT;
		goto out_unlock;
	}
	mgr = znpb_ensure_woe_mgr_locked(priv, sdt->zcam_tid);
	if (!mgr) {
		ret = -ENOMEM;
		goto out_unlock;
	}
	hw_ctx.priv = priv;
	hw_ctx.sdt = sdt;

	if (strcmp(sc->kbuf, "flush") == 0) {
		(void)nnp_woe_mgr_flush_all(mgr, znpb_woe_zcam_hw_write_cb,
					    &hw_ctx);
		ret = 0;
	} else if (sscanf(sc->kbuf,
			  "add %x %x %u %u %u %u %u %u %x %u %u %u",
			  &mac_hi, &mac_lo, &vid, &vport, &auth, &use_dscp,
			  &def_tid, &wcid, &ba_mask, &bss_idx, &plcr_en,
			  &meter) == 12) {
		znpb_pack_mac48(mac_hi, mac_lo, sc->spec.sta_dmac);
		sc->spec.bss_vid12 = (u16)vid;
		sc->spec.woe_vport = (u8)vport;
		sc->spec.sta_authorized_8021x = (u8)auth;
		sc->spec.use_dscp_wmm_tid = (u8)use_dscp;
		sc->spec.default_tid3 = (u8)def_tid;
		sc->spec.wcid12 = (u16)wcid;
		sc->spec.ba_active_tids_mask8 = (u8)ba_mask;
		sc->spec.bss_idx8 = (u8)bss_idx;
		sc->spec.plcr_enable = (u8)plcr_en;
		sc->spec.plcr_meter_id12 = (u16)meter;
		ret = nnp_woe_mgr_upsert(mgr, &sc->spec,
					 znpb_woe_zcam_hw_write_cb, &hw_ctx,
					 NULL, NULL);
	} else if (sscanf(sc->kbuf, "ba_mask %x %x %u %x",
			  &mac_hi, &mac_lo, &vid, &ba_mask) == 4) {
		znpb_pack_mac48(mac_hi, mac_lo, sc->spec.sta_dmac);
		ret = nnp_woe_mgr_update_ba_mask(mgr, sc->spec.sta_dmac,
						 (u16)vid, (u8)ba_mask,
						 znpb_woe_zcam_hw_write_cb,
						 &hw_ctx);
	} else if (sscanf(sc->kbuf, "del %x %x %u",
			  &mac_hi, &mac_lo, &vid) == 3) {
		znpb_pack_mac48(mac_hi, mac_lo, sc->spec.sta_dmac);
		ret = nnp_woe_mgr_delete(mgr, sc->spec.sta_dmac, (u16)vid,
					 znpb_woe_zcam_hw_write_cb, &hw_ctx);
	} else {
		ret = -EINVAL;
	}

out_unlock:
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	kfree(sc);
	if (ret)
		return ret;
	*ppos += count;
	return (ssize_t)count;
}

static const struct file_operations znpb_dbg_woe_ctl_fops = {
	.owner   = THIS_MODULE,
	.open    = znpb_dbg_woe_ctl_open,
	.read    = seq_read,
	.write   = znpb_dbg_woe_ctl_write,
	.llseek  = seq_lseek,
	.release = single_release,
};

void znpb_debugfs_init(struct znpb_priv *priv)
{
	priv->dbg_dir = debugfs_create_dir("zte-npu-native", NULL);
	if (IS_ERR_OR_NULL(priv->dbg_dir)) {
		priv->dbg_dir = NULL;
		return;
	}
	debugfs_create_file("hw-dump", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_hwdump_fops);
	debugfs_create_file("nnp_slots", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_nnp_slots_fops);
	debugfs_create_file("nnp_caps", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_nnp_caps_fops);
	debugfs_create_file("sdt_dump", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_sdt_dump_fops);
	debugfs_create_file("base_ctl", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_base_ctl_fops);
	debugfs_create_file("nnp_ctl", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_nnp_ctl_fops);
	debugfs_create_file("me_stats", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_me_stats_fops);
	debugfs_create_file("ft_state", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_ft_state_fops);
	debugfs_create_file("ft_stats", 0400, priv->dbg_dir, priv,
			    &znpb_dbg_ft_state_fops);
	debugfs_create_file("ft_ctl", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_ft_ctl_fops);
	debugfs_create_file("nh_redir", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_nh_redir_fops);
	debugfs_create_file("tm_ctl", 0600, priv->dbg_dir, priv, &znpb_dbg_tm_ctl_fops);
	debugfs_create_file("acl_ctl", 0600, priv->dbg_dir, priv, &znpb_dbg_acl_ctl_fops);
	debugfs_create_file("sqm_ctl", 0600, priv->dbg_dir, priv, &znpb_dbg_sqm_ctl_fops);
	debugfs_create_file("woe_ctl", 0600, priv->dbg_dir, priv, &znpb_dbg_woe_ctl_fops);
	debugfs_create_file("sdt_write", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_sdt_write_fops);
	debugfs_create_file("sandbox_ctl", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_sandbox_fops);
	debugfs_create_file("iram_probe", 0200, priv->dbg_dir, priv,
			    &znpb_dbg_iram_probe_fops);
}

void znpb_debugfs_remove(struct znpb_priv *priv)
{
	debugfs_remove_recursive(priv->dbg_dir);
	priv->dbg_dir = NULL;
}
#else
void znpb_debugfs_init(struct znpb_priv *priv) {}
void znpb_debugfs_remove(struct znpb_priv *priv) {}
#endif

/*
 * W3-G32 (`FG-W3-032c`): Production `ethtool -i` & `ethtool -S` Diagnostics
 * for both primary XMAC (`lan1`) and SG350H GE subports (`lan2..lan4`).
 * Strictly < 512B stack frame and strict `datapath_lock -> np_ind_lock` order.
 */
static const char znpb_ethtool_stat_names[][ETH_GSTRING_LEN] = {
	"mac_tx_frames",
	"mac_tx_octets",
	"mac_rx_frames",
	"mac_rx_octets",
	"idm_rx_packets_ok",
	"idm_rx_desc_hits",
	"idm_rx_desc_misses",
	"idm_rx_runt_drops",
	"idm_rx_wiretap_frames",
	"idm_tx_packets_ok",
	"idm_tx_xmit_calls",
	"ppu_me_out_eop_total",
	"bmu_free_buffers",
	"nnp_loaded_mods",
	"nnp_reload_gen",
	"ft_active_v4",
	"ft_active_v6",
	"ft_active_nh",
	"ft_zcam_collisions",
	"ft_port_flushes",
	"ft_cap_flushes",
	"idm_rx_hw_csum_ok",
	"idm_tx_hw_csum_ok",
	"idm_tx_sw_csum_fallback",
};

#define ZNPB_ETHTOOL_STATS_LEN ARRAY_SIZE(znpb_ethtool_stat_names)

static void znpb_ethtool_get_drvinfo(struct net_device *ndev,
				     struct ethtool_drvinfo *info)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;

	strscpy(info->driver, "zte-npu-native", sizeof(info->driver));
	strscpy(info->version, "3.0.0-nnp", sizeof(info->version));
	/* FG-W3-033a: Serialize `profile_prefix` read against concurrent `load_base` hot-swap */
	mutex_lock(&priv->np_ind_lock);
	scnprintf(info->fw_version, sizeof(info->fw_version),
		  "%.18s#%u",
		  priv->nnp_rt.base_loaded ?
		  priv->nnp_rt.base_hdr.profile_prefix : "nnp",
		  priv->reload_generation);
	mutex_unlock(&priv->np_ind_lock);
	strscpy(info->bus_info, dev_name(priv->dev), sizeof(info->bus_info));
}

static int znpb_ethtool_get_sset_count(struct net_device *ndev, int sset)
{
	if (sset == ETH_SS_STATS)
		return ZNPB_ETHTOOL_STATS_LEN;
	return -EOPNOTSUPP;
}

static void znpb_ethtool_get_strings(struct net_device *ndev, u32 sset,
				     u8 *data)
{
	if (sset == ETH_SS_STATS)
		memcpy(data, znpb_ethtool_stat_names,
		       sizeof(znpb_ethtool_stat_names));
}

static void znpb_ethtool_get_stats(struct net_device *ndev,
				   struct ethtool_stats *stats, u64 *data)
{
	struct znpb_netdev_priv *np = netdev_priv(ndev);
	struct znpb_priv *priv = np->core;
	struct znpb_ft_telemetry ft;
	u64 me_eop_sum = 0ULL;
	u32 agclk, me;

	znpb_flow_offload_read_telemetry(priv, &ft);

	mutex_lock(&priv->np_ind_lock);
	if (np->is_primary_xmac) {
		void __iomem *xm = priv->nppt_base +
			(priv->primary_xmac_idx == 0U ? ZNPB_XMAC0_BASE :
							ZNPB_XMAC1_BASE);
		data[0] = readl(xm + ZNPB_XMAC_MMC_TX_FRAMES);
		data[1] = readl(xm + ZNPB_XMAC_MMC_TX_OCTETS);
		data[2] = readl(xm + ZNPB_XMAC_MMC_RX_FRAMES);
		data[3] = readl(xm + ZNPB_XMAC_MMC_RX_OCTETS);
	} else {
		void __iomem *sm = priv->nppt_base + ZNPB_SMAC_BASE(np->mac_idx);

		data[0] = readl(sm + ZNPB_SMAC_MMC_TX_FRAMES);
		data[1] = readl(sm + ZNPB_SMAC_MMC_TX_OCTETS);
		data[2] = readl(sm + ZNPB_SMAC_MMC_RX_FRAMES);
		data[3] = readl(sm + ZNPB_SMAC_MMC_RX_OCTETS);
	}

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	for (me = 0U; me < 8U; ++me) {
		void __iomem *mb = priv->pps_base + ZNPB_PPU_ME_CNT_BASE +
				   8U * me;
		u32 lo = readl(mb + 0x140U);
		u32 hi = readl(mb + 0x144U);

		me_eop_sum += ((u64)hi << 32) | (u64)lo;
	}
	znpb_pps_agclk_put(priv, agclk);

	data[4]  = READ_ONCE(priv->rx_packets_ok);
	data[5]  = READ_ONCE(priv->rx_desc_hits);
	data[6]  = READ_ONCE(priv->rx_desc_misses);
	data[7]  = READ_ONCE(priv->rx_runt_drops);
	data[8]  = READ_ONCE(priv->rx_wiretap_frames);
	data[9]  = READ_ONCE(priv->tx_packets_ok);
	data[10] = READ_ONCE(priv->tx_xmit_calls);
	data[11] = me_eop_sum;
	data[12] = readl(priv->nppt_base + ZNPB_BMU_BPPE_CNT) & 0x3fffU;
	data[13] = priv->nnp_rt.loaded_mod_count;
	data[14] = priv->reload_generation;
	mutex_unlock(&priv->np_ind_lock);

	data[15] = ft.active_v4;
	data[16] = ft.active_v6;
	data[17] = ft.active_nh;
	data[18] = ft.collisions;
	data[19] = ft.port_flushes;
	data[20] = ft.cap_flushes;
	data[21] = READ_ONCE(priv->rx_hw_csum_ok);
	data[22] = READ_ONCE(priv->tx_hw_csum_ok);
	data[23] = READ_ONCE(priv->tx_sw_csum_fallback);
}

const struct ethtool_ops znpb_ethtool_ops = {
	.get_drvinfo = znpb_ethtool_get_drvinfo,
	.get_link = ethtool_op_get_link,
	.get_sset_count = znpb_ethtool_get_sset_count,
	.get_strings = znpb_ethtool_get_strings,
	.get_ethtool_stats = znpb_ethtool_get_stats,
};
