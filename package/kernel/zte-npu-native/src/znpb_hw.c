// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scheme B Silicon-Exact Hardware Initialization, Refcounted Auto-Gate Locking,
 * 59-bit PPU 4-Slot Loader + BIT(12) Readback Verifier (including Scrub FG-059),
 * Staging-Safe 59-bit/Trailer Pre-Flight Validator + Full DUP/SPA Clear (FG-060),
 * Multi-Port ROUTE_CLK Mux & 18-Register Scaled SMCT Watermarks (FG-061),
 * SMAC Runt-Mask Fix (FG-062), SMMU0 Reverse-RDATA, Two-Phase BIT(7) SE-DDR
 * Atomic Writer (16B/32B/64B), <512B Stack Frames (FG-054), and Live Hot-Swap.
 */
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/unaligned.h>
#include "znpb_drv.h"
#include "nnp_flow_table.h"

u32 znpb_crc32_ieee_bytes(const u8 *buf, size_t len)
{
	u32 crc = 0xffffffffU;
	size_t i;
	unsigned int b;

	for (i = 0; i < len; ++i) {
		crc ^= (u32)buf[i];
		for (b = 0; b < 8U; ++b) {
			if (crc & 1U)
				crc = (crc >> 1U) ^ 0xedb88320U;
			else
				crc >>= 1U;
		}
	}
	return ~crc;
}

u32 znpb_crc32_words59(const u64 *words, size_t count)
{
	u32 crc = 0xffffffffU;
	size_t i;
	unsigned int byte_i, bit;

	for (i = 0; i < count; ++i) {
		u64 w = words[i] & ZNPB_PPU_VALID_59BIT_MASK;

		for (byte_i = 0; byte_i < 8U; ++byte_i) {
			u8 b = (u8)((w >> (56U - 8U * byte_i)) & 0xffU);

			crc ^= (u32)b;
			for (bit = 0; bit < 8U; ++bit) {
				if (crc & 1U)
					crc = (crc >> 1U) ^ 0xedb88320U;
				else
					crc >>= 1U;
			}
		}
	}
	return ~crc;
}

/* Closed-form algebraic top-80 hardware micro-vector generator (FG-017: 0 OEM bytes!) */
void znpb_synthesize_tail80(u64 out_tail[ZNPB_TAIL80_SLOTS])
{
	u64 k, d;

	for (k = 0; k < 32ULL; ++k)
		out_tail[k] = 0x0098000018000007ULL + (k << 44) + (k << 20);
	for (k = 0; k < 32ULL; ++k)
		out_tail[32ULL + k] = 0x02fa000800000007ULL + (k << 44) + (k << 36);
	out_tail[64] = 0x0094000000000001ULL;
	out_tail[65] = 0x0088000000000000ULL;
	for (d = 0; d < 14ULL; ++d)
		out_tail[66ULL + d] = ZNPB_PPU_INST_IDLE + (d << 5);
}

void znpb_gate_refs_reset(struct znpb_priv *priv)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->gate_lock, flags);
	memset(priv->nppt_gate_ref, 0, sizeof(priv->nppt_gate_ref));
	memset(priv->pps_agclk_ref, 0, sizeof(priv->pps_agclk_ref));
	spin_unlock_irqrestore(&priv->gate_lock, flags);
}

static u32 znpb_gate_acquire_locked(void __iomem *reg, u16 refs[32], u32 mask)
{
	u32 cur = readl(reg);
	u32 acquired = 0, clear_mask = 0;
	unsigned int b;

	for (b = 0; b < 32U; ++b) {
		u32 bit = BIT(b);

		if (!(mask & bit))
			continue;
		if (refs[b] == 0U && !(cur & bit))
			continue;
		if (refs[b]++ == 0U)
			clear_mask |= bit;
		acquired |= bit;
	}
	if (clear_mask)
		writel(cur & ~clear_mask, reg);
	return acquired;
}

static void znpb_gate_release_locked(void __iomem *reg, u16 refs[32],
				     u32 acquired)
{
	u32 set_mask = 0;
	unsigned int b;

	if (!acquired)
		return;
	for (b = 0; b < 32U; ++b) {
		u32 bit = BIT(b);

		if (!(acquired & bit))
			continue;
		if (WARN_ON_ONCE(refs[b] == 0U))
			continue;
		if (--refs[b] == 0U)
			set_mask |= bit;
	}
	if (set_mask)
		writel(readl(reg) | set_mask, reg);
}

u32 znpb_nppt_gate_get(struct znpb_priv *priv, u32 mask)
{
	unsigned long flags;
	u32 acq;

	spin_lock_irqsave(&priv->gate_lock, flags);
	acq = znpb_gate_acquire_locked(priv->nppt_base + ZNPB_NPPT_AUTO_GATE,
				       priv->nppt_gate_ref, mask);
	spin_unlock_irqrestore(&priv->gate_lock, flags);
	return acq;
}

void znpb_nppt_gate_put(struct znpb_priv *priv, u32 acquired)
{
	unsigned long flags;

	if (!acquired)
		return;
	spin_lock_irqsave(&priv->gate_lock, flags);
	znpb_gate_release_locked(priv->nppt_base + ZNPB_NPPT_AUTO_GATE,
				 priv->nppt_gate_ref, acquired);
	spin_unlock_irqrestore(&priv->gate_lock, flags);
}

u32 znpb_pps_agclk_get(struct znpb_priv *priv, u32 mask)
{
	unsigned long flags;
	u32 acq;

	if (priv->is_zx279132)
		mask &= ~ZNPB_PPS_AGCLK_132_SKIP_MASK;
	spin_lock_irqsave(&priv->gate_lock, flags);
	acq = znpb_gate_acquire_locked(priv->pps_base + ZNPB_PPS_AGCLK_CFG,
				       priv->pps_agclk_ref, mask);
	spin_unlock_irqrestore(&priv->gate_lock, flags);
	return acq;
}

void znpb_pps_agclk_put(struct znpb_priv *priv, u32 acquired)
{
	unsigned long flags;

	if (!acquired)
		return;
	spin_lock_irqsave(&priv->gate_lock, flags);
	znpb_gate_release_locked(priv->pps_base + ZNPB_PPS_AGCLK_CFG,
				 priv->pps_agclk_ref, acquired);
	spin_unlock_irqrestore(&priv->gate_lock, flags);
}

static int znpb_ppu_inst_write_raw4(struct znpb_priv *priv, u32 pc,
				    const u64 inst[4])
{
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	u32 val;
	unsigned int i;
	int ret;

	if ((pc & 3U) || pc + 4U > max_pc)
		return -ERANGE;
	for (i = 0; i < 4U; ++i) {
		if (inst[i] & ~ZNPB_PPU_VALID_59BIT_MASK)
			return -EINVAL;
	}

	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_PPU_CLUSTER_RDY,
					val, val & BIT(0), 1, 1000);
	if (ret)
		return ret;

	for (i = 0; i < 4U; ++i) {
		u32 lo = lower_32_bits(inst[i]);
		u32 hi = upper_32_bits(inst[i]) & ZNPB_PPU_CLUSTER_HI_MASK;
		u32 cur_hi = readl(priv->pps_base + ZNPB_PPU_CLUSTER_INST_HI + 8U * i);

		writel(lo, priv->pps_base + ZNPB_PPU_CLUSTER_INST_LO + 8U * i);
		writel((cur_hi & ~ZNPB_PPU_CLUSTER_HI_MASK) | hi,
		       priv->pps_base + ZNPB_PPU_CLUSTER_INST_HI + 8U * i);
	}

	val = readl(priv->pps_base + ZNPB_PPU_CLUSTER_PC);
	writel((val & ~ZNPB_PPU_CLUSTER_PC_MASK) | (pc >> 2),
	       priv->pps_base + ZNPB_PPU_CLUSTER_PC);

	/* CP-DBG-05a: Poll PPU_CLUSTER_RDY (0x090d04), NEVER PPU_CLUSTER_PC! */
	return readl_poll_timeout_atomic(priv->pps_base + ZNPB_PPU_CLUSTER_RDY,
					 val, val & BIT(0), 1, 1000);
}

int znpb_ppu_read_block4(struct znpb_priv *priv, u32 pc, u64 out_inst[4])
{
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	u32 val;
	unsigned int i;
	int ret;

	if ((pc & 3U) || pc + 4U > max_pc)
		return -ERANGE;

	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_PPU_CLUSTER_RDY,
					val, val & BIT(0), 1, 1000);
	if (ret)
		return ret;

	val = readl(priv->pps_base + ZNPB_PPU_CLUSTER_PC);
	writel((val & ~ZNPB_PPU_CLUSTER_PC_MASK) | ZNPB_PPU_CLUSTER_PC_READ |
	       (pc >> 2), priv->pps_base + ZNPB_PPU_CLUSTER_PC);

	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_PPU_CLUSTER_RDY,
					val, val & BIT(0), 1, 1000);
	if (ret)
		return ret;

	for (i = 0; i < 4U; ++i) {
		u32 hi = readl(priv->pps_base + ZNPB_PPU_CLUSTER_RDATA_HI + 8U * i) &
			 ZNPB_PPU_CLUSTER_HI_MASK;
		u32 lo = readl(priv->pps_base + ZNPB_PPU_CLUSTER_RDATA_LO + 8U * i);

		out_inst[i] = ((u64)hi << 32) | (u64)lo;
	}
	return 0;
}

int znpb_ppu_write_block4_verified(struct znpb_priv *priv, u32 pc,
				   const u64 inst[4])
{
	u64 readback[4];
	unsigned int i;
	int ret;

	ret = znpb_ppu_inst_write_raw4(priv, pc, inst);
	if (ret)
		return ret;
	ret = znpb_ppu_read_block4(priv, pc, readback);
	if (ret)
		return ret;
	for (i = 0; i < 4U; ++i) {
		if ((readback[i] & ZNPB_PPU_VALID_59BIT_MASK) !=
		    (inst[i] & ZNPB_PPU_VALID_59BIT_MASK)) {
			dev_err(priv->dev,
				"PPU BIT(12) verify mismatch at PC %u: wrote %#018llx read %#018llx\n",
				pc + i, inst[i], readback[i]);
			return -EIO;
		}
	}
	return 0;
}

/*
 * FG-059: Scrub `[start_pc, start_pc + count)` to `ZNPB_PPU_INST_IDLE` with
 * mandatory `BIT(12)` readback verification on every 4-slot cluster so zero
 * phantom instructions from an earlier firmware can survive hot-swap or probe cleanup!
 */
int znpb_ppu_scrub_idle_range(struct znpb_priv *priv, u32 start_pc, u32 count)
{
	static const u64 idle4[4] = {
		ZNPB_PPU_INST_IDLE, ZNPB_PPU_INST_IDLE,
		ZNPB_PPU_INST_IDLE, ZNPB_PPU_INST_IDLE,
	};
	u32 off;
	int ret;

	if ((start_pc & 3U) || (count & 3U))
		return -EINVAL;
	for (off = 0; off < count; off += 4U) {
		ret = znpb_ppu_write_block4_verified(priv, start_pc + off, idle4);
		if (ret)
			return ret;
	}
	return 0;
}

int znpb_spa_indirect_read(struct znpb_priv *priv, u32 mem_id, u32 addr,
			   u32 *out_val)
{
	u32 gate, reg, status;
	int ret;

	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SPA);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_SPA_IND_STATUS,
					status, status & BIT(0), 1, 1000);
	if (ret)
		goto out;
	reg = readl(priv->nppt_base + ZNPB_SPA_IND_CMD);
	writel((reg & ~GENMASK(27, 0)) | BIT(27) | ((mem_id & 0x7fU) << 20) |
	       (addr & 0xfffffU), priv->nppt_base + ZNPB_SPA_IND_CMD);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_SPA_IND_STATUS,
					status, status & BIT(0), 1, 1000);
	if (!ret)
		*out_val = readl(priv->nppt_base + ZNPB_SPA_IND_DATA);
out:
	znpb_nppt_gate_put(priv, gate);
	return ret;
}

int znpb_spa_indirect_write(struct znpb_priv *priv, u32 mem_id, u32 addr,
			    u32 val)
{
	u32 gate, reg, status;
	int ret;

	if (mem_id == ZNPB_SPA_RESERVED_MEM_ID)
		return -EPERM;

	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SPA);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_SPA_IND_STATUS,
					status, status & BIT(0), 1, 1000);
	if (ret)
		goto out;
	reg = readl(priv->nppt_base + ZNPB_SPA_IND_CMD);
	writel((reg & ~GENMASK(27, 0)) | ((mem_id & 0x7fU) << 20) |
	       (addr & 0xfffffU), priv->nppt_base + ZNPB_SPA_IND_CMD);
	writel(val, priv->nppt_base + ZNPB_SPA_IND_DATA);
out:
	znpb_nppt_gate_put(priv, gate);
	return ret;
}

int znpb_smmu0_write(struct znpb_priv *priv, u32 addr_ind, const u32 *data,
		     unsigned int words, u32 cmd)
{
	u32 agclk, status, reg;
	int i, ret;

	if (!words || words > 4U)
		return -EINVAL;
	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_SMMU0);
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SMMU0_RAM_DONE,
					status, status & ZNPB_SMMU0_RAM_MASK,
					1, 1000);
	if (ret)
		goto out;
	reg = readl(priv->pps_base + ZNPB_SMMU0_ADDR);
	writel((reg & ~ZNPB_SMMU0_ADDR_MASK) | (addr_ind & ZNPB_SMMU0_ADDR_MASK),
	       priv->pps_base + ZNPB_SMMU0_ADDR);
	for (i = (int)words - 1; i >= 0; --i)
		writel(data[i], priv->pps_base + ZNPB_SMMU0_WDATA + 4U * (u32)i);
	reg = readl(priv->pps_base + ZNPB_SMMU0_CMD);
	writel((reg & ~ZNPB_SMMU0_CMD_MASK) | (cmd & ZNPB_SMMU0_CMD_MASK),
	       priv->pps_base + ZNPB_SMMU0_CMD);
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SMMU0_RAM_DONE,
					status, status & ZNPB_SMMU0_RAM_MASK,
					1, 1000);
out:
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

int znpb_smmu0_read_reversed(struct znpb_priv *priv, u32 addr_ind, u32 data[4],
			     u32 cmd)
{
	u32 agclk, status, reg;
	unsigned int i;
	int ret;

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_SMMU0);
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SMMU0_RAM_DONE,
					status, status & ZNPB_SMMU0_RAM_MASK,
					1, 1000);
	if (ret)
		goto out;
	reg = readl(priv->pps_base + ZNPB_SMMU0_ADDR);
	writel((reg & ~ZNPB_SMMU0_ADDR_MASK) | (addr_ind & ZNPB_SMMU0_ADDR_MASK),
	       priv->pps_base + ZNPB_SMMU0_ADDR);
	reg = readl(priv->pps_base + ZNPB_SMMU0_CMD);
	writel((reg & ~ZNPB_SMMU0_CMD_MASK) | (cmd & ZNPB_SMMU0_CMD_MASK),
	       priv->pps_base + ZNPB_SMMU0_CMD);
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SMMU0_RAM_DONE,
					status, status & ZNPB_SMMU0_RAM_MASK,
					1, 1000);
	if (!ret) {
		for (i = 0; i < 4U; ++i)
			data[i] = readl(priv->pps_base + ZNPB_SMMU0_RDATA +
					4U * (3U - i));
	}
out:
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

static int znpb_se_parser_write(struct znpb_priv *priv, u16 cmd,
				const u32 *data, unsigned int words)
{
	u32 agclk, status, reg;
	unsigned int type = (cmd >> 9) & 7U;
	unsigned int i;
	int ret;

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_SE_PARSER);
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SE_PARSER_STATUS,
					status, status & BIT(type), 1, 1000);
	if (ret)
		goto out;
	for (i = 0; i < words; ++i)
		writel(data[i], priv->pps_base + ZNPB_SE_PARSER_WDATA + 4U * i);
	reg = readl(priv->pps_base + ZNPB_SE_PARSER_CMD);
	writel((reg & ~0xffffU) | (u32)cmd,
	       priv->pps_base + ZNPB_SE_PARSER_CMD);
out:
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}


static u16 znpb_zcam_crc16_rev49(const u8 in[49], u16 poly)
{
	u16 crc = 0U;
	int i, b;

	for (i = 48; i >= 0; --i) {
		crc ^= (u16)in[i] << 8;
		for (b = 0; b < 8; ++b)
			crc = (crc & 0x8000U) ? (u16)((crc << 1) ^ poly) :
						(u16)(crc << 1);
	}
	return crc;
}

int znpb_zcam_write_entry_slot(struct znpb_priv *priv,
			       const struct znpb_parsed_sdt *sdt,
			       u8 zblock, u8 zcell, u8 zaddr,
			       const u8 *key, const u8 *resp, bool valid)
{
	u8 cell[64];
	u32 cell_bytes, cell_words, wmask, cmd, agclk, rdy, w;
	int ret;

	memset(cell, 0, sizeof(cell));

	if (!sdt || sdt->storage_kind != ZNPB_STORAGE_ZCAM_HASH ||
	    sdt->zcam_width < 1U || sdt->zcam_width > 3U ||
	    sdt->key_bytes == 0U || sdt->key_bytes > 48U ||
	    zblock >= 4U || zcell >= (priv->is_zx279132 ? 4U : 5U))
		return -EINVAL;

	cell_bytes = 16U << (sdt->zcam_width - 1U);
	if ((u32)sdt->key_bytes + (u32)sdt->row_bytes + 1U > cell_bytes)
		return -EINVAL;

	if (valid) {
		u32 rem = cell_bytes - (u32)sdt->key_bytes;
		u32 rwords = (u32)sdt->row_bytes >> 2;

		/*
		 * FG-107 & FG-W3-040: Silicon ZCAM HIT clears word0[31] = 0!
		 * Hard-reject any LE32 response row with `resp[3] & 0x80 != 0`
		 * before touching `PPS+0x50008..0x50047`.
		 */
		if (!resp || sdt->row_bytes < 4U || (resp[3] & 0x80U) != 0U)
			return -EINVAL;

		cell[cell_bytes - 1U] = (u8)(0x80U |
					     ((sdt->zcam_width & 3U) << 5) |
					     (sdt->zcam_tid & 0x1fU));
		memcpy(&cell[rem - 1U], key, sdt->key_bytes);
		for (w = 0U; w < rwords; ++w) {
			u32 pos;

			if (rem < 5U + 4U * w)
				break;
			pos = rem - 5U - 4U * w;
			put_unaligned_le32(get_unaligned_le32(resp + 4U * w),
					   &cell[pos]);
		}
	}

	cell_words = cell_bytes >> 2;
	wmask = (1U << (cell_bytes >> 4)) - 1U;
	/*
	 * CP-DBG-05b / FG-V2-W1-069: ZX279132 SE_ALG_WR_CMD uses 2-bit zcell[9:8]
	 * & zblock[11:10] (BIT(12)=is_zreg MUST stay 0), whereas ZX279133 uses
	 * 3-bit zcell[10:8] & zblock[12:11].
	 */
	if (priv->is_zx279132) {
		cmd = (u32)zaddr | (((u32)zcell & 3U) << 8) |
		      (((u32)zblock & 3U) << 10) | (wmask << 16);
	} else {
		cmd = (u32)zaddr | (((u32)zblock >> 1) << 12) |
		      (((u32)zblock & 1U) << 11) | (((u32)zcell & 7U) << 8) |
		      (wmask << 16);
	}
	agclk = znpb_pps_agclk_get(priv, BIT(2));

	ret = readl_poll_timeout_atomic(priv->pps_base + 0x50000U,
					rdy, rdy & BIT(0), 1, 1000);
	if (ret)
		goto out_gate;

	for (w = 0U; w < cell_words; ++w)
		writel(get_unaligned_le32(&cell[4U * w]),
		       priv->pps_base + 0x50008U + 4U * w);
	writel(cmd, priv->pps_base + 0x50004U);

	ret = readl_poll_timeout_atomic(priv->pps_base + 0x50000U,
					rdy, rdy & BIT(0), 1, 1000);
	if (ret)
		goto out_gate;

	/*
	 * Silicon ZCAM readback (verified against OEM zx279133_zcam_access):
	 *   1. CMD_READ (BIT(31)) must include identical (zblock, zcell, zaddr, wmask).
	 *   2. Logical word w sits in descending readback regs:
	 *      PPS+0x50050 + 4 * (15 - w) == PPS+0x5008c - 4 * w.
	 */
	writel(0x80000000U | cmd, priv->pps_base + 0x50004U);
	ret = readl_poll_timeout_atomic(priv->pps_base + 0x50000U,
					rdy, rdy & BIT(0), 1, 1000);
	if (ret)
		goto out_gate;

	for (w = 0U; w < cell_words; ++w) {
		if (readl(priv->pps_base + 0x5008cU - 4U * w) !=
		    get_unaligned_le32(&cell[4U * w])) {
			ret = -EIO;
			goto out_gate;
		}
	}
	ret = 0;
out_gate:
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

int znpb_zcam_write_entry(struct znpb_priv *priv,
			  const struct znpb_parsed_sdt *sdt,
			  const u8 *key, const u8 *resp, bool valid)
{
	u8 hash_in[49];
	u16 crc;

	if (!sdt || !key || sdt->key_bytes == 0U || sdt->key_bytes > 48U)
		return -EINVAL;
	memset(hash_in, 0, sizeof(hash_in));
	hash_in[0] = sdt->zcam_tid;
	memcpy(&hash_in[1], key, sdt->key_bytes);
	crc = znpb_zcam_crc16_rev49(hash_in, 0x1021U);
	return znpb_zcam_write_entry_slot(priv, sdt, 0U, 0U, (u8)(crc & 0xffU),
					  key, resp, valid);
}

/*
 * FG-091 Silicon SMMU0 128-bit ERAM Block Writer & Verifier:
 *   1. `SMMU0_ADDR (0x48008)` for `CMD_WRITE (0x8c000000)` and `CMD_READ (0x0c000000)`
 *      takes bit-address `blk_addr << 7` (`zx279133-np.c:597, 902, 1951`).
 *   2. SMMU0 maps `w[3] -> r36`, `w[2] -> r37`, `w[1] -> r38`, `w[0] -> r39`
 *      (`zx279133-np.c:1916`), whereas `znp-schema-b` packs logical LE word 0
 *      (`raw16[0..3]`, including `BIT(31)` hit-valid in `raw16[3] & 0x80`) for `r36`.
 */
int znpb_eram_write_verify_blk16(struct znpb_priv *priv, u32 blk_addr,
				 const u8 raw16[16])
{
	u32 bit_addr = (blk_addr << 7) & ZNPB_SMMU0_ADDR_MASK;
	u32 w[4], rb[4];
	unsigned int k;
	int ret;

	for (k = 0; k < 4U; ++k)
		w[3U - k] = get_unaligned_le32(&raw16[4U * k]);

	ret = znpb_smmu0_write(priv, bit_addr, w, 4U, ZNPB_SMMU0_CMD_WRITE);
	if (ret)
		return ret;
	ret = znpb_smmu0_read_reversed(priv, bit_addr, rb, ZNPB_SMMU0_CMD_READ);
	if (ret)
		return ret;
	for (k = 0; k < 4U; ++k) {
		if (rb[k] != w[k])
			return -EIO;
	}
	return 0;
}

static int znpb_eram_zero_range(struct znpb_priv *priv, u32 base_blk, u32 blks)
{
	static const u32 zero4[4] = { 0U, 0U, 0U, 0U };
	u32 b;
	int ret;

	for (b = 0; b < blks; ++b) {
		ret = znpb_smmu0_write(priv, ((base_blk + b) << 7) &
				       ZNPB_SMMU0_ADDR_MASK,
				       zero4, 4U, ZNPB_SMMU0_CMD_WRITE);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * FG-090 Bare-Metal Silicon ABI 32-Slot Adapter (`[tail_base - 32 .. tail_base)`):
 * Bridges physical ZX279133/ZX279132 SPA/IDM thread context onto `znp-native-cc` ABI
 * with zero firmware `.bin` modification, 100% <= 59-bit words, and 0 1-cycle RAW hazards.
 */
static inline u64 znpb_enc_ld_meta32(u8 dst_spr, u16 byte_off)
{
	u64 addr16 = 0x1800ULL | (((u64)byte_off << 1) & 0x7ffULL);

	return (0x0e0ULL << 51) | (((u64)dst_spr & 0x1fULL) << 46) |
	       (addr16 << 16) | 0x0523ULL;
}

static inline u64 znpb_enc_st_meta32(u8 src_spr, u16 meta_slot)
{
	u64 boff = ((u64)meta_slot & 0x7ffULL) >> 1;

	return (0x0400ULL << 48) | (((u64)src_spr & 0x3fULL) << 35) |
	       ((boff & 0x3ffULL) << 5) | 0x1bULL;
}

static inline u64 znpb_enc_movi(u8 dst, u8 dbit, u8 width, u16 imm16,
				bool clr, u16 cond10)
{
	u16 mask = (width >= 16U) ? 0xffffU : (u16)((1U << width) - 1U);

	return (0x0100ULL << 48) | (((u64)dst & 0x1fULL) << 46) |
	       (((u64)dbit & 0x1fULL) << 41) | (((u64)(imm16 & mask)) << 25) |
	       (clr ? BIT_ULL(15) : 0ULL) | (((u64)cond10 & 0x3ffULL) << 5) |
	       ((u64)(width - 1U) & 0x1fULL);
}

static inline u64 znpb_enc_copy(u8 dst, u8 dbit, u8 src, u8 sbit, u8 width,
				bool clr, u16 cond10)
{
	return (0x0500ULL << 48) | (((u64)dst & 0x1fULL) << 46) |
	       (((u64)dbit & 0x1fULL) << 41) | (((u64)src & 0x3fULL) << 35) |
	       (((u64)sbit & 0x1fULL) << 30) | (clr ? BIT_ULL(15) : 0ULL) |
	       (((u64)cond10 & 0x3ffULL) << 5) | ((u64)(width - 1U) & 0x1fULL);
}

static inline u64 znpb_enc_alu6_add8(u8 dst, u8 dbit, u8 sa, u8 sabit,
				     u8 sb, u8 sbbit)
{
	return (0x0600ULL << 48) | (((u64)dst & 0x1fULL) << 46) |
	       (((u64)dbit & 0x1fULL) << 41) | (((u64)sa & 0x3fULL) << 35) |
	       (((u64)sabit & 0x1fULL) << 30) | (((u64)sb & 0x3fULL) << 24) |
	       (((u64)sbbit & 0x1fULL) << 19) | 0x00e7ULL;
}

static inline u64 znpb_enc_br_uncond(u16 target_pc)
{
	return (0x0108ULL << 48) | (((u64)target_pc & 0xffffULL) << 15) |
	       0x0520ULL;
}


u32 znpb_sandbox_prologue_pc(const struct znpb_priv *priv)
{
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC :
					 ZNPB_ZX279133_MAX_PC;

	return max_pc - ZNPB_TAIL80_SLOTS - ZNPB_SILICON_ADAPTER_SLOTS + 68U;
}

int znpb_sandbox_prologue_arm(struct znpb_priv *priv, u32 port, u32 target_pc)
{
	const u16 c_true = 0x029U;
	u32 pro_pc = znpb_sandbox_prologue_pc(priv);
	u32 agclk;
	u64 blk0[4], blk1[4];
	int ret;

	blk0[0] = znpb_enc_ld_meta32(5U, 20U);
	blk0[1] = znpb_enc_ld_meta32(4U, 52U);
	blk0[2] = znpb_enc_copy(6U, 0U, 5U, 8U, 8U, true, c_true);
	blk0[3] = znpb_enc_movi(3U, 0U, 8U, 14U, true, c_true);

	blk1[0] = znpb_enc_movi(4U, 0U, 6U, (u16)port, false, c_true);
	blk1[1] = znpb_enc_alu6_add8(6U, 16U, 3U, 0U, 6U, 0U);
	blk1[2] = znpb_enc_st_meta32(4U, 0x1868U);
	blk1[3] = znpb_enc_br_uncond((u16)target_pc);

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	ret = znpb_ppu_write_block4_verified(priv, pro_pc, blk0);
	if (!ret)
		ret = znpb_ppu_write_block4_verified(priv, pro_pc + 4U, blk1);
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

int znpb_sandbox_prologue_scrub(struct znpb_priv *priv)
{
	u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	int ret = znpb_ppu_scrub_idle_range(priv, znpb_sandbox_prologue_pc(priv), 8U);

	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

static int znpb_se_plcr_init(struct znpb_priv *priv)
{
	static const struct { u32 addr; u32 val; } seq[] = {
		{ 0x280016U, 3U },
		{ 0x280018U, 62500U },
		{ 0x280015U, 1U },
		{ 0x30000eU, 24U },
		{ 0x300010U, 8000U },
		{ 0x28001fU, 16000U },
		{ 0x280014U, 33000U },
	};
	u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_SE_STAT_PLCR);
	u32 mode3_base = priv->is_zx279132 ? 45056U : 40960U;
	unsigned int i;
	u32 st = 0;

	writel(0x280017U, priv->pps_base + ZNPB_SE_PLCR_ADDR);
	writel(mode3_base, priv->pps_base + ZNPB_SE_PLCR_WDATA);
	writel(1U, priv->pps_base + ZNPB_SE_PLCR_TRIG);

	for (i = 0; i < ARRAY_SIZE(seq); ++i) {
		writel(seq[i].addr, priv->pps_base + ZNPB_SE_PLCR_ADDR);
		writel(seq[i].val, priv->pps_base + ZNPB_SE_PLCR_WDATA);
		writel(1U, priv->pps_base + ZNPB_SE_PLCR_TRIG);
	}
	for (i = 0; i < 20U; ++i) {
		writel(0x30000fU | BIT(31), priv->pps_base + ZNPB_SE_PLCR_ADDR);
		writel(1U, priv->pps_base + ZNPB_SE_PLCR_TRIG);
		st = readl(priv->pps_base + ZNPB_SE_PLCR_RDATA);
		if (st & BIT(0))
			break;
		udelay(5);
	}
	znpb_pps_agclk_put(priv, agclk);
	return (st & BIT(0)) ? 0 : -ETIMEDOUT;
}


static int znpb_ppu_dup_write(struct znpb_priv *priv, u32 idx, u32 val)
{
	u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_REORDER);
	u32 rdy;
	int ret;

	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_PPU_BLOCK_RDY,
					rdy, rdy & BIT(0), 1, 1000);
	if (!ret) {
		writel((readl(priv->pps_base + ZNPB_PPU_BLOCK_DATA) &
			~GENMASK(23, 0)) | (val & GENMASK(23, 0)),
		       priv->pps_base + ZNPB_PPU_BLOCK_DATA);
		writel((readl(priv->pps_base + ZNPB_PPU_BLOCK_INDEX) &
			~GENMASK(6, 0)) | (idx & GENMASK(6, 0)),
		       priv->pps_base + ZNPB_PPU_BLOCK_INDEX);
	}
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}


static u64 znpb_hw_read_pair64(void __iomem *base)
{
	return (u64)readl(base) | ((u64)readl(base + 4U) << 32);
}

int znpb_seed_sdt0_ingress(struct znpb_priv *priv)
{
	u32 i, p;
	u8 nat_bit = priv->hw_flow_offload_en ? BIT(6) : 0U;

	for (i = 0U; i < priv->custom_sdt_count; ++i) {
		const struct znpb_parsed_sdt *s = &priv->custom_sdts[i];

		if (s->sdt_no != 0U || s->row_bytes != 16U)
			continue;
		if (s->storage_kind == ZNPB_STORAGE_ERAM && s->depth > 0U) {
			for (p = 1U; p <= 6U; ++p) {
				u8 seed16[16] = { (u8)(p | nat_bit), 0U, 0U, 0x80U };
				u32 idx = p & (s->depth - 1U);
				int ret = znpb_eram_write_verify_blk16(
					priv, s->base_blk + idx, seed16);

				if (ret)
					return ret;
			}
		} else if (s->storage_kind == ZNPB_STORAGE_ZCAM_HASH &&
			   s->key_bytes == 4U) {
			for (p = 1U; p <= 6U; ++p) {
				u8 key4[4] = { (u8)p, 0U, 0U, 0U };
				u8 seed16[16] = { (u8)(p | nat_bit), 0U, 0U, 0x00U };
				int ret = znpb_zcam_write_entry(priv, s,
								key4, seed16,
								true);

				if (ret)
					return ret;
			}
		}
	}
	return 0;
}

struct znpb_nnp_ops_ctx {
	struct znpb_priv *priv;
	u64 eop_baseline[NNP_HW_ME_COUNT];
	u32 poll_rounds;
};

static int znpb_nnp_cb_quiesce_spa(void *ctx)
{
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	static const u32 zero_node[2] = { 0U, 0U };
	u32 i;

	for (i = 0U; i < 64U; ++i) {
		u32 v = 0U;

		if (i == ZNPB_SPA_RESERVED_MEM_ID)
			continue;
		if (!znpb_spa_indirect_read(priv, i, 0U, &v))
			(void)znpb_spa_indirect_write(priv, i, 0U, v & ~BIT(0));
	}
	if (priv->se_hash_mem) {
		memset_io(priv->se_hash_mem, 0, ZNPB_SE_HASH_REQ_SIZE);
		wmb();
	}
	memset(priv->zcam_tid_next, 0, sizeof(priv->zcam_tid_next));
	memset(priv->custom_sdts, 0, sizeof(priv->custom_sdts));
	priv->custom_sdt_count = 0U;
	writel(2047U, priv->pps_base + ZNPB_SE_PARSER_AGE_DEPTH);
	for (i = 0U; i < ZNPB_MAX_CUSTOM_SDTS; ++i)
		(void)znpb_se_parser_write(priv, (u16)(i | 0x8000U),
					   zero_node, 2U);
	return 0;
}

static int znpb_nnp_cb_write_block4(void *ctx, uint16_t base_pc,
				    const uint64_t words[4])
{
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	int ret = znpb_ppu_write_block4_verified(priv, base_pc, words);

	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

static int znpb_nnp_cb_read_block4(void *ctx, uint16_t base_pc,
				   uint64_t out_words[4])
{
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	int ret = znpb_ppu_read_block4(priv, base_pc, out_words);

	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

static int znpb_nnp_cb_program_sdt(void *ctx, uint8_t sdt_no,
				   uint8_t storage_type, uint8_t key_bytes,
				   uint8_t row_bytes,
				   uint32_t base_blk_or_buckets, uint32_t depth)
{
	static const u32 key_base_tab[4] = { 4U, 1U, 2U, 4U };
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	struct znpb_parsed_sdt *slot = NULL;
	u32 node[2] = { 0U, 0U };
	u32 i;
	int ret;

	u32 eram_blks = 0U;

	if (sdt_no >= ZNPB_MAX_CUSTOM_SDTS || depth == 0U)
		return -EINVAL;
	if (storage_type != ZNPB_STORAGE_ERAM &&
	    storage_type != ZNPB_STORAGE_ZCAM_HASH)
		return -EOPNOTSUPP;
	if (sdt_no >= 2U && sdt_no <= 4U) {
		ret = nnp_ft_validate_sdt_binding(sdt_no, storage_type,
						  key_bytes, row_bytes);
		if (ret)
			return ret;
	}
	if (storage_type == ZNPB_STORAGE_ERAM) {
		if (row_bytes != 16U)
			return -EOPNOTSUPP;
		ret = nnp_ft_validate_eram_region(priv->is_zx279132, row_bytes,
						  base_blk_or_buckets, depth,
						  &eram_blks);
		if (ret)
			return ret;
	} else {
		u32 zneed = (u32)key_bytes + (u32)row_bytes + 1U;

		if (key_bytes == 0U || key_bytes > 48U)
			return -EINVAL;
		if (zneed > 64U)
			return -EMSGSIZE;
	}

	for (i = 0U; i < priv->custom_sdt_count; ++i) {
		if (priv->custom_sdts[i].sdt_no == sdt_no) {
			slot = &priv->custom_sdts[i];
			break;
		}
	}
	if (!slot) {
		if (priv->custom_sdt_count >= ZNPB_MAX_CUSTOM_SDTS)
			return -ENOSPC;
		slot = &priv->custom_sdts[priv->custom_sdt_count++];
	}
	memset(slot, 0, sizeof(*slot));
	slot->sdt_no = sdt_no;
	slot->storage_kind = storage_type;
	slot->key_bytes = key_bytes;
	slot->row_bytes = row_bytes;
	slot->depth = depth;

	if (storage_type == ZNPB_STORAGE_ERAM) {
		u32 blks = eram_blks;

		slot->base_blk = base_blk_or_buckets;
		node[0] = blks << 2;
		node[1] = 0x16000000U | ((base_blk_or_buckets & 0xffffU) << 4);
		slot->node_w0 = node[0];
		slot->node_w1 = node[1];
		ret = znpb_smmu0_write(priv, sdt_no, node, 2U,
				       ZNPB_SMMU0_CMD_SDT_ERAM);
		if (ret)
			return ret;
		ret = znpb_se_parser_write(priv, (u16)(sdt_no | 0x8000U),
					   node, 2U);
		if (ret)
			return ret;
		ret = znpb_eram_zero_range(priv, base_blk_or_buckets, blks);
		if (ret)
			return ret;
		if (sdt_no == 0U && row_bytes == 16U)
			return znpb_seed_sdt0_ingress(priv);
	} else {
		u32 need = (u32)key_bytes + (u32)row_bytes + 1U;
		u32 width_code, rsp_code, key_base, field, tid;

		if (key_bytes == 0U || key_bytes > 48U || need > 64U)
			return -EINVAL;
		width_code = (key_bytes <= 8U && need <= 16U) ? 1U :
			     (key_bytes <= 16U && need <= 32U) ? 2U : 3U;
		rsp_code = (row_bytes >= 32U) ? 3U :
			   (row_bytes > 8U ? 2U :
			   (row_bytes > 4U ? 1U : 0U));
		key_base = key_base_tab[width_code];
		field = ((key_bytes + key_base - 1U) / key_base) & 0xfU;
		if (priv->zcam_tid_next[width_code] >= 32U)
			return -ENOSPC;
		tid = priv->zcam_tid_next[width_code]++;
		slot->zcam_width = (u8)width_code;
		slot->zcam_tid = (u8)tid;
		node[0] = 0U;
		node[1] = 0x30000000U |
			  (((field << 3) | ((tid >> 2) & 7U)) << 16) |
			  ((width_code & 3U) << 23) |
			  (((rsp_code << 4) | ((tid & 3U) << 6)) << 8);
		slot->node_w0 = node[0];
		slot->node_w1 = node[1];
		ret = znpb_se_parser_write(priv, (u16)(sdt_no | 0x8000U),
					   node, 2U);
		if (ret)
			return ret;
		if (sdt_no == 0U && row_bytes == 16U && key_bytes == 4U)
			return znpb_seed_sdt0_ingress(priv);
	}
	return 0;
}

static int znpb_nnp_cb_scrub_sdt(void *ctx, uint8_t sdt_no,
				 uint8_t storage_type, uint8_t row_bytes,
				 uint32_t base_blk_or_buckets, uint32_t depth)
{
	static const u32 zero_node[2] = { 0U, 0U };
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	u32 i;

	if (storage_type == ZNPB_STORAGE_ERAM && depth > 0U &&
	    row_bytes == 16U &&
	    (u64)base_blk_or_buckets + (u64)depth <=
	    (u64)ZNPB_ERAM_LIMIT_BLK) {
		(void)znpb_eram_zero_range(priv, base_blk_or_buckets, depth);
		(void)znpb_smmu0_write(priv, sdt_no, zero_node, 2U,
				       ZNPB_SMMU0_CMD_SDT_ERAM);
	}
	if (sdt_no < ZNPB_MAX_CUSTOM_SDTS)
		(void)znpb_se_parser_write(priv, (u16)(sdt_no | 0x8000U),
					   zero_node, 2U);

	for (i = 0U; i < priv->custom_sdt_count; ++i) {
		if (priv->custom_sdts[i].sdt_no == sdt_no) {
			u32 rem = priv->custom_sdt_count - 1U - i;

			if (rem > 0U)
				memmove(&priv->custom_sdts[i],
					&priv->custom_sdts[i + 1U],
					rem * sizeof(priv->custom_sdts[0]));
			memset(&priv->custom_sdts[priv->custom_sdt_count - 1U],
			       0, sizeof(priv->custom_sdts[0]));
			priv->custom_sdt_count--;
			break;
		}
	}
	return 0;
}

static int znpb_nnp_cb_apply_spa_trailer(void *ctx, const uint8_t *spa_bytes,
					 size_t spa_len, uint16_t chip_id)
{
	static const u32 cpu_pt_ids[4] = { 0U, 1U, 128U, 129U };
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	u32 max_pc = (chip_id == PPU_CHIP_ZX279132) ? ZNPB_ZX279132_MAX_PC :
						      ZNPB_ZX279133_MAX_PC;
	u32 adapter_base = max_pc - ZNPB_TAIL80_SLOTS - ZNPB_SILICON_ADAPTER_SLOTS;
	u32 cpu_tx_pc = adapter_base;
	u32 comp_pc = adapter_base + 8U;
	u32 uni_in_pc = adapter_base + 14U;
	u8 prim_port = priv->primary_hw_port ? priv->primary_hw_port :
					       ZNPB_DEFAULT_PRIMARY_HW_PORT;
	u32 agclk, idx, pkt_idx = 0U;
	const u8 *p = spa_bytes, *end = spa_bytes + spa_len;
	int ret;

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);

	for (idx = 0U; idx < 64U; ++idx) {
		ret = znpb_ppu_dup_write(priv, idx, 0U);
		if (ret)
			goto out_gate;
	}
	if (!priv->is_zx279132) {
		for (idx = 0U; idx < 512U; ++idx) {
			ret = znpb_spa_indirect_write(
				priv, ZNPB_SPA_PKT_TYPE_MEM_ID, idx, 0U);
			if (ret)
				goto out_gate;
		}
	}
	for (idx = 0U; idx < 64U; ++idx) {
		u32 v = 0U;

		if (idx == ZNPB_SPA_RESERVED_MEM_ID)
			continue;
		ret = znpb_spa_indirect_read(priv, idx, 0U, &v);
		if (ret)
			goto out_gate;
		ret = znpb_spa_indirect_write(priv, idx, 0U, v & ~0x00ffffffU);
		if (ret)
			goto out_gate;
	}

	writel(readl(priv->pps_base + ZNPB_PPU_IKEY_AFULL) & ~GENMASK(4, 0),
	       priv->pps_base + ZNPB_PPU_IKEY_AFULL);
	if (!priv->is_zx279132) {
		unsigned int m;

		for (m = 0U; m < ZNPB_PPU_CLUSTER_ME_WORDS; ++m)
			writel(1U, priv->pps_base + ZNPB_PPU_CLUSTER_ME_TABLE + 4U * m);
		writel(1U, priv->pps_base + ZNPB_PPU_PKT_TYPE_DETAIL);
	}

	while (p + 8U <= end) {
		u32 tag = get_unaligned_le32(p);
		u32 val = get_unaligned_le32(p + 4U);

		switch (tag) {
		case NNP_SPA_TAG_DUP: {
			u32 d_ent = val & BIT(23);

			if (val & BIT(23))
				d_ent |= ((val & BIT(22)) ? BIT(22) : 0U) |
					 ((val & 0xffffU) << 6) |
					 ((val >> 16) & 0x3fU);
			ret = znpb_ppu_dup_write(priv, val >> 24, d_ent);
			if (ret)
				goto out_gate;
			p += 8U;
			break;
		}
		case NNP_SPA_TAG_PORT_FLOW: {
			u32 entry = priv->is_zx279132 ? (val >> 21) : (val >> 26);
			bool en = priv->is_zx279132 ? !!(val & BIT(20)) :
						      !!(val & BIT(25));

			if (entry < 64U && entry != ZNPB_SPA_RESERVED_MEM_ID) {
				u32 v = 0U;

				ret = znpb_spa_indirect_read(priv, entry, 0U, &v);
				if (ret)
					goto out_gate;
				v &= ~0x00ffffffU;
				if (en) {
					v |= ((val & 0x3fffU) << 1) | BIT(0);
					if (!priv->is_zx279132) {
						v |= (((val >> 16) & 0x3fU) << 15);
						v |= (((val >> 22) & 0x7U) << 21);
					}
				}
				ret = znpb_spa_indirect_write(priv, entry, 0U, v);
				if (ret)
					goto out_gate;
			}
			p += 8U;
			break;
		}
		case NNP_SPA_TAG_PKT_TYPE:
			if (!priv->is_zx279132) {
				u32 pt_ent = 0U;

				if (pkt_idx >= 512U) {
					ret = -EINVAL;
					goto out_gate;
				}
				if (val & BIT(25)) {
					pt_ent = (val & 0x3fffU) |
						 (((val >> 16) & 0x3fU) << 14) |
						 (((val >> 22) & 0x7U) << 20) |
						 BIT(23);
				}
				ret = znpb_spa_indirect_write(
					priv, ZNPB_SPA_PKT_TYPE_MEM_ID,
					pkt_idx++, pt_ent);
				if (ret)
					goto out_gate;
			}
			p += 8U;
			break;
		case NNP_SPA_TAG_SKIP:
			p += 24U;
			break;
		case NNP_SPA_TAG_VERSION:
			if (p + 16U <= end) {
				priv->fw_ver_major = val;
				priv->fw_ver_minor = get_unaligned_le32(p + 8U);
			}
			p += 16U;
			break;
		default:
			ret = -EILSEQ;
			goto out_gate;
		}
	}

	{
		static const u32 omci_pt_ids[4] = { 256U, 257U, 384U, 385U };
		u32 omci_rx_pc = adapter_base - NNP_PON_OMCI_TRAMPOLINE_SLOTS;
		u32 uni0_pc = adapter_base - NNP_PON_RESERVED_TOP_SLOTS;
		u32 uni_common_pc = adapter_base + 50U;
		u32 spa0 = 0U, spa15 = 0U, spa_prim = 0U, v = 0U;

		if (priv->has_pon_port) {
			u64 omci_w[NNP_PON_OMCI_TRAMPOLINE_SLOTS];
			u64 uni0_w[NNP_PON_UNI0_STUB_SLOTS];

			nnp_pon_synthesize_omci_rx_trampoline12(omci_w);
			ret = nnp_pon_synthesize_uni0_stub8(
				(u16)uni_common_pc, uni0_w);
			if (ret)
				goto out_gate;
			for (idx = 0U; idx < NNP_PON_UNI0_STUB_SLOTS; idx += 4U) {
				ret = znpb_ppu_write_block4_verified(
					priv, uni0_pc + idx, &uni0_w[idx]);
				if (ret)
					goto out_gate;
			}
			for (idx = 0U; idx < NNP_PON_OMCI_TRAMPOLINE_SLOTS;
			     idx += 4U) {
				ret = znpb_ppu_write_block4_verified(
					priv, omci_rx_pc + idx, &omci_w[idx]);
				if (ret)
					goto out_gate;
			}
		}

		for (idx = 1U; idx <= 6U; ++idx) {
			bool force_pon6 = (priv->has_pon_port && idx == 6U);

			if (!znpb_spa_indirect_read(priv, idx, 0U, &v) &&
			    ((v & BIT(0)) || force_pon6)) {
				u32 port_pc = uni_in_pc + (idx - 1U) * 6U;

				v = (v & ~0x00ffffffU) |
				    (!priv->is_zx279132 ? 0x00c00000U : 0U) |
				    ((port_pc & 0x3fffU) << 1) | BIT(0);
				ret = znpb_spa_indirect_write(priv, idx, 0U, v);
				if (ret)
					goto out_gate;
			}
		}

		/*
		 * FG-W3-061: `SPA[15]` (`ZNPB_IDM_TX_SELECTOR`) ALWAYS owns CPU TX
		 * (`cpu_tx_pc`). On PON boards (`has_pon_port`), physical `SPA[0]`
		 * is PON downstream Ethernet ingress (`UNI[6]` on SG350H, or
		 * `uni0_pc` when `pon_hw_port == 0`), and `SPA[14]` +
		 * `PKT_TYPE[256,257,384,385]` route ITU OMCI to `omci_rx_pc`!
		 */
		if (!znpb_spa_indirect_read(priv, 0U, 0U, &spa0)) {
			u32 cpu_v = (spa0 & ~0x00007fffU) |
				    ((cpu_tx_pc & 0x3fffU) << 1) | BIT(0);

			if (priv->has_pon_port) {
				u32 pon_in_pc = (priv->pon_hw_port == 0U) ?
						uni0_pc : (uni_in_pc + 30U);
				u32 pon_v = (spa0 & ~0x00ffffffU) |
					    (!priv->is_zx279132 ? 0x00c00000U : 0U) |
					    ((pon_in_pc & 0x3fffU) << 1) | BIT(0);
				u32 spa14 = 0U;

				ret = znpb_spa_indirect_write(priv, 0U, 0U, pon_v);
				if (ret)
					goto out_gate;
				if (!znpb_spa_indirect_read(
						priv, ZNPB_PON_OMCI_SPA_SELECTOR,
						0U, &spa14)) {
					spa14 = (spa14 & ~0x00ffffffU) |
						(!priv->is_zx279132 ? 0x00c00000U : 0U) |
						((omci_rx_pc & 0x3fffU) << 1) |
						BIT(0);
					ret = znpb_spa_indirect_write(
						priv, ZNPB_PON_OMCI_SPA_SELECTOR,
						0U, spa14);
					if (ret)
						goto out_gate;
				}
			} else {
				ret = znpb_spa_indirect_write(priv, 0U, 0U, cpu_v);
				if (ret)
					goto out_gate;
			}

			if (!znpb_spa_indirect_read(priv, ZNPB_IDM_TX_SELECTOR,
						    0U, &spa15)) {
				spa15 = (spa15 & ~0x00ffffffU) |
					(!priv->is_zx279132 ? BIT(15) : 0U) |
					(cpu_v & 0x00ffffffU);
				ret = znpb_spa_indirect_write(
					priv, ZNPB_IDM_TX_SELECTOR, 0U, spa15);
				if (ret)
					goto out_gate;
			}
		}

		if (!znpb_spa_indirect_read(priv, prim_port, 0U, &spa_prim) &&
		    (spa_prim & BIT(0))) {
			u32 comp_id = (prim_port == 6U) ? 12U : 10U;
			u32 cv = 0U;

			if (!znpb_spa_indirect_read(priv, comp_id, 0U, &cv)) {
				cv = (cv & ~0x00ffffffU) |
				     (!priv->is_zx279132 ? 0x00c00000U : 0U) |
				     ((comp_pc & 0x3fffU) << 1) | BIT(0);
				ret = znpb_spa_indirect_write(priv, comp_id,
							      0U, cv);
				if (ret)
					goto out_gate;
			}
		}

		if (!priv->is_zx279132) {
			for (idx = 2U; idx <= 3U; ++idx) {
				ret = znpb_spa_indirect_write(
					priv, ZNPB_SPA_PKT_TYPE_MEM_ID,
					idx, 0U);
				if (ret)
					goto out_gate;
			}
			for (idx = 0U; idx < ARRAY_SIZE(cpu_pt_ids); ++idx) {
				ret = znpb_spa_indirect_write(
					priv, ZNPB_SPA_PKT_TYPE_MEM_ID,
					cpu_pt_ids[idx],
					0x00f7c000U | (cpu_tx_pc & 0x3fffU));
				if (ret)
					goto out_gate;
			}
			if (priv->has_pon_port) {
				for (idx = 0U; idx < ARRAY_SIZE(omci_pt_ids);
				     ++idx) {
					ret = znpb_spa_indirect_write(
						priv, ZNPB_SPA_PKT_TYPE_MEM_ID,
					omci_pt_ids[idx],
						0x00f7c000U |
						(omci_rx_pc & 0x3fffU));
					if (ret)
						goto out_gate;
				}
			}
		}
	}

	ret = 0;
out_gate:
	znpb_pps_agclk_put(priv, agclk);
	return ret;
}

static int znpb_nnp_cb_poll_me_pcs(void *ctx,
				   uint16_t out_me_pcs[NNP_HW_ME_COUNT])
{
	struct znpb_nnp_ops_ctx *oc = ctx;
	struct znpb_priv *priv = oc->priv;
	u16 dying_pc = 8192U;
	u32 agclk, me_busy, m, unresolved = 0U;

	for (m = 0U; m < NNP_MAX_LOADED_MODS; ++m) {
		const struct nnp_loaded_mod *mod = &priv->nnp_rt.mods[m];

		if (mod->active && mod->anchors_disarmed) {
			dying_pc = mod->alloc_start_pc;
			break;
		}
	}

	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
	me_busy = readl(priv->pps_base + ZNPB_PPU_ME_NOT_IDLE) & 0xffU;
	for (m = 0U; m < NNP_HW_ME_COUNT; ++m) {
		out_me_pcs[m] = 0U;
		if (me_busy & BIT(m)) {
			void __iomem *mb = priv->pps_base +
					   ZNPB_PPU_ME_CNT_BASE + 8U * m;
			u64 cur_eop = znpb_hw_read_pair64(mb + 0x140U);

			if ((cur_eop - oc->eop_baseline[m]) < 4ULL) {
				out_me_pcs[m] = dying_pc;
				unresolved |= BIT(m);
			}
		}
	}

	oc->poll_rounds++;
	if (unresolved && oc->poll_rounds >= 2U) {
		u64 saved_en = 0ULL;
		u32 p;

		for (p = 0U; p < 64U; ++p) {
			u32 v = 0U;

			if (p == ZNPB_SPA_RESERVED_MEM_ID)
				continue;
			if (!znpb_spa_indirect_read(priv, p, 0U, &v) &&
			    (v & BIT(0))) {
				saved_en |= BIT_ULL(p);
				(void)znpb_spa_indirect_write(priv, p, 0U,
							      v & ~BIT(0));
			}
		}
		usleep_range(20, 30);
		me_busy = readl(priv->pps_base + ZNPB_PPU_ME_NOT_IDLE) & 0xffU;
		for (p = 0U; p < 64U; ++p) {
			u32 v = 0U;

			if (!(saved_en & BIT_ULL(p)))
				continue;
			if (!znpb_spa_indirect_read(priv, p, 0U, &v))
				(void)znpb_spa_indirect_write(priv, p, 0U,
							      v | BIT(0));
		}
		for (m = 0U; m < NNP_HW_ME_COUNT; ++m)
			out_me_pcs[m] = (me_busy & BIT(m)) ? dying_pc : 0U;
	}

	znpb_pps_agclk_put(priv, agclk);
	return 0;
}

static void znpb_nnp_cb_udelay(void *ctx, uint32_t usec)
{
	(void)ctx;
	if (usec >= 10U)
		usleep_range(usec, usec + 10U);
	else if (usec > 0U)
		udelay(usec);
}

static void znpb_nnp_init_ops(struct znpb_priv *priv,
			      struct znpb_nnp_ops_ctx *oc,
			      struct nnp_hw_ops *ops,
			      bool snap_eop)
{
	u32 m;

	memset(oc, 0, sizeof(*oc));
	oc->priv = priv;
	if (snap_eop && priv->pps_base) {
		u32 agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);

		for (m = 0U; m < NNP_HW_ME_COUNT; ++m) {
			void __iomem *mb = priv->pps_base +
					   ZNPB_PPU_ME_CNT_BASE + 8U * m;
			oc->eop_baseline[m] = znpb_hw_read_pair64(mb + 0x140U);
		}
		znpb_pps_agclk_put(priv, agclk);
	}

	memset(ops, 0, sizeof(*ops));
	ops->hw_ctx = oc;
	ops->quiesce_spa = znpb_nnp_cb_quiesce_spa;
	ops->apply_spa_trailer = znpb_nnp_cb_apply_spa_trailer;
	ops->write_block4_verified = znpb_nnp_cb_write_block4;
	ops->read_block4 = znpb_nnp_cb_read_block4;
	ops->program_sdt = znpb_nnp_cb_program_sdt;
	ops->scrub_sdt = znpb_nnp_cb_scrub_sdt;
	ops->poll_me_pcs = znpb_nnp_cb_poll_me_pcs;
	ops->udelay_fn = znpb_nnp_cb_udelay;
}

static void znpb_bmu_prepare(struct znpb_priv *priv)
{
	u32 ncnt = priv->bmu_normal_count;
	phys_addr_t nbase = priv->bmu_phys + ZNPB_BMU_BPPE_SIZE;
	phys_addr_t jbase = nbase + (phys_addr_t)ncnt * ZNPB_BMU_NORMAL_SIZE;
	phys_addr_t dbase = jbase + ZNPB_BMU_JUMBO_COUNT * ZNPB_BMU_JUMBO_SIZE;
	unsigned int i;

	writel(0, priv->nppt_base + ZNPB_BMU_ENABLE);
	for (i = 0; i < ncnt; ++i)
		iowrite16be((u16)i, priv->bmu_mem + 2U * i);
	for (i = 0; i < ZNPB_BMU_JUMBO_COUNT; ++i)
		iowrite16be((u16)i, priv->bmu_mem + ZNPB_BMU_JUMBO_BPPE_OFF + 2U * i);
	wmb();

	writel(0x0104c040U, priv->nppt_base + ZNPB_BMU_BPPI_THRESH);
	writel(0x0104c040U, priv->nppt_base + ZNPB_BMU_BPO_THRESH);
	writel(lower_32_bits(priv->bmu_phys), priv->nppt_base + ZNPB_BMU_BPPE_BASE);
	writel(lower_32_bits(priv->bmu_phys + ZNPB_BMU_JUMBO_BPPE_OFF),
	       priv->nppt_base + ZNPB_BMU_JUMBO_BPPE_BASE);
	writel(lower_32_bits(dbase), priv->nppt_base + ZNPB_BMU_DESC_BASE);
	writel(lower_32_bits(nbase), priv->nppt_base + ZNPB_BMU_NORMAL_BASE);
	writel(lower_32_bits(jbase), priv->nppt_base + ZNPB_BMU_JUMBO_BASE);
	writel(ZNPB_BMU_NORMAL_SIZE | (ZNPB_BMU_JUMBO_SIZE << 16),
	       priv->nppt_base + ZNPB_GREG_BUFFER_SIZE);
	writel(ncnt << 16, priv->nppt_base + ZNPB_BMU_NORMAL_CFG);
	writel(ZNPB_BMU_JUMBO_COUNT << 16, priv->nppt_base + ZNPB_BMU_JUMBO_CFG);
	writel((ncnt >> 5) - 1U, priv->nppt_base + ZNPB_BMU_NORMAL_IDX_MAX);
	writel((ZNPB_BMU_JUMBO_COUNT >> 5) - 1U,
	       priv->nppt_base + ZNPB_BMU_JUMBO_IDX_MAX);
	writel(ncnt << 16, priv->nppt_base + ZNPB_BMU_NORMAL_RLS_CFG);
	writel(ZNPB_BMU_JUMBO_COUNT << 16, priv->nppt_base + ZNPB_BMU_JUMBO_RLS_CFG);
	writel(ncnt, priv->nppt_base + ZNPB_BMU_NORMAL_COUNT_REG);
	writel(ZNPB_BMU_JUMBO_COUNT, priv->nppt_base + ZNPB_BMU_JUMBO_COUNT_REG);
	writel(0x00000781U, priv->nppt_base + ZNPB_BMU_USABLE_SIZE);
	writel(1U, priv->nppt_base + ZNPB_BMU_ENABLE);
	if (!priv->is_zx279132)
		writel(0x01058080U, priv->nppt_base + ZNPB_BMU_BPPI_THRESH);
}

/*
 * FG-086 Cold-Reset (`SYS_SOFT_RESET BIT(31)`) Full TM Initializers:
 * Caller (`znpb_hw_bringup_from_manifest`) already holds `priv->np_ind_lock`,
 * so indirect helpers MUST NOT re-lock `priv->np_ind_lock`!
 */
static int znpb_qmg_prepare_locked(struct znpb_priv *priv)
{
	u32 ram_mask = priv->is_zx279132 ? GENMASK(3, 0) : GENMASK(4, 0);
	u32 woe_red_wm = priv->is_zx279132 ? 0x4e00U : 0x5e00U;
	u32 wm = priv->is_zx279132 ? 0x48004e00U : 0x2bb82fa0U;
	u32 desc_out = priv->is_zx279132 ? 0x3000U : 0x4e00U;
	u32 desc_in = priv->is_zx279132 ? 0x40005000U : 0x40003000U;
	u32 val;

	val = readl(priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);
	writel((val & ~GENMASK(31, 16)) | (woe_red_wm << 16),
	       priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);
	writel(wm, priv->nppt_base + ZNPB_QMG_WATERMARK);

	val = readl(priv->nppt_base + ZNPB_QMG_DESC_OUT);
	writel((val & ~(BIT(31) | 0xffffU)) | BIT(31) | desc_out,
	       priv->nppt_base + ZNPB_QMG_DESC_OUT);

	if (!priv->is_zx279132) {
		val = readl(priv->nppt_base + ZNPB_QMG_WOE_OUT);
		writel((val & ~(BIT(31) | 0xffffU)) | BIT(31) | 0x0fa0U,
		       priv->nppt_base + ZNPB_QMG_WOE_OUT);
	}

	writel(desc_in, priv->nppt_base + ZNPB_QMG_DESC_IN);
	writel((70U << 18) | (20U << 9) | 50U,
	       priv->nppt_base + ZNPB_QMG_VR_GAP);

	writel((readl(priv->nppt_base + ZNPB_QMG_RAM_REQ) & ~ram_mask) | ram_mask,
	       priv->nppt_base + ZNPB_QMG_RAM_REQ);
	return readl_poll_timeout_atomic(priv->nppt_base + ZNPB_QMG_RAM_DONE,
					 val, (val & ram_mask) == ram_mask,
					 1, 1000);
}

static void znpb_sopc_prepare_locked(struct znpb_priv *priv)
{
	writel(readl(priv->nppt_base + ZNPB_SOPC_CRC_PADDING) & ~GENMASK(13, 0),
	       priv->nppt_base + ZNPB_SOPC_CRC_PADDING);
	if (!priv->is_zx279132) {
		u32 v = readl(priv->nppt_base + ZNPB_SOPC_FIFO_THRESHOLD);

		writel((v & ~0x00001f1fU) | (2056U & 0x00001f1fU),
		       priv->nppt_base + ZNPB_SOPC_FIFO_THRESHOLD);
	}
}

static int znpb_red_ind_write_locked(struct znpb_priv *priv, u32 ram_id,
				     u32 addr, const u32 *data,
				     unsigned int count)
{
	u32 gate, val;
	unsigned int i;
	int ret;

	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_RED);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_RED_IND_DONE,
					val, val & BIT(0), 1, 1000);
	if (!ret) {
		writel((addr & 0x1ffU) | ((ram_id & 0x7U) << 22),
		       priv->nppt_base + ZNPB_RED_IND_CMD);
		for (i = count; i > 0U; --i)
			writel(data[i - 1U],
			       priv->nppt_base + ZNPB_RED_IND_DATA +
			       4U * (i - 1U));
		ret = readl_poll_timeout_atomic(
			priv->nppt_base + ZNPB_RED_IND_DONE,
			val, val & BIT(0), 1, 1000);
	}
	znpb_nppt_gate_put(priv, gate);
	return ret;
}

static int znpb_red_prepare_locked(struct znpb_priv *priv)
{
	static const u32 buffer_cfg[4] = {
		0xff803fffU, 0x0100ff80U, 0x00100200U, 0x00000020U,
	};
	u32 ncnt = priv->bmu_normal_count;
	u32 in_share_max = (ncnt < ZNPB_BMU_ONU_NORMAL_COUNT) ?
			   0x1000U : 0x1400U;
	u32 up_in_share_max = (ncnt < ZNPB_BMU_ONU_NORMAL_COUNT) ?
			      0x0e00U : 0x1200U;
	u32 in_guard, in_max, out_max, word, val;
	unsigned int q;
	int ret;

	if (priv->is_zx279132) {
		writel((readl(priv->nppt_base + ZNPB_RED_CFG) & ~GENMASK(4, 0)) |
		       0x16U, priv->nppt_base + ZNPB_RED_CFG);
		writel((readl(priv->nppt_base + ZNPB_132_RED_ALL_SHARE_MAX) &
			~0xffffU) | 0x5800U,
		       priv->nppt_base + ZNPB_132_RED_ALL_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | in_share_max,
		       priv->nppt_base + ZNPB_RED_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_132_RED_CW_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | 0x1000U,
		       priv->nppt_base + ZNPB_132_RED_CW_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_UP_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | up_in_share_max,
		       priv->nppt_base + ZNPB_RED_UP_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_DOWN_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | 0x1000U,
		       priv->nppt_base + ZNPB_RED_DOWN_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_UP_OUT_MAX) &
			~0xffffU) | 0x1000U,
		       priv->nppt_base + ZNPB_RED_UP_OUT_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_DOWN_OUT_MAX) &
			~0xffffU) | 0x3000U,
		       priv->nppt_base + ZNPB_RED_DOWN_OUT_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_ALL_OUT_SHARE_MAX) &
			~0xffffU) | 0x4000U,
		       priv->nppt_base + ZNPB_RED_ALL_OUT_SHARE_MAX);
		writel(0x60002000U,
		       priv->nppt_base + ZNPB_RED_DESC_WATERMARK);
		/* Preserve `QMG_WOE_RED_WATERMARK` high16 (`0x4e00`) and give 5G/2.4G WOE burst headroom */
		val = readl(priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);
		writel((val & ~0xffffU) | 0x2400U,
		       priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);
	} else {
		writel((readl(priv->nppt_base + ZNPB_RED_CFG) & ~GENMASK(7, 0)) |
		       0x7eU, priv->nppt_base + ZNPB_RED_CFG);
		writel((readl(priv->nppt_base + ZNPB_RED_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | in_share_max,
		       priv->nppt_base + ZNPB_RED_IN_SHARE_MAX);
		writel(0x000a0001U, priv->nppt_base + ZNPB_RED_CPU133_CFG);
		writel((readl(priv->nppt_base + ZNPB_RED_IDM_IN_SHARE_MAX) &
			~GENMASK(14, 0)) | 0x500U,
		       priv->nppt_base + ZNPB_RED_IDM_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_WOE_IN_SHARE_MAX) &
			~GENMASK(14, 0)) | 0x500U,
		       priv->nppt_base + ZNPB_RED_WOE_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_UP_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | up_in_share_max,
		       priv->nppt_base + ZNPB_RED_UP_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_DOWN_IN_SHARE_MAX) &
			~GENMASK(13, 0)) | 0x400U,
		       priv->nppt_base + ZNPB_RED_DOWN_IN_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_UP_OUT_MAX) &
			~0xffffU) | 0x1000U,
		       priv->nppt_base + ZNPB_RED_UP_OUT_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_DOWN_OUT_MAX) &
			~0xffffU) | 0x3000U,
		       priv->nppt_base + ZNPB_RED_DOWN_OUT_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_ALL_OUT_SHARE_MAX) &
			~0xffffU) | 0x4000U,
		       priv->nppt_base + ZNPB_RED_ALL_OUT_SHARE_MAX);
		writel((readl(priv->nppt_base + ZNPB_RED_WOE_OUT_SHARE_MAX) &
			~GENMASK(14, 0)) | 0x3000U,
		       priv->nppt_base + ZNPB_RED_WOE_OUT_SHARE_MAX);
		writel(0x60002000U,
		       priv->nppt_base + ZNPB_RED_DESC_WATERMARK);
		/* Preserve `QMG_WOE_RED_WATERMARK` high16 (`0x5e00`)! */
		val = readl(priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);
		writel((val & ~0xffffU) | 0x500U,
		       priv->nppt_base + ZNPB_QMG_WOE_RED_WATERMARK);

		writel((readl(priv->nppt_base + ZNPB_RED_NP1_Q0_TH) &
			~GENMASK(13, 0)) | 272U,
		       priv->nppt_base + ZNPB_RED_NP1_Q0_TH);
		for (q = 1U; q < 6U; ++q)
			writel((readl(priv->nppt_base + ZNPB_RED_NP1_Q1_TH +
				      4U * (q - 1U)) & ~GENMASK(13, 0)) | 272U,
			       priv->nppt_base + ZNPB_RED_NP1_Q1_TH +
			       4U * (q - 1U));
		for (q = 0U; q < 6U; ++q) {
			writel((readl(priv->nppt_base + ZNPB_RED_NP1_DESC_WM +
				      4U * q) & ~0xffffU) | 0x100U,
			       priv->nppt_base + ZNPB_RED_NP1_DESC_WM + 4U * q);
			val = readl(priv->nppt_base + ZNPB_RED_NP1_ISU_TH +
				    4U * q);
			val &= ~(GENMASK(29, 16) | GENMASK(13, 0));
			val |= (20U << 16) | 0x100U;
			writel(val,
			       priv->nppt_base + ZNPB_RED_NP1_ISU_TH + 4U * q);
		}
	}

	for (q = 0U; q < ZNPB_RED_QUEUE_COUNT - 1U; ++q) {
		in_guard = 0x20U;
		in_max = 0x0834U;
		out_max = 0x0c00U;
		if (q >= 320U && q < 360U) {
			in_guard = 0x40U;
			in_max = 0x0200U;
			out_max = 0x0e00U;
		} else if (q >= 360U && q < 376U) {
			in_guard = 0x80U;
			in_max = 0x0400U;
			out_max = 0x0e00U;
		} else if (!priv->is_zx279132 && q >= 391U && q <= 396U) {
			in_guard = 0U;
			in_max = 0U;
			out_max = 0x0e00U;
		} else if (priv->is_zx279132 && q == 377U) {
			in_guard = 0x40U;
			in_max = 0x1000U;
			out_max = 0x1400U;
		} else if (priv->is_zx279132 && q == 378U) {
			in_guard = 0x40U;
			in_max = 0x1800U;
			out_max = 0x2000U;
		}

		word = 0x20U | (out_max << 12);
		ret = znpb_red_ind_write_locked(priv, 0U, q, &word, 1U);
		if (ret)
			return ret;
		word = in_guard | (in_max << 14);
		ret = znpb_red_ind_write_locked(priv, 2U, q, &word, 1U);
		if (ret)
			return ret;
		ret = znpb_red_ind_write_locked(priv, 4U, q, buffer_cfg, 4U);
		if (ret)
			return ret;
	}

	q = ZNPB_RED_QUEUE_COUNT - 1U;
	word = 0x0080U << 12;
	ret = znpb_red_ind_write_locked(priv, 0U, q, &word, 1U);
	if (!ret) {
		word = 0x20U | (0x0400U << 14);
		ret = znpb_red_ind_write_locked(priv, 2U, q, &word, 1U);
	}
	if (!ret)
		ret = znpb_red_ind_write_locked(priv, 4U, q, buffer_cfg, 4U);
	return ret;
}

static int znpb_ssch_ind_write(struct znpb_priv *priv, u8 ram, u8 idx, u32 val)
{
	u32 st, cmd;
	int ret;

	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_SSCH_IND_DONE,
					st, st & BIT(0), 1, 1000);
	if (ret)
		return ret;
	cmd = (readl(priv->nppt_base + ZNPB_SSCH_IND_CMD) & ~0xffc0007fU) |
	      ((u32)(ram & 0xfU) << 22) | (idx & 0x7fU);
	writel(cmd, priv->nppt_base + ZNPB_SSCH_IND_CMD);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_SSCH_IND_DONE,
					st, st & BIT(0), 1, 1000);
	if (!ret)
		writel(val, priv->nppt_base + ZNPB_SSCH_IND_DATA);
	return ret;
}

static int znpb_usch_ind_write_locked(struct znpb_priv *priv, u8 ram,
				      u16 index, u32 val)
{
	u32 cmd, st;
	int ret;

	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_USCH_IND_DONE,
					st, st & BIT(0), 1, 1000);
	if (ret)
		return ret;
	cmd = (readl(priv->nppt_base + ZNPB_USCH_IND_CMD) & ~0xffc001ffU) |
	      ((u32)(ram & 0xfU) << 22) | (index & 0x1ffU);
	writel(cmd, priv->nppt_base + ZNPB_USCH_IND_CMD);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_USCH_IND_DONE,
					st, st & BIT(0), 1, 1000);
	if (!ret)
		writel(val, priv->nppt_base + ZNPB_USCH_IND_DATA);
	return ret;
}

static int znpb_usch_and_uopc_prepare_locked(struct znpb_priv *priv)
{
	u32 gate, val;
	unsigned int tcont, q, i;
	int ret = 0;

	if (!priv->is_zx279132) {
		for (q = 0U; q < 6U; ++q) {
			writel(readl(priv->nppt_base + ZNPB_WSCH_NP1_FILL(q)) |
			       GENMASK(20, 0),
			       priv->nppt_base + ZNPB_WSCH_NP1_FILL(q));
			writel(readl(priv->nppt_base + ZNPB_WSCH_NP1_MAX(q)) |
			       GENMASK(21, 0),
			       priv->nppt_base + ZNPB_WSCH_NP1_MAX(q));
		}
		writel((readl(priv->nppt_base + ZNPB_WSCH_SPEND_BYTE) &
			~0xffffU) | 0x1818U,
		       priv->nppt_base + ZNPB_WSCH_SPEND_BYTE);
		writel((readl(priv->nppt_base + ZNPB_WSCH_FILL_TIME) &
			~GENMASK(17, 0)) | 0x400U,
		       priv->nppt_base + ZNPB_WSCH_FILL_TIME);
		writel((readl(priv->nppt_base + ZNPB_WSCH_CFG) &
			~GENMASK(13, 2)) | BIT(1),
		       priv->nppt_base + ZNPB_WSCH_CFG);
	}

	writel(readl(priv->nppt_base + ZNPB_WOE_SCH_CFG) | BIT(0),
	       priv->nppt_base + ZNPB_WOE_SCH_CFG);
	writel((readl(priv->nppt_base + ZNPB_WOE_SCH_FILL_TIME) &
		~GENMASK(17, 0)) | 0x400U,
	       priv->nppt_base + ZNPB_WOE_SCH_FILL_TIME);

	writel(readl(priv->nppt_base + ZNPB_USCH_CFG) & ~GENMASK(7, 0),
	       priv->nppt_base + ZNPB_USCH_CFG);
	writel(readl(priv->nppt_base + ZNPB_USCH_SW_AGE_CFG) & ~GENMASK(9, 0),
	       priv->nppt_base + ZNPB_USCH_SW_AGE_CFG);
	for (tcont = 0U; tcont < 40U; ++tcont)
		writel(0x000000ffU,
		       priv->nppt_base + ZNPB_USCH_QUESCH_MOUNT(tcont));

	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SCH);
	for (tcont = 0U; tcont < 40U; ++tcont) {
		ret = znpb_usch_ind_write_locked(priv, 0, (u16)tcont, 0x00U);
		if (!ret)
			ret = znpb_usch_ind_write_locked(priv, 5, (u16)tcont,
							 0x1fffffU);
		if (!ret)
			ret = znpb_usch_ind_write_locked(priv, 6, (u16)tcont,
							 0x3fffffU);
		if (!ret)
			ret = znpb_usch_ind_write_locked(priv, 7, (u16)tcont,
							 0x00U);
		if (ret)
			goto out_gate;

		for (q = 0U; q < 8U; ++q) {
			u16 qidx = (u16)(tcont * 8U + q);
			u32 w = (tcont >= 1U) ? 0x1000U : 0x100U;

			ret = znpb_usch_ind_write_locked(priv, 1, qidx, w);
			if (ret)
				goto out_gate;
			if (tcont < 16U) {
				ret = znpb_usch_ind_write_locked(priv, 2, qidx,
								 0x1fffffU);
				if (!ret)
					ret = znpb_usch_ind_write_locked(
						priv, 3, qidx, 0x3fffffU);
				if (ret)
					goto out_gate;
			}
		}
	}
	for (i = 0U; i < 160U; ++i) {
		ret = znpb_usch_ind_write_locked(priv, 8, (u16)i, 0x100U);
		if (ret)
			goto out_gate;
		if (i < 36U) {
			ret = znpb_usch_ind_write_locked(priv, 9, (u16)i,
							 0x1fffffU);
			if (!ret)
				ret = znpb_usch_ind_write_locked(priv, 10,
								 (u16)i,
								 0x3fffffU);
			if (ret)
				goto out_gate;
		}
	}
out_gate:
	znpb_nppt_gate_put(priv, gate);
	if (ret)
		return ret;

	writel((readl(priv->nppt_base + ZNPB_USCH_SPEND_BYTE) & ~GENMASK(5, 0)) |
	       20U, priv->nppt_base + ZNPB_USCH_SPEND_BYTE);
	writel((readl(priv->nppt_base + ZNPB_USCH_FILL_TIME) &
		~GENMASK(17, 0)) | 0x400U,
	       priv->nppt_base + ZNPB_USCH_FILL_TIME);
	writel((readl(priv->nppt_base + ZNPB_USCH_PON_SHARP_FILL) &
		~GENMASK(20, 0)) | 0x1fffffU,
	       priv->nppt_base + ZNPB_USCH_PON_SHARP_FILL);
	writel((readl(priv->nppt_base + ZNPB_USCH_PON_SHARP_MAX) &
		~GENMASK(21, 0)) | 0x3fffffU,
	       priv->nppt_base + ZNPB_USCH_PON_SHARP_MAX);
	writel(250000000U, priv->nppt_base + ZNPB_USCH_AGING_TIME);
	writel((readl(priv->nppt_base + ZNPB_USCH_CFG) & ~GENMASK(7, 0)) |
	       0x4eU, priv->nppt_base + ZNPB_USCH_CFG);

	/* UOPC default 160-cell (17-FIFO) cold-reset allocation */
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_UOPC_TCONT_CMD,
					val, !(val & BIT(3)), 1, 1000);
	if (ret)
		return ret;
	writel(val & ~GENMASK(5, 3), priv->nppt_base + ZNPB_UOPC_TCONT_CMD);
	writel(readl(priv->nppt_base + ZNPB_UOPC_GAP_MODE) & ~BIT(0),
	       priv->nppt_base + ZNPB_UOPC_GAP_MODE);
	writel(0x06060606U, priv->nppt_base + ZNPB_UOPC_BURST_NUM);
	writel(readl(priv->nppt_base + ZNPB_UOPC_FIFO_ENABLE1) & ~0xffU,
	       priv->nppt_base + ZNPB_UOPC_FIFO_ENABLE1);
	writel(0x08090a08U, priv->nppt_base + ZNPB_UOPC_FIFO_DEPTH);
	writel(0x0001ffffU, priv->nppt_base + ZNPB_UOPC_FIFO_ENABLE0);
	writel(0xaaa95554U, priv->nppt_base + ZNPB_UOPC_FIFO_SELECT0);
	writel((readl(priv->nppt_base + ZNPB_UOPC_FIFO_SELECT1) & ~0x3U) | 2U,
	       priv->nppt_base + ZNPB_UOPC_FIFO_SELECT1);
	writel(0x1c120800U, priv->nppt_base + ZNPB_UOPC_FIFO_BASE0);
	writel(0x443a3026U, priv->nppt_base + ZNPB_UOPC_FIFO_BASE1);
	writel(0x6a61584eU, priv->nppt_base + ZNPB_UOPC_FIFO_BASE2);
	writel(0x8e857c73U, priv->nppt_base + ZNPB_UOPC_FIFO_BASE3);
	writel((readl(priv->nppt_base + ZNPB_UOPC_FIFO_BASE4) & ~0xffU) | 0x97U,
	       priv->nppt_base + ZNPB_UOPC_FIFO_BASE4);
	writel((readl(priv->nppt_base + ZNPB_UOPC_PRE_AFULL_GAP0) &
		~0x0fff0fffU) | 0x00110011U,
	       priv->nppt_base + ZNPB_UOPC_PRE_AFULL_GAP0);
	writel((readl(priv->nppt_base + ZNPB_UOPC_PRE_AFULL_GAP1) &
		~0x0fff0fffU) | 0x00110011U,
	       priv->nppt_base + ZNPB_UOPC_PRE_AFULL_GAP1);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_UOPC_TCONT_CMD,
					val, !(val & BIT(3)), 1, 1000);
	if (ret)
		return ret;
	writel(val | BIT(3), priv->nppt_base + ZNPB_UOPC_TCONT_CMD);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_UOPC_TCONT_CMD,
					val, !(val & BIT(3)), 1, 1000);
	if (!ret)
		writel((readl(priv->nppt_base + ZNPB_UOPC_INFO_AFULL_GAP) &
			~GENMASK(4, 0)) | 10U,
		       priv->nppt_base + ZNPB_UOPC_INFO_AFULL_GAP);
	return ret;
}

static int znpb_tm_and_se_prepare(struct znpb_priv *priv)
{
	u32 val, gate;
	unsigned int i;
	int ret;

	if (!priv->is_zx279132 && priv->idm_cci) {
		(void)regmap_write(priv->idm_cci, 0, 0x00200020U);
		(void)regmap_write(priv->idm_cci, 4, 0x00200020U);
	}

	val = readl(priv->nppt_base + ZNPB_SYS_SOFT_RESET);
	val &= ~BIT(4);
	writel(val, priv->nppt_base + ZNPB_SYS_SOFT_RESET);
	usleep_range(400, 450);
	val &= ~BIT(31);
	writel(val, priv->nppt_base + ZNPB_SYS_SOFT_RESET);
	usleep_range(400, 450);
	val |= BIT(31);
	writel(val, priv->nppt_base + ZNPB_SYS_SOFT_RESET);
	znpb_gate_refs_reset(priv);

	writel((readl(priv->nppt_base + ZNPB_SIPC_CFG) & ~GENMASK(2, 0)) | 0x3U,
	       priv->nppt_base + ZNPB_SIPC_CFG);
	writel(0x1042U, priv->nppt_base + ZNPB_SIPC_RX_GAP);

	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_NP_READY, val,
					(val & ZNPB_NP_READY_MASK) ==
					ZNPB_NP_READY_MASK, 100, 40000);
	usleep_range(200, 250);
	writel(readl(priv->nppt_base + ZNPB_SYS_SOFT_RESET) | BIT(4),
	       priv->nppt_base + ZNPB_SYS_SOFT_RESET);
	if (ret)
		return ret;

	/* FG-086: Full GREG + MAC runt masks + DMA_RDSE_GAP after cold reset */
	writel(0x27800940U, priv->nppt_base + ZNPB_GREG_BUFFER_SIZE);
	writel(0x00000781U, priv->nppt_base + ZNPB_GREG_BUFFER_USABLE);
	writel(0x00000781U, priv->nppt_base + ZNPB_BMU_USABLE_SIZE);
	for (i = 0U; i < 4U; ++i)
		writel(readl(priv->nppt_base + 0x0034U + 4U * i) | BIT(18),
		       priv->nppt_base + 0x0034U + 4U * i);
	writel(readl(priv->nppt_base + 0x004cU) | BIT(16),
	       priv->nppt_base + 0x004cU);
	writel(readl(priv->nppt_base + 0x00d0U) | 0x00000410U,
	       priv->nppt_base + 0x00d0U);
	writel(readl(priv->nppt_base + 0x00d4U) | 0x00000410U,
	       priv->nppt_base + 0x00d4U);

	writel(readl(priv->nppt_base + ZNPB_DMA_AXI_MODE) & ~BIT(21),
	       priv->nppt_base + ZNPB_DMA_AXI_MODE);
	writel(0x000c0b0aU, priv->nppt_base + ZNPB_DMA_AXI_RID0);
	writel(0x000f0e0dU, priv->nppt_base + ZNPB_DMA_AXI_RID1);
	writel(0x000e0c0bU, priv->nppt_base + ZNPB_DMA_AXI_WID);
	writel((readl(priv->nppt_base + ZNPB_DMA_RDSE_GAP) &
		~GENMASK(14, 10)) | FIELD_PREP(GENMASK(14, 10), 8U),
	       priv->nppt_base + ZNPB_DMA_RDSE_GAP);

	znpb_bmu_prepare(priv);

	ret = znpb_qmg_prepare_locked(priv);
	if (ret)
		return ret;

	znpb_sopc_prepare_locked(priv);

	ret = znpb_red_prepare_locked(priv);
	if (ret)
		return ret;

	writel((readl(priv->nppt_base + ZNPB_SSCH_CFG) & ~GENMASK(13, 0)) |
	       0x3002U, priv->nppt_base + ZNPB_SSCH_CFG);
	writel(0U, priv->nppt_base + ZNPB_SSCH_MODE0);
	writel(0U, priv->nppt_base + ZNPB_SSCH_MODE1);
	writel(0U, priv->nppt_base + ZNPB_SSCH_QEN0);
	writel(0U, priv->nppt_base + ZNPB_SSCH_QEN1);
	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SCH);
	for (i = 0; i < 72U; ++i) {
		ret = znpb_ssch_ind_write(priv, 0, (u8)i, i < 64U ? 0x1000U : 0x100U);
		if (!ret)
			ret = znpb_ssch_ind_write(priv, 3, (u8)i, 0x1fffffffU);
		if (!ret)
			ret = znpb_ssch_ind_write(priv, 4, (u8)i, 0x1fffffU);
		if (ret)
			break;
	}
	for (i = 0; !ret && i < 9U; ++i) {
		ret = znpb_ssch_ind_write(priv, 1, (u8)i, 0x1fffffffU);
		if (!ret)
			ret = znpb_ssch_ind_write(priv, 2, (u8)i, 0x1fffffU);
	}
	if (!ret) {
		writel((readl(priv->nppt_base + ZNPB_SSCH_SPEND_BYTE) &
			~(GENMASK(15, 8) | GENMASK(5, 0))) | 0x814U,
		       priv->nppt_base + ZNPB_SSCH_SPEND_BYTE);
		writel((readl(priv->nppt_base + ZNPB_SSCH_FILL_TIME) &
			~GENMASK(17, 0)) | 0x400U,
		       priv->nppt_base + ZNPB_SSCH_FILL_TIME);
		writel(250000000U, priv->nppt_base + ZNPB_SSCH_AGING_TIME);
	}
	znpb_nppt_gate_put(priv, gate);
	if (ret)
		return ret;

	ret = znpb_usch_and_uopc_prepare_locked(priv);
	if (ret)
		return ret;

	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SE_PARSER_RAM_DONE,
					val, (val & GENMASK(4, 0)) == GENMASK(4, 0),
					1, 1000);
	if (ret)
		return ret;
	ret = readl_poll_timeout_atomic(priv->pps_base + ZNPB_SMMU0_FRONT_DONE,
					val, val & BIT(0), 1, 1000);
	if (ret)
		return ret;
	writel((readl(priv->pps_base + ZNPB_SE_PARSER_DEBUG_CFG) &
		~GENMASK(1, 0)) | 1U,
	       priv->pps_base + ZNPB_SE_PARSER_DEBUG_CFG);

	memset_io(priv->se_hash_mem, 0, ZNPB_SE_HASH_REQ_SIZE);
	wmb();
	/*
	 * 4-Bulk 4-CRC DDR hash layout inside the 16 MiB `se_hash_mem` window
	 * (ZX279132 & ZX279133):
	 *   Way 0 -> Bulk 0 (SDT 2,  tid5=0x02, CRC Mode 0: 0x04c11db7, 4 MiB @ +0)
	 *   Bulks 1/2/3/7 left 0 so existing ZCAM-only SDT tid5 (1..14) are untouched.
	 *   Way 1 -> Bulk 4 (SDT 20, tid5=0x10, CRC Mode 1: 0xf4acfb13, 4 MiB @ +4 MiB)
	 *   Way 2 -> Bulk 5 (SDT 21, tid5=0x14, CRC Mode 2: 0x20044009, 4 MiB @ +8 MiB)
	 *   Way 3 -> Bulk 6 (SDT 22, tid5=0x18, CRC Mode 3: 0x00210801, 4 MiB @ +12 MiB)
	 */
	{
		u32 base = (u32)(priv->se_hash_phys >> 12);
		u32 slice_pages = (4U * 1024U * 1024U) >> 12;

		for (i = 0; i < 8U; ++i) {
			u32 val = 0U;

			if (i == 0U)
				val = base;
			else if (i == 4U)
				val = base + slice_pages;
			else if (i == 5U)
				val = base + 2U * slice_pages;
			else if (i == 6U)
				val = base + 3U * slice_pages;
			writel(val, priv->pps_base + ZNPB_SE_SMMU1_HASH_BASE + 4U * i);
		}
		writel((readl(priv->pps_base + ZNPB_SE_ALG_HASH_CRC) & ~GENMASK(15, 0)) |
		       (0U << 0) | (1U << 8) | (2U << 10) | (3U << 12),
		       priv->pps_base + ZNPB_SE_ALG_HASH_CRC);
		/* Logical bulk enable bits are shifted by 1 (BIT(1+bulk_idx)). */
		writel((readl(priv->pps_base + ZNPB_SE_ALG_HASH_BULK) & ~GENMASK(8, 1)) |
		       BIT(1) | BIT(5) | BIT(6) | BIT(7),
		       priv->pps_base + ZNPB_SE_ALG_HASH_BULK);
		writel(16U, priv->pps_base + ZNPB_SE_ALG_HASH_DEPTH0);
		writel(16U | (16U << 8) | (16U << 16),
		       priv->pps_base + ZNPB_SE_ALG_HASH_DEPTH1);
	}

	return znpb_se_plcr_init(priv);
}

static inline u32 znpb_smct_scale(u32 base_th, u32 delta)
{
	u32 v = (base_th > delta) ? (base_th - delta) : 0x100U;

	return (v < 0x100U) ? 0x100U : (v & GENMASK(13, 0));
}

static void znpb_smct_write_pair(void __iomem *reg, u32 lo14, u32 hi14)
{
	u32 keep = readl(reg) & (GENMASK(31, 30) | GENMASK(15, 14));

	writel(keep | (lo14 & GENMASK(13, 0)) |
	       ((hi14 & GENMASK(13, 0)) << 16), reg);
}

/*
 * FG-061 Full 18-Register Scaled SMCT Watermark Initializer (`0xc000..0xc060`):
 * Scales all CoS, multicast, per-port ingress, NP1, and IDM/SSCH thresholds
 * proportionally to `bmu_normal_count` (`0x1fe0` on SG350H, `0x1800` on 6144-buf boards)
 * so burst traffic never hits uninitialized `0` watermarks!
 */
static void znpb_smct_prepare(struct znpb_priv *priv)
{
	u32 ncnt = priv->bmu_normal_count;
	u32 delta = (ncnt < 0x2000U) ? (0x2000U - ncnt) : 0U;
	u32 th_1f00 = znpb_smct_scale(0x1f00U, delta);
	u32 th_1fff = znpb_smct_scale(0x1fffU, delta);
	u32 th_1d00 = znpb_smct_scale(0x1d00U, delta);
	u32 th_1c00 = znpb_smct_scale(0x1c00U, delta);
	u32 th_1b00 = znpb_smct_scale(0x1b00U, delta);
	u32 th_1a00 = znpb_smct_scale(0x1a00U, delta);
	unsigned int i;

	writel((readl(priv->nppt_base + ZNPB_SMCT_SEL_CFG0) & ~GENMASK(13, 0)) |
	       th_1f00, priv->nppt_base + ZNPB_SMCT_SEL_CFG0);
	writel((readl(priv->nppt_base + ZNPB_SMCT_SEL_CFG1) & ~GENMASK(13, 0)) |
	       th_1fff, priv->nppt_base + ZNPB_SMCT_SEL_CFG1);
	writel(0x9U, priv->nppt_base + ZNPB_SMCT_CTRL);

	znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_COS_TH0, th_1b00, th_1b00);
	znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_COS_TH1, th_1b00, th_1b00);
	znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_COS_TH2, th_1b00, th_1b00);
	znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_COS_TH3, th_1d00, th_1fff);

	writel((readl(priv->nppt_base + ZNPB_SMCT_MC_TH) & ~GENMASK(13, 0)) |
	       th_1c00, priv->nppt_base + ZNPB_SMCT_MC_TH);
	for (i = 0; i < 8U; ++i)
		znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_INPORT_TH0 +
				     4U * i, th_1c00, th_1c00);
	writel((readl(priv->nppt_base + ZNPB_SMCT_NP1_TH) & ~GENMASK(13, 0)) |
	       th_1a00, priv->nppt_base + ZNPB_SMCT_NP1_TH);
	znpb_smct_write_pair(priv->nppt_base + ZNPB_SMCT_IDM_SSCH_TH,
			     th_1a00, th_1a00);
}

/*
 * FG-061 Multi-Port vs Single-Port Route Clock Mux (`ZNPB_ROUTE_CLK` `0x019c`):
 * On STAR SG350H (`multi_port_mode == true`, `ZX279133`), `0x019c BIT(0)` MUST BE
 * CLEARED (`& ~BIT(0)`) so `lan2..lan4` (`SMAC1..3`) and `lan1` (`XMAC0`) share
 * the multi-port routing clock tree; if `has_pon_port`, enable `pon_route=1` and
 * `ZNPB_ROUTE_CTRL (0x2438) |= BIT(2)`.
 */
/*
 * ZX279132 NPPT+0x0010 (`lan_up_en` BIT(3) + 1-based `up_idx=6`, `BIT(8)=0`):
 * On dual-uplink PON+XMAC1 boards (G7615 V1 / G100, `primary_hw_port=6`),
 * route `hw_port=6` USCH->UOPC to XMAC1 (`0x404e`) whenever Ethernet XMAC1
 * link is UP and PON is not in active O5 carrier-UP state, while keeping
 * `NPPT+0x0010` cleared (`0x4040`) for PON O1..O5 whenever XMAC1 is link-down
 * or PON optical carrier is UP.
 */
void znpb_zx279132_sync_xmac1_up_mux(struct znpb_priv *priv)
{
	struct net_device *pon_ndev;
	unsigned long flags;
	bool pon_o5_up;
	bool use_xmac1;
	u32 val;

	if (!priv || !priv->is_zx279132 || !priv->nppt_base)
		return;
	if (!priv->multi_port_mode)
		return;
	if (priv->primary_hw_port != 6U) {
		if (!priv->has_pon_port)
			return;
		spin_lock_irqsave(&priv->gate_lock, flags);
		val = readl(priv->nppt_base + 0x0010U);
		val &= ~(0x107U | BIT(3));
		writel(val, priv->nppt_base + 0x0010U);
		spin_unlock_irqrestore(&priv->gate_lock, flags);
		return;
	}

	pon_ndev = READ_ONCE(priv->pon_ndev);
	pon_o5_up = priv->has_pon_port && pon_ndev &&
		    netif_running(pon_ndev) && netif_carrier_ok(pon_ndev);
	use_xmac1 = !priv->has_pon_port ||
		    (READ_ONCE(priv->primary_link_up) && !pon_o5_up);

	spin_lock_irqsave(&priv->gate_lock, flags);
	val = readl(priv->nppt_base + 0x0010U);
	if (use_xmac1)
		val = (val & ~(0x107U | BIT(3))) | 6U | BIT(3);
	else
		val &= ~(0x107U | BIT(3));
	writel(val, priv->nppt_base + 0x0010U);
	spin_unlock_irqrestore(&priv->gate_lock, flags);
}

static void znpb_route_clk_set(struct znpb_priv *priv, bool enable)
{
	u32 val;

	if (!enable) {
		if (!priv->is_zx279132)
			writel(readl(priv->nppt_base + ZNPB_ROUTE_CLK) & ~BIT(0),
			       priv->nppt_base + ZNPB_ROUTE_CLK);
		return;
	}

	if (priv->multi_port_mode) {
		if (!priv->is_zx279132)
			writel(readl(priv->nppt_base + ZNPB_ROUTE_CLK) & ~BIT(0),
			       priv->nppt_base + ZNPB_ROUTE_CLK);
		if (priv->has_pon_port) {
			if (priv->pon_route)
				(void)regmap_write(priv->pon_route, 0, 1U);
			if (!priv->is_zx279132) {
				val = readl(priv->nppt_base + ZNPB_ROUTE_CTRL);
				writel(val | BIT(2),
				       priv->nppt_base + ZNPB_ROUTE_CTRL);
				/* Golden PON WAN: clear lan_up_en/mac_idx & enable OAM/OMCI bits [19:15] */
				val = readl(priv->nppt_base + 0x0010U);
				val = (val & ~(0x107U | BIT(3))) | GENMASK(19, 15);
				writel(val, priv->nppt_base + 0x0010U);
			} else {
				znpb_zx279132_sync_xmac1_up_mux(priv);
			}
		} else if (priv->is_zx279132 && priv->primary_hw_port == 6U) {
			znpb_zx279132_sync_xmac1_up_mux(priv);
		}
	} else if (!priv->is_zx279132) {
		writel(readl(priv->nppt_base + ZNPB_ROUTE_CLK) | BIT(0),
		       priv->nppt_base + ZNPB_ROUTE_CLK);
	}
}

static int znpb_post_mcode_enable(struct znpb_priv *priv)
{
	static const u32 tpids[4] = {
		0x88a88100U, 0x92009100U, 0x07020701U, 0x81000703U
	};
	u32 val;
	unsigned int i;
	int ret;

	for (i = 0; i < 4U; ++i)
		writel(tpids[i], priv->nppt_base + ZNPB_SPA_TPID_BASE + 4U * i);
	for (i = 0; i < 3U; ++i)
		writel(0U, priv->nppt_base + ZNPB_SPA_TRAP_ETH_TYPE + 4U * i);
	for (i = 0; i < 16U; ++i) {
		writel(0xffffffffU,
		       priv->nppt_base + ZNPB_SPA_ONU_MAC_HI + 8U * i);
		val = readl(priv->nppt_base + ZNPB_SPA_ONU_MAC_LO + 8U * i);
		writel((val & ~0xffffU) | 0x7fffU,
		       priv->nppt_base + ZNPB_SPA_ONU_MAC_LO + 8U * i);
	}
	for (i = 0; i < 4U; ++i) {
		writel(0xffffffffU,
		       priv->nppt_base + ZNPB_SPA_TRAP_DMAC_HI + 8U * i);
		val = readl(priv->nppt_base + ZNPB_SPA_TRAP_DMAC_LO + 8U * i);
		writel((val & ~0xffffU) | 0x7fffU,
		       priv->nppt_base + ZNPB_SPA_TRAP_DMAC_LO + 8U * i);
	}

	for (i = 0; i < 64U; ++i) {
		u32 attr8;

		if (i == ZNPB_SPA_RESERVED_MEM_ID)
			continue;
		if (!znpb_spa_indirect_read(priv, i, 10, &val)) {
			val = (val & ~GENMASK(27, 0)) | 0x0a00000cU;
			(void)znpb_spa_indirect_write(priv, i, 10, val);
		}
		if (!znpb_spa_indirect_read(priv, i, 1, &val)) {
			attr8 = (i == 10U || i == 12U || i == 14U) ? 6U : 7U;
			val = (val & ~GENMASK(11, 0)) | attr8 | (0x111U << 3);
			(void)znpb_spa_indirect_write(priv, i, 1, val);
		}
		if (!znpb_spa_indirect_read(priv, i, 13, &val)) {
			val = (val & ~GENMASK(23, 0)) | 0x8008U;
			if (priv->companion_port &&
			    (i == priv->primary_hw_port || i == 10U))
				val |= 6U << 6;
			(void)znpb_spa_indirect_write(priv, i, 13, val);
		}
	}
	if (priv->companion_port &&
	    !znpb_spa_indirect_read(priv, 15U, 13, &val)) {
		val = (val & ~GENMASK(23, 0)) | 0x8008U | (6U << 6) | (5U << 9);
		(void)znpb_spa_indirect_write(priv, 15U, 13, val);
	}

	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_ISU_INIT_REQ,
					val, !(val & GENMASK(2, 0)), 1, 1000);
	if (ret)
		return ret;
	writel((val & ~GENMASK(2, 0)) | 0x7U, priv->nppt_base + ZNPB_ISU_INIT_REQ);
	writel((readl(priv->nppt_base + ZNPB_ISU_CFG) & ~GENMASK(1, 0)) | BIT(1),
	       priv->nppt_base + ZNPB_ISU_CFG);
	writel(0x01010202U, priv->nppt_base + ZNPB_ISU_DWRR_WEIGHT);
	if (!priv->is_zx279132)
		writel((readl(priv->nppt_base + ZNPB_ISU_RING_GAP) & ~GENMASK(11, 0)) |
		       3U, priv->nppt_base + ZNPB_ISU_RING_GAP);
	writel(readl(priv->nppt_base + ZNPB_ODMA_ISU_SP_EN) | BIT(0),
	       priv->nppt_base + ZNPB_ODMA_ISU_SP_EN);
	ret = readl_poll_timeout_atomic(priv->nppt_base + ZNPB_ISU_INIT_REQ,
					val, !(val & GENMASK(2, 0)), 1, 1000);
	if (ret)
		return ret;

	znpb_smct_prepare(priv);

	val = readl(priv->nppt_base + ZNPB_SPA_IPV6_CRC_MODE);
	val &= ~(BIT(31) | BIT(27) | GENMASK(19, 12));
	val |= (7U << 12);
	writel(val, priv->nppt_base + ZNPB_SPA_IPV6_CRC_MODE);
	if (!priv->is_zx279132) {
		val = readl(priv->nppt_base + ZNPB_GLB_OAM_EN);
		val = (val & ~GENMASK(19, 14)) |
		      ((priv->multi_port_mode || priv->has_pon_port) ?
		       0x000f8000U : 0x000f0000U);
		writel(val, priv->nppt_base + ZNPB_GLB_OAM_EN);
	}

	writel((readl(priv->nppt_base + ZNPB_SDET_FRAME_CFG) & GENMASK(31, 28)) |
	       (2048U << 14) | 12U, priv->nppt_base + ZNPB_SDET_FRAME_CFG);
	writel((readl(priv->nppt_base + ZNPB_SDET_DOWN_FRAME_CFG) &
		GENMASK(31, 30)) | (2048U << 16) | 12U,
	       priv->nppt_base + ZNPB_SDET_DOWN_FRAME_CFG);

	val = readl(priv->nppt_base + ZNPB_SIPC_CFG);
	if (priv->is_zx279132)
		val |= BIT(2);
	else
		val &= ~BIT(2);
	writel(val, priv->nppt_base + ZNPB_SIPC_CFG);

	znpb_route_clk_set(priv, true);
	return 0;
}


/* Caller holds `priv->np_ind_lock` */
int znpb_hw_cold_reset_tm_se_locked(struct znpb_priv *priv)
{
	u32 agclk;
	int ret;

	ret = znpb_tm_and_se_prepare(priv);
	if (ret)
		return ret;
	agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_SE_STAT_PLCR);
	writel(readl(priv->pps_base + ZNPB_SE_STAT_RUNTIME_CFG) | GENMASK(7, 0),
	       priv->pps_base + ZNPB_SE_STAT_RUNTIME_CFG);
	if (!priv->is_zx279132)
		writel(readl(priv->pps_base + ZNPB_SE_PARSER_G988_CFG) | BIT(1),
		       priv->pps_base + ZNPB_SE_PARSER_G988_CFG);
	znpb_pps_agclk_put(priv, agclk);
	return 0;
}

/* Caller holds `priv->np_ind_lock` */
int znpb_hw_post_mcode_enable_locked(struct znpb_priv *priv)
{
	return znpb_post_mcode_enable(priv);
}

int znpb_hw_bringup_nnp_base(struct znpb_priv *priv,
			     const u8 *img_buf, size_t img_len)
{
	struct znpb_nnp_ops_ctx oc;
	struct nnp_hw_ops ops;
	u8 *owned_copy;
	int ret;

	if (!priv || !img_buf || !img_len)
		return -EINVAL;

	owned_copy = kmemdup(img_buf, img_len, GFP_KERNEL);
	if (!owned_copy)
		return -ENOMEM;

	mutex_lock(&priv->np_ind_lock);
	ret = znpb_hw_cold_reset_tm_se_locked(priv);
	if (ret) {
		kfree(owned_copy);
		goto out;
	}

	znpb_nnp_init_ops(priv, &oc, &ops, false);
	ret = nnp_runtime_load_base(&priv->nnp_rt, &ops, img_buf, img_len,
				    owned_copy, false);
	if (ret) {
		kfree(owned_copy);
		goto out;
	}

	priv->fw_crc32 = znpb_crc32_ieee_bytes(img_buf, img_len);
	priv->fw_first_pc = priv->nnp_rt.base_hdr.base_zone_end_pc;
	priv->manifest_wcet = priv->nnp_rt.base_hdr.base_wcet_cycles;
	priv->reload_generation = priv->nnp_rt.reload_generation;

	ret = znpb_post_mcode_enable(priv);
	if (!ret)
		priv->hw_ready = true;
out:
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

static void znpb_extract_mod_stem(const char *relpath, char out_name[32])
{
	const char *slash = strrchr(relpath, '/');
	const char *base = slash ? (slash + 1) : relpath;
	size_t blen = strlen(base);

	if (blen > 4U && strcmp(base + blen - 4U, ".nnp") == 0)
		blen -= 4U;
	if (blen >= 32U)
		blen = 31U;
	memcpy(out_name, base, blen);
	out_name[blen] = '\0';
}

static const char *znpb_nnp_pool_name(u8 pool_id)
{
	switch (pool_id) {
	case NNP_POOL_OFFLOAD_LOW:
		return "LOW";
	case NNP_POOL_SANDBOX:
		return "SANDBOX";
	default:
		return "MAIN";
	}
}

static const char *znpb_nnp_anchor_name(u16 anchor_id)
{
	switch (anchor_id) {
	case NNP_ANCHOR_INGRESS_RAW:
		return "INGRESS_RAW";
	case NNP_ANCHOR_L3_PARSED:
		return "L3_PARSED";
	case NNP_ANCHOR_POST_LOOKUP:
		return "POST_LOOKUP";
	case NNP_ANCHOR_EGRESS_PRE:
		return "EGRESS_PRE";
	default:
		return "NONE";
	}
}

static u32 znpb_nnp_pool_used_slots(const struct nnp_runtime *rt, u32 *out_cap)
{
	u32 used = 0U, cap = 0U;
	u16 end_pc;
	int i;

	if (!rt || !rt->base_loaded)
		goto out;
	end_pc = rt->base_hdr.offload_pool_end;
	if (end_pc > rt->reserved_top_slots)
		end_pc -= rt->reserved_top_slots;
	if (end_pc > rt->base_hdr.offload_pool_start)
		cap = end_pc - rt->base_hdr.offload_pool_start;
	for (i = 0; i < NNP_MAX_LOADED_MODS; ++i) {
		if (rt->mods[i].active)
			used += rt->mods[i].alloc_slot_count;
	}
out:
	if (out_cap)
		*out_cap = cap;
	return used;
}

static void znpb_nnp_log_mount(struct znpb_priv *priv, const char *mod_name,
			       u16 alloc_pc)
{
	const struct nnp_runtime *rt = &priv->nnp_rt;
	const struct nnp_loaded_mod *m = NULL;
	u32 cap = 0U, used = znpb_nnp_pool_used_slots(rt, &cap);
	u16 end_pc = alloc_pc, slots = 0U, anc_id = 0U;
	u8 pool_id = NNP_POOL_OFFLOAD_MAIN, prio = 100U;
	int i;

	for (i = 0; i < NNP_MAX_LOADED_MODS; ++i) {
		if (rt->mods[i].active &&
		    strcmp(rt->mods[i].name, mod_name) == 0) {
			m = &rt->mods[i];
			break;
		}
	}
	if (m) {
		slots = m->alloc_slot_count;
		end_pc = m->alloc_start_pc + slots;
		pool_id = m->slot_pool_id;
		if (m->anchor_cnt > 0U) {
			anc_id = m->anchors[0].anchor_id;
			prio = m->anchors[0].priority;
		}
	}
	dev_info(priv->dev,
		 "nnp: mount %s pc=[%u..%u) slots=%u pool=%s anchor=%s prio=%u used=%u/%u mods=%u/%u caps=0x%llx\n",
		 mod_name, alloc_pc, end_pc, slots,
		 znpb_nnp_pool_name(pool_id), znpb_nnp_anchor_name(anc_id),
		 prio, used, cap, rt->loaded_mod_count, NNP_MAX_LOADED_MODS,
		 (unsigned long long)rt->active_mod_caps_mask);
}

static const char *znpb_effective_mc_relpath(const struct znpb_priv *priv,
					     const char *relpath,
					     char *buf, size_t cap)
{
	if (!priv || !relpath || strncmp(relpath, "zte/zx279", 9U) != 0)
		return relpath;
	if (priv->slota_mode) {
		scnprintf(buf, cap, "zte/slota/%s", relpath + 4U);
		return buf;
	}
	if (priv->mc_mode) {
		scnprintf(buf, cap, "zte/mc/%s", relpath + 4U);
		return buf;
	}
	return relpath;
}

int znpb_load_base_live(struct znpb_priv *priv, const char *relpath,
			bool force_unload_nnp)
{
	const struct firmware *fw = NULL;
	struct znpb_nnp_ops_ctx oc;
	struct nnp_hw_ops ops;
	char mc_rel[128];
	const char *eff_rel;
	u8 *owned_copy;
	int ret;

	if (!priv || !relpath)
		return -EINVAL;
	eff_rel = znpb_effective_mc_relpath(priv, relpath, mc_rel, sizeof(mc_rel));
	ret = nnp_validate_fw_relpath(eff_rel, true);
	if (ret)
		return ret;

	ret = request_firmware(&fw, eff_rel, priv->dev);
	if (ret) {
		dev_err(priv->dev, "load_base(%s): request_firmware failed: %d\n",
			eff_rel, ret);
		return ret;
	}
	relpath = eff_rel;
	owned_copy = kmemdup(fw->data, fw->size, GFP_KERNEL);
	if (!owned_copy) {
		release_firmware(fw);
		return -ENOMEM;
	}

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);

	znpb_nnp_init_ops(priv, &oc, &ops, true);
	ret = nnp_runtime_load_base(&priv->nnp_rt, &ops, fw->data, fw->size,
				    owned_copy, force_unload_nnp);
	if (ret) {
		kfree(owned_copy);
		dev_err(priv->dev, "load_base(%s) rejected/rolled-back: %d\n",
			relpath, ret);
	} else {
		memset(priv->spa_sandbox_armed, 0, sizeof(priv->spa_sandbox_armed));
		priv->fw_crc32 = znpb_crc32_ieee_bytes(fw->data, fw->size);
		priv->fw_first_pc = priv->nnp_rt.base_hdr.base_zone_end_pc;
		priv->manifest_wcet = priv->nnp_rt.base_hdr.base_wcet_cycles;
		priv->reload_generation = priv->nnp_rt.reload_generation;
		priv->hw_ready = true;
		dev_info(priv->dev,
			 "nnp: base #%u fw=%s profile=%.23s pool=[%u..%u) caps=0x%llx\n",
			 priv->reload_generation, relpath,
			 priv->nnp_rt.base_hdr.profile_prefix,
			 priv->fw_first_pc,
			 priv->nnp_rt.base_hdr.offload_pool_end -
			 priv->nnp_rt.reserved_top_slots,
			 (unsigned long long)priv->nnp_rt.base_hdr.builtin_caps_mask);
	}

	mutex_unlock(&priv->np_ind_lock);
	if (!ret)
		znpb_flow_offload_sync_caps_locked(priv, true);
	mutex_unlock(&priv->datapath_lock);
	release_firmware(fw);
	return ret;
}

int znpb_load_nnp_live(struct znpb_priv *priv, const char *relpath)
{
	const struct firmware *fw = NULL;
	struct znpb_nnp_ops_ctx oc;
	struct nnp_hw_ops ops;
	char mc_rel[128];
	const char *eff_rel;
	char mod_name[32];
	u16 alloc_pc = 0U;
	int ret;

	if (!priv || !relpath)
		return -EINVAL;
	eff_rel = znpb_effective_mc_relpath(priv, relpath, mc_rel, sizeof(mc_rel));
	ret = nnp_validate_fw_relpath(eff_rel, false);
	if (ret)
		return ret;
	znpb_extract_mod_stem(eff_rel, mod_name);

	ret = request_firmware(&fw, eff_rel, priv->dev);
	if (ret) {
		dev_err(priv->dev, "load_nnp(%s): request_firmware failed: %d\n",
			eff_rel, ret);
		return ret;
	}
	relpath = eff_rel;

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);

	znpb_nnp_init_ops(priv, &oc, &ops, false);
	ret = nnp_runtime_load_nnp(&priv->nnp_rt, &ops, mod_name,
				   fw->data, fw->size, &alloc_pc);
	if (ret) {
		dev_err(priv->dev, "nnp: mount %s failed: %d\n", relpath, ret);
	} else {
		znpb_nnp_log_mount(priv, mod_name, alloc_pc);
	}

	mutex_unlock(&priv->np_ind_lock);
	if (!ret)
		znpb_flow_offload_sync_caps_locked(priv, false);
	mutex_unlock(&priv->datapath_lock);
	release_firmware(fw);
	return ret;
}

int znpb_unload_nnp_live(struct znpb_priv *priv, const char *mod_name_or_all)
{
	struct znpb_nnp_ops_ctx oc;
	struct nnp_hw_ops ops;
	int ret;

	if (!priv || !mod_name_or_all || !mod_name_or_all[0])
		return -EINVAL;

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);

	znpb_nnp_init_ops(priv, &oc, &ops, true);
	ret = nnp_runtime_unload_nnp(&priv->nnp_rt, &ops, mod_name_or_all);
	if (ret) {
		dev_err(priv->dev, "nnp: unload %s failed: %d\n",
			mod_name_or_all, ret);
	} else {
		u32 cap = 0U, used = znpb_nnp_pool_used_slots(&priv->nnp_rt, &cap);

		dev_info(priv->dev,
			 "nnp: unload %s used=%u/%u mods=%u/%u caps=0x%llx\n",
			 mod_name_or_all, used, cap,
			 priv->nnp_rt.loaded_mod_count, NNP_MAX_LOADED_MODS,
			 (unsigned long long)priv->nnp_rt.active_mod_caps_mask);
	}

	mutex_unlock(&priv->np_ind_lock);
	if (!ret)
		znpb_flow_offload_sync_caps_locked(priv, false);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

static void znpb_scrub_custom_sdts_locked(struct znpb_priv *priv)
{
	static const u32 zero_node[2] = { 0U, 0U };
	u32 i;

	if (!priv->pps_base)
		return;

	for (i = 0; i < priv->custom_sdt_count && i < ZNPB_MAX_CUSTOM_SDTS; ++i) {
		const struct znpb_parsed_sdt *s = &priv->custom_sdts[i];

		if (s->storage_kind == ZNPB_STORAGE_ERAM && s->depth &&
		    s->row_bytes >= 16U) {
			u32 blks = s->depth * (u32)(s->row_bytes / 16U);

			(void)znpb_eram_zero_range(priv, s->base_blk, blks);
			(void)znpb_smmu0_write(priv, s->sdt_no, zero_node, 2,
					       ZNPB_SMMU0_CMD_SDT_ERAM);
		}
	}

	if (priv->se_hash_mem) {
		memset_io(priv->se_hash_mem, 0, ZNPB_SE_HASH_REQ_SIZE);
		wmb();
	}

	for (i = 0; i < ZNPB_MAX_CUSTOM_SDTS; ++i)
		(void)znpb_se_parser_write(priv, (u16)(i | 0x8000U),
					   zero_node, 2);

	memset(priv->custom_sdts, 0, sizeof(priv->custom_sdts));
	priv->custom_sdt_count = 0;
}

void znpb_hw_quiesce(struct znpb_priv *priv)
{
	u32 max_pc = priv->is_zx279132 ? ZNPB_ZX279132_MAX_PC : ZNPB_ZX279133_MAX_PC;
	u32 tail_base = max_pc - ZNPB_TAIL80_SLOTS;
	void __iomem *xmac0, *xmac1, *idm;
	u32 agclk, i;

	if (!priv->nppt_base)
		return;

	mutex_lock(&priv->np_ind_lock);
	xmac0 = priv->nppt_base + ZNPB_XMAC0_BASE;
	xmac1 = priv->nppt_base + ZNPB_XMAC1_BASE;
	idm = priv->nppt_base + ZNPB_IDM_BASE;

	writel(0U, priv->nppt_base + 0x342c0U);
	writel(0U, priv->nppt_base + 0x342c4U);
	writel(readl(xmac0 + ZNPB_XMAC_RX_CTRL) & ~ZNPB_XMAC_ENABLE,
	       xmac0 + ZNPB_XMAC_RX_CTRL);
	writel(readl(xmac1 + ZNPB_XMAC_RX_CTRL) & ~ZNPB_XMAC_ENABLE,
	       xmac1 + ZNPB_XMAC_RX_CTRL);
	writel(readl(xmac0 + ZNPB_XMAC_TX_CTRL) & ~ZNPB_XMAC_ENABLE,
	       xmac0 + ZNPB_XMAC_TX_CTRL);
	writel(readl(xmac1 + ZNPB_XMAC_TX_CTRL) & ~ZNPB_XMAC_ENABLE,
	       xmac1 + ZNPB_XMAC_TX_CTRL);
	for (i = 0; i < 4U; ++i)
		znpb_smac_link_down(priv, i);
	if (!priv->is_zx279132)
		writel(0U, priv->nppt_base + ZNPB_ROUTE_CTRL);

	if (priv->hw_ready) {
		for (i = 0; i < 64U; ++i) {
			u32 v = 0;

			if (i == ZNPB_SPA_RESERVED_MEM_ID)
				continue;
			if (!znpb_spa_indirect_read(priv, i, 0, &v))
				(void)znpb_spa_indirect_write(priv, i, 0,
							      v & ~BIT(0));
		}
		usleep_range(20, 30);
	}

	writel(priv->is_zx279132 ? 0x03ffffffU : 0x07ffffffU, idm + 0x0040U);
	writel(readl(idm + 0x0000U) & ~BIT(28), idm + 0x0000U);
	writel(0U, idm + 0x0070U);
	writel(0U, idm + 0x0004U);
	writel(0U, idm + 0x0008U);
	writel(0U, idm + 0x0100U);

	if (priv->pps_base && (priv->custom_sdt_count || priv->hw_ready))
		znpb_scrub_custom_sdts_locked(priv);

	znpb_route_clk_set(priv, false);
	if (priv->hw_ready && priv->pps_base) {
		agclk = znpb_pps_agclk_get(priv, ZNPB_PPS_AGCLK_PPU_CORE);
		(void)znpb_ppu_scrub_idle_range(priv, 0, tail_base);
		znpb_pps_agclk_put(priv, agclk);
	}
	writel(0U, priv->nppt_base + ZNPB_BMU_ENABLE);
	if (priv->nnp_rt.active_base_blob) {
		nnp_runtime_free_blob(priv->nnp_rt.active_base_blob);
		priv->nnp_rt.active_base_blob = NULL;
		priv->nnp_rt.active_base_blob_len = 0U;
	}
	priv->hw_ready = false;
	mutex_unlock(&priv->np_ind_lock);
}

void znpb_hw_prepare_gephy_smac(struct znpb_priv *priv)
{
	void __iomem *reset = priv->nppt_base + ZNPB_SYS_SOFT_RESET;
	unsigned int idx;
	u32 val;

	/* Enable 25MHz internal GEPHY refclk at cold boot before MDIO/PHY init */
	writel(readl(priv->nppt_base + ZNPB_GEPHY_REFCLK_REG) | BIT(12),
	       priv->nppt_base + ZNPB_GEPHY_REFCLK_REG);
	usleep_range(2000, 3000);

	/* Pre-initialize internal SMAC0..3 out of reset (matching OEM hardware_prepare) */
	for (idx = 0U; idx <= 3U; ++idx) {
		void __iomem *smac = priv->nppt_base + ZNPB_SMAC_BASE(idx);
		void __iomem *runt_reg = priv->nppt_base + 0x0034U + 4U * idx;

		writel(readl(priv->nppt_base + 0x0014U + 4U * idx) &
		       ~GENMASK(25, 23),
		       priv->nppt_base + 0x0014U + 4U * idx);
		val = readl(runt_reg);
		if (!val)
			val = 0x01010080U;
		writel(val & ~BIT(18), runt_reg);

		writel(0U, priv->nppt_base + ZNPB_SMAC_SOPC_SEND_EN(idx));
		writel(0x00ba2200U, smac + 0x0000U);
		val = readl(reset);
		writel(val & ~BIT(idx), reset);
		usleep_range(500, 800);
		writel(val | BIT(idx), reset);
		writel(0x00003fffU, smac + 0x0004U);
		writel(0x80000001U, smac + 0x0008U);
		writel(0xffff0006U, smac + 0x0018U);
		writel(0x00011200U, smac + 0x00e0U);
	}
}

void znpb_smac_link_up(struct znpb_priv *priv, unsigned int smac_idx,
		       int speed, int duplex)
{
	void __iomem *smac = priv->nppt_base + ZNPB_SMAC_BASE(smac_idx);
	void __iomem *reset = priv->nppt_base + ZNPB_SYS_SOFT_RESET;
	void __iomem *runt_reg = priv->nppt_base + 0x0034U + 4U * smac_idx;
	u32 conf = 0x00fa2203U;
	u32 gate, val;

	writel(readl(priv->nppt_base + ZNPB_GEPHY_REFCLK_REG) | BIT(12),
	       priv->nppt_base + ZNPB_GEPHY_REFCLK_REG);
	writel(readl(priv->nppt_base + 0x0014U + 4U * smac_idx) & ~GENMASK(25, 23),
	       priv->nppt_base + 0x0014U + 4U * smac_idx);

	/* FG-062: Clear SMAC runt-error mask BIT(18) (greg_smac_mask_runt_err) */
	val = readl(runt_reg);
	if (!val)
		val = 0x01010080U;
	writel(val & ~BIT(18), runt_reg);

	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SOPC);
	writel(0U, priv->nppt_base + ZNPB_SMAC_SOPC_SEND_EN(smac_idx));
	writel(0x00ba2200U, smac + 0x0000U);

	val = readl(reset);
	writel(val & ~BIT(smac_idx), reset);
	usleep_range(1718, 1818);
	writel(val | BIT(smac_idx), reset);

	writel(0x00003fffU, smac + 0x0004U);
	writel(0x80000001U, smac + 0x0008U);
	writel(0xffff0006U, smac + 0x0018U);
	writel(0x00011200U, smac + 0x00e0U);
	writel(readl(smac + 0x0b00U) | BIT(9), smac + 0x0b00U);
	writel(readl(smac + 0x0d00U) | BIT(1), smac + 0x0d00U);
	writel(readl(smac + 0x0d30U) | BIT(5), smac + 0x0d30U);

	if (speed == SPEED_1000)
		conf = (duplex == DUPLEX_FULL) ? ((conf & ~0x8000U) | 0x2000U) :
						 (conf & ~0xa000U);
	else if (speed == SPEED_100)
		conf = (duplex == DUPLEX_FULL) ? (conf | 0xe000U) :
						 ((conf & ~0x2000U) | 0xc000U);
	else
		conf = (duplex == DUPLEX_FULL) ? ((conf & ~0x4000U) | 0xa000U) :
						 ((conf & ~0x6000U) | 0x8000U);
	writel(conf, smac + 0x0000U);

	val = readl(priv->nppt_base + ZNPB_SOPC_DUPLEX_REG);
	if (duplex == DUPLEX_HALF)
		val |= BIT(smac_idx);
	else
		val &= ~BIT(smac_idx);
	writel(val, priv->nppt_base + ZNPB_SOPC_DUPLEX_REG);

	(void)readl_poll_timeout(priv->nppt_base + ZNPB_SMAC_SOPC_READY(smac_idx),
				 val, val & BIT(0), 100, 10000);
	usleep_range(4295, 4395);
	writel(1U, priv->nppt_base + ZNPB_SMAC_SOPC_SEND_EN(smac_idx));
	znpb_nppt_gate_put(priv, gate);
}

void znpb_smac_link_down(struct znpb_priv *priv, unsigned int smac_idx)
{
	void __iomem *smac = priv->nppt_base + ZNPB_SMAC_BASE(smac_idx);

	writel(0U, priv->nppt_base + ZNPB_SMAC_SOPC_SEND_EN(smac_idx));
	writel(readl(smac + 0x0000U) & ~(BIT(0) | BIT(1)), smac + 0x0000U);
}

/* === W3-G64: Runtime TM/SSCH (FG-131) & PLCR (PPS+0x58000 / SDT 26) === */
static void znpb_tm_sync_ssch_shaper_enable_locked(struct znpb_priv *priv)
{
	u32 port_en_mask = 0U;
	u32 qen0 = 0U, qen1 = 0U;
	u32 cfg;
	unsigned int i;

	for (i = 0; i < NNP_TM_UNI_HW_PORT_MAX; ++i) {
		if (priv->ssch_port_rate_kbps[i] != 0U)
			port_en_mask |= BIT(i + 2U);
	}
	for (i = 0; i < NNP_TM_UNI_HW_PORT_MAX * NNP_SSCH_QUEUES_PER_PORT; ++i) {
		if (priv->ssch_queue_rate_kbps[i] != 0U) {
			if (i < 32U)
				qen0 |= BIT(i);
			else
				qen1 |= BIT(i - 32U);
		}
	}
	cfg = readl(priv->nppt_base + ZNPB_SSCH_CFG) & ~GENMASK(13, 0);
	cfg |= 0x3002U | port_en_mask;
	if (port_en_mask != 0U || qen0 != 0U || qen1 != 0U)
		cfg |= BIT(0);
	writel(cfg, priv->nppt_base + ZNPB_SSCH_CFG);
	writel(qen0, priv->nppt_base + ZNPB_SSCH_QEN0);
	writel(qen1, priv->nppt_base + ZNPB_SSCH_QEN1);
}

static void znpb_tm_read_ssch_clock_params(struct znpb_priv *priv,
					   u32 *out_spend, u32 *out_fill_ticks,
					   u32 *out_clk_hz)
{
	u32 spend = readl(priv->nppt_base + ZNPB_SSCH_SPEND_BYTE) & 0xffffU;
	u32 fticks = readl(priv->nppt_base + ZNPB_SSCH_FILL_TIME) & GENMASK(17, 0);
	unsigned long nppt_hz = zx279133_nppt_rate_get();
	u32 tm_hz;

	/* ZX279132 SSCH runs on nppt_hz (500 MHz stock); ZX279133 runs on woe1-wclk*768/1000 (307.2 MHz stock) */
	if (priv->is_zx279132) {
		tm_hz = nppt_hz ? (u32)nppt_hz : 500000000U;
	} else {
		u64 hz = nppt_hz ? div64_u64(307200000ULL * (u64)nppt_hz, 416666666ULL)
				 : 307200000ULL;
		tm_hz = (u32)hz;
	}

	*out_spend = spend ? spend : NNP_SSCH_DEFAULT_SPEND_BYTE;
	*out_fill_ticks = fticks ? fticks : NNP_SSCH_DEFAULT_FILL_TICKS;
	*out_clk_hz = tm_hz ? tm_hz : 307200000U;
}

static u32 znpb_plcr_scaled_tick_div(struct znpb_priv *priv)
{
	unsigned long vco = zx279133_p1376_rate_get();
	unsigned long stock_vco = zx279133_p1376_stock_rate_get();
	u64 div;

	(void)priv;
	if (!vco || !stock_vco || vco == stock_vco)
		return (u32)NNP_PLCR_DEFAULT_DIV;
	div = div64_u64((u64)NNP_PLCR_DEFAULT_DIV * vco + (stock_vco >> 1),
			stock_vco);
	return clamp_t(u32, (u32)div, 1U, 0xffffU);
}

int znpb_tm_configure_port_shaper_locked(struct znpb_priv *priv, u8 uni_hw_port,
					 u32 rate_kbps)
{
	u8 ssch_port = 0U;
	u32 spend, fticks, clk_hz, fill = 0U, max_bkt = 0U;
	u32 gate;
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	lockdep_assert_held(&priv->datapath_lock);
	ret = nnp_tm_uni_hw_port_to_ssch(uni_hw_port, &ssch_port);
	if (ret)
		return ret;

	mutex_lock(&priv->np_ind_lock);
	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SCH);
	znpb_tm_read_ssch_clock_params(priv, &spend, &fticks, &clk_hz);
	ret = nnp_tm_compile_ssch_shaper_kbps(rate_kbps, spend, clk_hz, fticks,
					      &fill, &max_bkt);
	if (!ret) {
		/* Quiesce port shaper bit before replacing indirect RAM */
		writel(readl(priv->nppt_base + ZNPB_SSCH_CFG) & ~BIT(ssch_port + 2U),
		       priv->nppt_base + ZNPB_SSCH_CFG);
		ret = znpb_ssch_ind_write(priv, 1, ssch_port, fill);
	}
	if (!ret)
		ret = znpb_ssch_ind_write(priv, 2, ssch_port, max_bkt);
	if (!ret) {
		priv->ssch_port_rate_kbps[ssch_port] = rate_kbps;
		znpb_tm_sync_ssch_shaper_enable_locked(priv);
	}
	znpb_nppt_gate_put(priv, gate);
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

int znpb_tm_configure_port_shaper(struct znpb_priv *priv, u8 uni_hw_port,
				  u32 rate_kbps)
{
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	ret = znpb_tm_configure_port_shaper_locked(priv, uni_hw_port,
						   rate_kbps);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_tm_configure_queue_shaper_locked(struct znpb_priv *priv,
					  u8 uni_hw_port, u8 qid,
					  u32 rate_kbps, u16 dwrr_weight)
{
	u8 qidx = 0U;
	u32 spend, fticks, clk_hz, fill = 0U, max_bkt = 0U;
	u32 gate;
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	lockdep_assert_held(&priv->datapath_lock);
	ret = nnp_tm_uni_queue_to_ssch_qidx(uni_hw_port, qid, &qidx);
	if (ret)
		return ret;

	mutex_lock(&priv->np_ind_lock);
	gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SCH);
	znpb_tm_read_ssch_clock_params(priv, &spend, &fticks, &clk_hz);
	ret = nnp_tm_compile_ssch_shaper_kbps(rate_kbps, spend, clk_hz, fticks,
					      &fill, &max_bkt);
	if (!ret && dwrr_weight != 0U)
		ret = znpb_ssch_ind_write(priv, 0, qidx, (u32)dwrr_weight);
	if (!ret)
		ret = znpb_ssch_ind_write(priv, 3, qidx, fill);
	if (!ret)
		ret = znpb_ssch_ind_write(priv, 4, qidx, max_bkt);
	if (!ret) {
		priv->ssch_queue_rate_kbps[qidx] = rate_kbps;
		znpb_tm_sync_ssch_shaper_enable_locked(priv);
	}
	znpb_nppt_gate_put(priv, gate);
	mutex_unlock(&priv->np_ind_lock);
	return ret;
}

int znpb_tm_configure_queue_shaper(struct znpb_priv *priv, u8 uni_hw_port,
				   u8 qid, u32 rate_kbps, u16 dwrr_weight)
{
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	ret = znpb_tm_configure_queue_shaper_locked(priv, uni_hw_port, qid,
						    rate_kbps, dwrr_weight);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_tm_set_ssch_mode_locked(struct znpb_priv *priv, u8 uni_hw_port,
				 u8 sp_mask8)
{
	u8 ssch_port = 0U;
	u32 mode0, mode1;
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	lockdep_assert_held(&priv->datapath_lock);
	ret = nnp_tm_uni_hw_port_to_ssch(uni_hw_port, &ssch_port);
	if (ret)
		return ret;

	mode0 = readl(priv->nppt_base + ZNPB_SSCH_MODE0);
	mode1 = readl(priv->nppt_base + ZNPB_SSCH_MODE1);
	ret = nnp_tm_update_ssch_mode_regs(uni_hw_port, sp_mask8,
					   &mode0, &mode1);
	if (!ret) {
		writel(mode0, priv->nppt_base + ZNPB_SSCH_MODE0);
		writel(mode1, priv->nppt_base + ZNPB_SSCH_MODE1);
		priv->ssch_port_sp_mask[ssch_port] = sp_mask8;
	}
	return ret;
}

int znpb_tm_set_ssch_mode(struct znpb_priv *priv, u8 uni_hw_port, u8 sp_mask8)
{
	int ret;

	if (!priv || !priv->nppt_base)
		return -ENODEV;
	mutex_lock(&priv->datapath_lock);
	ret = znpb_tm_set_ssch_mode_locked(priv, uni_hw_port, sp_mask8);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

int znpb_tm_configure_companion_port(struct znpb_priv *priv, u8 uni_hw_port,
				     u32 rate_kbps, bool q5_sp_strict)
{
	int ret;

	ret = znpb_tm_configure_port_shaper(priv, uni_hw_port, rate_kbps);
	if (ret)
		return ret;
	return znpb_tm_set_ssch_mode(priv, uni_hw_port,
				     q5_sp_strict ? (u8)BIT(5) : 0U);
}

int znpb_plcr_configure_meter(struct znpb_priv *priv, u16 meter_id,
			      u32 cir_kbps, u32 pir_kbps, u32 burst_ms)
{
	u32 eram_idx = 0U;
	u32 words[4];
	u8 raw16[16];
	unsigned int k;
	int ret;

	if (!priv || !priv->pps_base)
		return -ENODEV;
	ret = nnp_plcr_resolve_eram_index(priv->is_zx279132,
					  meter_id, &eram_idx);
	if (ret)
		return ret;
	ret = nnp_plcr_encode_eram_entry(cir_kbps, pir_kbps, burst_ms, words);
	if (ret)
		return ret;
	for (k = 0U; k < 4U; ++k)
		put_unaligned_le32(words[k], &raw16[4U * k]);

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);
	ret = znpb_eram_write_verify_blk16(priv, eram_idx, raw16);
	if (!ret && (cir_kbps != 0U || pir_kbps != 0U)) {
		writel(znpb_plcr_scaled_tick_div(priv),
		       priv->pps_base + ZNPB_PPS_PLCR_TICK_DIV);
		writel(readl(priv->pps_base + ZNPB_PPS_PLCR_CFG) | BIT(0),
		       priv->pps_base + ZNPB_PPS_PLCR_CFG);
		priv->plcr_configured_count++;
	}
	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
	return ret;
}

void znpb_oc_recalibrate(struct znpb_priv *priv)
{
	u32 spend, fticks, clk_hz, fill, max_bkt, gate;
	unsigned int i;

	if (!priv)
		return;

	mutex_lock(&priv->datapath_lock);
	mutex_lock(&priv->np_ind_lock);

	if (priv->pps_base && priv->plcr_configured_count > 0U)
		writel(znpb_plcr_scaled_tick_div(priv),
		       priv->pps_base + ZNPB_PPS_PLCR_TICK_DIV);

	if (priv->nppt_base) {
		znpb_tm_read_ssch_clock_params(priv, &spend, &fticks, &clk_hz);
		gate = znpb_nppt_gate_get(priv, ZNPB_NPPT_GATE_SCH);
		for (i = 0U; i < NNP_TM_UNI_HW_PORT_MAX; ++i) {
			u32 kbps = priv->ssch_port_rate_kbps[i];

			if (!kbps)
				continue;
			if (!nnp_tm_compile_ssch_shaper_kbps(kbps, spend, clk_hz,
							     fticks, &fill,
							     &max_bkt)) {
				znpb_ssch_ind_write(priv, 1, (u8)i, fill);
				znpb_ssch_ind_write(priv, 2, (u8)i, max_bkt);
			}
		}
		for (i = 0U;
		     i < NNP_TM_UNI_HW_PORT_MAX * NNP_SSCH_QUEUES_PER_PORT;
		     ++i) {
			u32 kbps = priv->ssch_queue_rate_kbps[i];

			if (!kbps)
				continue;
			if (!nnp_tm_compile_ssch_shaper_kbps(kbps, spend, clk_hz,
							     fticks, &fill,
							     &max_bkt)) {
				znpb_ssch_ind_write(priv, 3, (u8)i, fill);
				znpb_ssch_ind_write(priv, 4, (u8)i, max_bkt);
			}
		}
		znpb_nppt_gate_put(priv, gate);
	}

	mutex_unlock(&priv->np_ind_lock);
	mutex_unlock(&priv->datapath_lock);
}
