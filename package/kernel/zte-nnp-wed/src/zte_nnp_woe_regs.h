/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zte_nnp_woe_regs.h — Silicon-Verified `ZX279133` & `ZX279132` WOE Register Map
 * and Byte-Exact `32 MiB woe_ddr` Static Partition Ledger (`v3.0`).
 *
 * Grounded against:
 *   - `03-SOC-HW-REGISTERS-AND-DEFAULTS.md` (`woe@19200000` / `WOE0/1`)
 *   - OEM `.data`-verified register offsets (`+0x4000..+0x5380` on `ZX279133`,
 *     `+0x000..+0x980` per core on `ZX279132`).
 *
 * Zero C bitfields (`FG-030`). Strict `__be32/__be16/__le32/__le16` isolation.
 */
#ifndef _ZTE_NNP_WOE_REGS_H
#define _ZTE_NNP_WOE_REGS_H

#ifdef __KERNEL__
#include <linux/build_bug.h>
#include <linux/types.h>
#define ZTE_WOE_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#include <stdint.h>
#define ZTE_WOE_STATIC_ASSERT(c, m) _Static_assert(c, m)
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint16_t __be16;
typedef uint32_t __be32;
#endif

/* =========================================================================
 * 1. `32 MiB woe_ddr` Zero-Overlap Static Memory Ledger (`0x02000000` bytes)
 *    0x0c00000 + 0x0080000 + 0x0040000 + 0x0b60000 + 0x07e0000 == 0x02000000
 * ========================================================================= */
#define ZTE_NNP_WOE_DDR_TOTAL_BYTES	0x02000000U /* 32 MiB exact */
#define ZTE_NNP_WOE_132_MIN_DDR_BYTES	0x01000000U /* 16 MiB minimum on 132 */
#define ZTE_NNP_WOE_132_DMA_CEILING_PA	0x9ba00000U /* HAL-04: 132 WOE PA < 0x9ba00000 */
#define ZTE_NNP_WOE_132_PCIE_BAR0_MIN	0x20000000U /* HAL-05: 132 PCIe0/2/1 bus BAR0 window */
#define ZTE_NNP_WOE_132_PCIE_BAR0_MAX	0x4fffffffU

/* Region 0: `[0x0000000 .. 0x0c00000)` (12 MiB) — 3 Bands x 2048 x 2 KiB TX Pool */
#define ZTE_NNP_WOE_TX_POOL_OFF		0x00000000U
#define ZTE_NNP_WOE_TX_BAND_SLOTS	2048U
#define ZTE_NNP_WOE_TX_SLOT_BYTES	2048U
#define ZTE_NNP_WOE_TX_BAND_POOL_BYTES	(ZTE_NNP_WOE_TX_BAND_SLOTS * ZTE_NNP_WOE_TX_SLOT_BYTES)
#define ZTE_NNP_WOE_TX_POOL_TOTAL_BYTES	(3U * ZTE_NNP_WOE_TX_BAND_POOL_BYTES) /* 0x00c00000 */

/* Region 1: `[0x0c00000 .. 0x0c80000)` (512 KiB) — 3 Bands x 168 KiB Internal Rings */
#define ZTE_NNP_WOE_RINGS_OFF		0x00c00000U
#define ZTE_NNP_WOE_RINGS_REGION_BYTES	0x00080000U /* 512 KiB */
#define ZTE_NNP_WOE_RING_DEPTH_MAX	2048U
#define ZTE_NNP_WOE_CPU_DMAD_DEPTH	128U
#define ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES	128U        /* Bounce slot for host 32B/76B TXWI */
#define ZTE_NNP_WOE_MTK_TXD_BYTES	76U
#define ZTE_NNP_WOE_QCA_TXD_BYTES	32U
#define ZTE_NNP_WOE_BAND_BUF_RING_OFF	0x00000000U /* 2048 * 4B  = 0x02000 */
#define ZTE_NNP_WOE_BAND_TOK_RING_OFF	0x00002000U /* 2048 * 2B  = 0x01000 */
#define ZTE_NNP_WOE_BAND_CPU_DMAD_OFF	0x00003000U /* 128  * 16B = 0x00800 */
#define ZTE_NNP_WOE_BAND_EXT_DMAD_OFF	0x00003800U /* 128  * 16B = 0x00800 */
#define ZTE_NNP_WOE_BAND_TXD_RING_OFF	0x00004000U /* 2048 * 76B = 0x26000 */
#define ZTE_NNP_WOE_BAND_RING_STRIDE	0x0002a000U /* 168 KiB per band */

/*
 * Region 2: `[0x0c80000 .. 0x0cc0000)` (256 KiB):
 *   - `[+0x00000 .. +0x08000)` (32 KiB): ZX279133 Global TKPLA (`4096 x 8B` LE)
 *   - `[+0x08000 .. +0x14000)` (48 KiB): 3 Bands x `128 x 128B` CPU_DMAD TXWI Bounce
 *   (On ZX279132, CPU_DMAD TXWI Bounce sits at `0x00854000 .. 0x0085c000` inside
 *    the unused tail of the `512 KiB` rings region `[0x00800000 .. 0x00880000)`.)
 */
#define ZTE_NNP_WOE_TKPLA_OFF		0x00c80000U
#define ZTE_NNP_WOE_TKPLA_REGION_BYTES	0x00040000U /* 256 KiB */
#define ZTE_NNP_WOE_TKPLA_DEPTH		4096U
#define ZTE_NNP_WOE_TKPLA_ENTRY_BYTES	8U
#define ZTE_NNP_WOE_TKPLA_RING_BYTES	(ZTE_NNP_WOE_TKPLA_DEPTH * ZTE_NNP_WOE_TKPLA_ENTRY_BYTES)
#define ZTE_NNP_WOE_133_TXWI_BOUNCE_OFF	(ZTE_NNP_WOE_TKPLA_OFF + 0x00008000U)
#define ZTE_NNP_WOE_132_TXWI_BOUNCE_OFF	(0x00800000U + 2U * ZTE_NNP_WOE_BAND_RING_STRIDE)
#define ZTE_NNP_WOE_BAND_TXWI_BYTES	(ZTE_NNP_WOE_CPU_DMAD_DEPTH * ZTE_NNP_WOE_CPU_TXWI_SLOT_BYTES)
/* ZX279133 IDM_WOE_BP minimum hardware modulus is 4096 x 4B = 16 KiB per band */
#define ZTE_NNP_WOE_133_BUF_RING_DEPTH	4096U
#define ZTE_NNP_WOE_133_BUF_RING_BYTES	(ZTE_NNP_WOE_133_BUF_RING_DEPTH * 4U)
#define ZTE_NNP_WOE_133_BUF_RING_OFF	(ZTE_NNP_WOE_133_TXWI_BOUNCE_OFF + \
					 3U * ZTE_NNP_WOE_BAND_TXWI_BYTES)
/* ZX279133 uncached WC WFDMA TX_DMAD ring: 3 x 2048 x 16B = 96 KiB (zero cache alias) */
#define ZTE_NNP_WOE_133_WFDMA_TX_DMAD_BYTES (ZTE_NNP_WOE_RING_DEPTH_MAX * 16U)
#define ZTE_NNP_WOE_133_WFDMA_TX_DMAD_OFF (ZTE_NNP_WOE_133_BUF_RING_OFF + \
					   3U * ZTE_NNP_WOE_133_BUF_RING_BYTES)

/* Region 3: `[0x0cc0000 .. 0x1820000)` (11,648 KiB) — 32 x 364 KiB RX BA Reorder */
#define ZTE_NNP_WOE_REORDER_OFF		0x00cc0000U
#define ZTE_NNP_WOE_REORDER_BAIDS	32U
#define ZTE_NNP_WOE_REORDER_STRIDE_133	0x0005b000U /* 364 KiB (256-pkt window) */
#define ZTE_NNP_WOE_REORDER_STRIDE_132	0x0005a800U /* 362 KiB silicon stride on ZX279132 */
#define ZTE_NNP_WOE_REORDER_TOTAL_133	(ZTE_NNP_WOE_REORDER_BAIDS * ZTE_NNP_WOE_REORDER_STRIDE_133)
#define ZTE_NNP_WOE_REORDER_TOTAL_132	(ZTE_NNP_WOE_REORDER_BAIDS * ZTE_NNP_WOE_REORDER_STRIDE_132)
#define ZTE_NNP_WOE_132_RX_SLAB_32M_OFF	0x01400000U /* 256 KiB aligned after 32x362 KiB reorder */

/* Region 4: `[0x1820000 .. 0x2000000)` (8,064 KiB) — 4032 x 2 KiB RX_SLAB (256 KiB chunks) */
#define ZTE_NNP_WOE_RX_SLAB_OFF		0x01820000U
#define ZTE_NNP_WOE_RX_SLAB_SLOTS	4032U
#define ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES	2048U
#define ZTE_NNP_WOE_RX_SLAB_TOTAL_BYTES	(ZTE_NNP_WOE_RX_SLAB_SLOTS * ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES)
#define ZTE_NNP_WOE_QUAR_CHUNK_BYTES	0x00040000U /* 256 KiB quarantine unit (128 slots) */
#define ZTE_NNP_WOE_QUAR_CHUNK_SLOTS	(ZTE_NNP_WOE_QUAR_CHUNK_BYTES / ZTE_NNP_WOE_RX_SLAB_SLOT_BYTES)
#define ZTE_NNP_WOE_QUAR_FULL_CHUNKS	31U         /* 31 * 256 KiB + 128 KiB tail */
#define ZTE_NNP_WOE_QUAR_TOTAL_CHUNKS	32U

ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_TX_POOL_OFF + ZTE_NNP_WOE_TX_POOL_TOTAL_BYTES ==
		      ZTE_NNP_WOE_RINGS_OFF,
		      "TX pool must end cleanly at RINGS_OFF");
ZTE_WOE_STATIC_ASSERT(3U * ZTE_NNP_WOE_BAND_RING_STRIDE <=
		      ZTE_NNP_WOE_RINGS_REGION_BYTES,
		      "3-band internal WOE rings must fit in 512 KiB");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_RINGS_OFF + ZTE_NNP_WOE_RINGS_REGION_BYTES ==
		      ZTE_NNP_WOE_TKPLA_OFF,
		      "RINGS region must end cleanly at TKPLA_OFF");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_TKPLA_RING_BYTES +
		      3U * ZTE_NNP_WOE_BAND_TXWI_BYTES +
		      3U * ZTE_NNP_WOE_133_BUF_RING_BYTES +
		      3U * ZTE_NNP_WOE_133_WFDMA_TX_DMAD_BYTES <=
		      ZTE_NNP_WOE_TKPLA_REGION_BYTES,
		      "TKPLA 32 KiB + TXWI 48 KiB + 133 BUF_RING 48 KiB + TX_DMAD 96 KiB must fit in 256 KiB region");
ZTE_WOE_STATIC_ASSERT(2U * ZTE_NNP_WOE_BAND_RING_STRIDE +
		      2U * ZTE_NNP_WOE_BAND_TXWI_BYTES <=
		      ZTE_NNP_WOE_RINGS_REGION_BYTES,
		      "ZX279132 2-band rings + 32 KiB TXWI bounce must fit in 512 KiB");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_TKPLA_OFF + ZTE_NNP_WOE_TKPLA_REGION_BYTES ==
		      ZTE_NNP_WOE_REORDER_OFF,
		      "TKPLA region must end cleanly at REORDER_OFF");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_REORDER_OFF + ZTE_NNP_WOE_REORDER_TOTAL_133 ==
		      ZTE_NNP_WOE_RX_SLAB_OFF,
		      "32 x 364 KiB BA reorder must end cleanly at RX_SLAB_OFF");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_WOE_RX_SLAB_OFF + ZTE_NNP_WOE_RX_SLAB_TOTAL_BYTES ==
		      ZTE_NNP_WOE_DDR_TOTAL_BYTES,
		      "4032 x 2 KiB RX_SLAB must end at exact 32 MiB boundary");

/* =========================================================================
 * 2. Token Budget & Hardware Descriptor ABI (`EQ2`, `HAL-03`, `HAL-15`, `FG-030`)
 * ========================================================================= */
#define ZTE_NNP_MAX_TOKEN_SPACE		16384U

/* V2-3: Connac2 continuous 4096-token HW span [4096..8191] (SW [0..4095]) */
#define ZTE_NNP_CONNAC2_B0_TOK_START	4096U
#define ZTE_NNP_CONNAC2_B0_TOK_COUNT	2048U
#define ZTE_NNP_CONNAC2_B1_TOK_START	6144U
#define ZTE_NNP_CONNAC2_B1_TOK_COUNT	2048U

#define ZTE_NNP_CONNAC3_2B_B0_TOK_START	8192U
#define ZTE_NNP_CONNAC3_2B_B0_TOK_COUNT	2048U
#define ZTE_NNP_CONNAC3_2B_B1_TOK_START	10240U
#define ZTE_NNP_CONNAC3_2B_B1_TOK_COUNT	2048U

#define ZTE_NNP_CONNAC3_3B_B0_TOK_START	8192U
#define ZTE_NNP_CONNAC3_3B_B0_TOK_COUNT	1024U
#define ZTE_NNP_CONNAC3_3B_B1_TOK_START	9216U
#define ZTE_NNP_CONNAC3_3B_B1_TOK_COUNT	1536U
#define ZTE_NNP_CONNAC3_3B_B2_TOK_START	10752U
#define ZTE_NNP_CONNAC3_3B_B2_TOK_COUNT	1536U

ZTE_WOE_STATIC_ASSERT(ZTE_NNP_CONNAC2_B0_TOK_COUNT +
		      ZTE_NNP_CONNAC2_B1_TOK_COUNT <= ZTE_NNP_WOE_TKPLA_DEPTH,
		      "Connac2 2-band tokens must not exceed TKPLA_DEPTH (4096)");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_CONNAC3_2B_B0_TOK_COUNT +
		      ZTE_NNP_CONNAC3_2B_B1_TOK_COUNT <= ZTE_NNP_WOE_TKPLA_DEPTH,
		      "Connac3 2-band tokens must not exceed TKPLA_DEPTH (4096)");
ZTE_WOE_STATIC_ASSERT(ZTE_NNP_CONNAC3_3B_B0_TOK_COUNT +
		      ZTE_NNP_CONNAC3_3B_B1_TOK_COUNT +
		      ZTE_NNP_CONNAC3_3B_B2_TOK_COUNT == ZTE_NNP_WOE_TKPLA_DEPTH,
		      "Connac3 3-band tokens (1024+1536+1536) must equal 4096");

/* ZX279133 8-byte LE hardware TKPLA entry (zero bitfields, FG-030) */
struct zte_nnp_woe_tkpla_entry {
	__le16 token_id;
	u8     buf_cnt;
	u8     rsv0;
	__le32 buf_pa;
};
ZTE_WOE_STATIC_ASSERT(sizeof(struct zte_nnp_woe_tkpla_entry) == 8U,
		      "ZX279133 TKPLA entry must be 8 bytes");

/* Standard 16-byte WFDMA / CPU_DMAD DMA descriptor (zero bitfields, FG-030) */
struct zte_nnp_wfdma_desc {
	__le32 buf0;
	__le32 ctrl;
	__le32 buf1;
	__le32 info;
};
ZTE_WOE_STATIC_ASSERT(sizeof(struct zte_nnp_wfdma_desc) == 16U,
		      "WFDMA descriptor must be 16 bytes");

#define ZTE_WFDMA_CTL_SD_LEN1_MASK	0x00003fffU
#define ZTE_WFDMA_CTL_LAST_SEC1		(1U << 14)
#define ZTE_WFDMA_CTL_BURST		(1U << 15)
#define ZTE_WFDMA_CTL_SD_LEN0_SHIFT	16U
#define ZTE_WFDMA_CTL_SD_LEN0_MASK	(0x00003fffU << 16)
#define ZTE_WFDMA_CTL_LAST_SEC0		(1U << 30)
#define ZTE_WFDMA_CTL_DMA_DONE		(1U << 31)

/* =========================================================================
 * 3. `ZX279133` Multi-Band WOE (`woe@19200000`, block base `+0x4000`)
 *    Band 0 -> Ring 0 (TM Q391), Band 1 -> Ring 2 (TM Q393), Band 2 -> Ring 4 (TM Q395)
 * ========================================================================= */
#define ZX133_WOE_CTRL			0x4000U /* BIT(0)=tx_en, BIT(1)=rx_en, BIT(2)=woe_en */
#define ZX133_WOE_CTRL_TX_EN		(1U << 0)
#define ZX133_WOE_CTRL_RX_EN		(1U << 1)
#define ZX133_WOE_CTRL_GLOBAL_EN	(1U << 2)

#define ZX133_WOE_TX_WR_REGADDR(r)	(0x4040U + 4U * (r))
#define ZX133_WOE_TX_RD_REGADDR(r)	(0x4058U + 4U * (r))
#define ZX133_WOE_TX_RD_PTR_EN		0x4070U
#define ZX133_WOE_TX_MODE_EN		0x4074U
#define ZX133_WOE_TX_DESC_LEN		0x40c0U /* 16 = MTK 16B NP_SEC, 32 = QCA 32B */
#define ZX133_WOE_TXD_LEN		0x40c4U /* 0x4c (76B) MTK, 0x20 (32B) QCA */
#define ZX133_WOE_DMAD_LEN		0x40c8U /* 0x10 (16B) */
#define ZX133_WOE_TX_CPUDMAD_PRI_EN	0x40ccU /* 1 */
#define ZX133_WOE_TX_STOP_IN_THD_MIN	0x40d0U /* 100 */
#define ZX133_WOE_TX_AGAIN_IN_THD_MIN	0x40d4U /* 200 */

#define ZX133_WOE_DEFAULT_TXD(n)	(0x4100U + 4U * (n)) /* n = 0..18 */
#define ZX133_WOE_DEFAULT_DMAD(n)	(0x4180U + 4U * (n)) /* n = 0..7 */
#define ZX133_WOE_QCA_DMAD_EXT_FLAG	0x41a4U              /* BIT(0) in QCA 32B mode */
#define ZX133_WOE_NP_SECTION(n)		(0x41c0U + 4U * (n)) /* n = 0..4 */
#define ZX133_WOE_PAYLOAD_ADDR_LOC_TXD	0x42c0U /* 0xa801 MTK / 0x0801 QCA */
#define ZX133_WOE_TOKEN_LOC_TXD		0x42c4U /* 0x4401 MTK (DW8[31:16]) / 0 QCA */
#define ZX133_WOE_TXD_LOC_RSVD0		0x42c8U
#define ZX133_WOE_TXD_LOC_RSVD1		0x42ccU
#define ZX133_WOE_SDP0_LOC_DMAD		0x4300U /* 0x0801 */
#define ZX133_WOE_SDP1_LOC_DMAD		0x4304U /* 0x2801 */

/* Per-Band (`b` in `0..2`) Token Ring (`__be16` entries!) */
#define ZX133_WOE_TX_TOK_RING_BASE(b)	(0x4380U + 0x18U * (b))
#define ZX133_WOE_TX_TOK_RING_WR(b)	(0x4384U + 0x18U * (b))
#define ZX133_WOE_TX_TOK_RING_RD(b)	(0x4388U + 0x18U * (b))
#define ZX133_WOE_TX_TOK_RING_DEPTH(b)	(0x438cU + 0x18U * (b))
#define ZX133_WOE_TOK_SYNC_BARRIER	0x43b8U /* Read dummy barrier before TOK_RING_WR */

/* Per-Ring (`r` in `{0, 2, 4}`) 76B TXD Ring */
#define ZX133_WOE_TX_TXD_RING_BASE(r)	(0x43c8U + 0x18U * (r))
#define ZX133_WOE_TX_TXD_RING_WR(r)	(0x43ccU + 0x18U * (r))
#define ZX133_WOE_TX_TXD_RING_RD(r)	(0x43d0U + 0x18U * (r))
#define ZX133_WOE_TX_TXD_RING_DEPTH(r)	(0x43d4U + 0x18U * (r))

/* Per-Band (`b` in `0..2`, stride `0x1c`) CPU_DMAD Management Mux Ring */
#define ZX133_WOE_TX_CPU_DMAD_RD_UPD(b)	(0x4458U + 0x1cU * (b))
#define ZX133_WOE_TX_CPU_DMAD_BASE(b)	(0x445cU + 0x1cU * (b))
#define ZX133_WOE_TX_CPU_DMAD_WR(b)	(0x4460U + 0x1cU * (b))
#define ZX133_WOE_TX_CPU_DMAD_RD(b)	(0x4464U + 0x1cU * (b))
#define ZX133_WOE_TX_CPU_DMAD_DEPTH(b)	(0x4468U + 0x1cU * (b))

/* Per-Ring (`r` in `{0, 2, 4}`, stride `0x1c`) WFDMA TX_DMAD Ring */
#define ZX133_WOE_TX_DMAD_RING_BASE(r)	(0x44acU + 0x1cU * (r))
#define ZX133_WOE_TX_DMAD_RING_WR(r)	(0x44b0U + 0x1cU * (r))
#define ZX133_WOE_TX_DMAD_RING_RD(r)	(0x44b4U + 0x1cU * (r))
#define ZX133_WOE_TX_DMAD_RING_DEPTH(r)	(0x44b8U + 0x1cU * (r))
#define ZX133_WOE_TX_DMAD_RING_CPU_WR(r) (0x44bcU + 0x1cU * (r))

#define ZX133_WOE_TX_CPU_DMAD_INT_THD(b) (0x45c0U + 4U * (b))
#define ZX133_WOE_TX_CPU_DMAD_INT_TO(b)	(0x4600U + 4U * (b))
#define ZX133_WOE_TX_TRIG_THD(r)	(0x4644U + 4U * (r))
#define ZX133_WOE_TX_TRIG_TO(r)		(0x4680U + 4U * (r))
#define ZX133_WOE_TX_TOK_AEPT_THD(b)	(0x46c0U + 4U * (b))

#define ZX133_WOE_TX_INT_EN		0x4740U
#define ZX133_WOE_TX_INT_TKPLA_BIT	(1U << 12)
#define ZX133_WOE_TX_INT_STATUS		0x4748U /* Active-low clear: write ~handled_bits */
#define ZX133_WOE_TX_SER_MODE		0x474cU
#define ZX133_WOE_TX_PTR_CLR_RDY	0x4750U
#define ZX133_WOE_TX_RING_EN		0x4754U /* [5:0]=dmad, [11:6]=txd, [14:12]=cpu_dmad */

#define ZX133_WOE_EXT_QUE_MAP0		0x48dcU /* 0x06271187 (TM Q391/393) */
#define ZX133_WOE_EXT_QUE_MAP1		0x48e0U /* 0x0633198a (TM Q395) */
#define ZX133_WOE_EXT_QUE_THD_CFG	0x48e4U
#define ZX133_WOE_TXQM_4A0C		0x4a0cU
#define ZX133_WOE_CPU_DMAD_MAP		0x4a14U /* 3b/band @ shift (6-3*b) -> 0x0014 */
#define ZX133_WOE_TX_RING_HIGH_THD(r)	(0x4a1cU + 4U * (r))
#define ZX133_WOE_TX_RING_LOW_THD(r)	(0x4a34U + 4U * (r))

/* Global `TKPLA` (`4096 x 8B` LE) registers */
#define ZX133_WOE_TKPLA_SADDR		0x4c00U
#define ZX133_WOE_TKPLA_WRP		0x4c04U
#define ZX133_WOE_TKPLA_RDP		0x4c08U
#define ZX133_WOE_TKPLA_DEPTH_REG	0x4c0cU
#define ZX133_WOE_TKPLA_INT_THD		0x4c10U
#define ZX133_WOE_TKPLA_INT_TO		0x4c14U
#define ZX133_WOE_TKPLA_WRP_UPD		0x4c18U
#define ZX133_WOE_TX_RING_BAND_SEL	0x4c20U /* Ring 0->B0, Ring 2->B1, Ring 4->B2 */
#define ZX133_WOE_TX_TOK_DDR_AEPT_GAP(b) (0x4c40U + 4U * (b))
#define ZX133_WOE_TIMEOUT_EN		0x4d80U
#define ZX133_WOE_RING_STEP_CFG		0x4d8cU
#define ZX133_WOE_PTR_SET_EN		0x4d98U

/* Per-Ring (`r` in `{0, 2, 4}`) RX WFDMA Proxy registers */
#define ZX133_WOE_RX_SER_CTRL		0x4ffcU
#define ZX133_WOE_RX_RING_EN		0x5000U /* BIT(r) for r in {0, 2, 4} */
#define ZX133_WOE_RX_RING_SER_EN	0x5004U
#define ZX133_WOE_RX_MODE_CFG		0x5008U /* 0x40a1 */
#define ZX133_WOE_RX_INTERCEPT_CFG	0x500cU /* 0x5010 */
#define ZX133_WOE_RX_BITMAP_EN		0x5010U /* 0x0003 */
#define ZX133_WOE_RX_SDP0_OFFSET	0x502cU /* 0 */
#define ZX133_WOE_RX_RD_UPD_EN		0x5030U /* 0 */
#define ZX133_WOE_RX_LS_LOC		0x5044U /* 0x80001e01 */
#define ZX133_WOE_RX_SDP0_LOC		0x5048U /* 0x80000000 */
#define ZX133_WOE_RX_INT_EN		0x504cU
#define ZX133_WOE_RX_THROW_INT_CLR	0x5050U /* Active-low: write 0 clears all */
#define ZX133_WOE_RX_THROW_INT_STA	0x5054U
#define ZX133_WOE_RX_WR_REGADDR(r)	(0x5154U + 4U * (r))
#define ZX133_WOE_RX_RD_REGADDR(r)	(0x516cU + 4U * (r))
#define ZX133_WOE_RX_DESC_Q_DEPTH(r)	(0x5194U + 4U * (r))
#define ZX133_WOE_RX_CUR_PTR(r)		(0x51c0U + 4U * (r))
#define ZX133_WOE_RX_DESC_Q_WR(r)	(0x51e8U + 8U * (r))
#define ZX133_WOE_RX_DESC_Q_RD(r)	(0x51ecU + 8U * (r))
#define ZX133_WOE_RX_DESC_Q_BASE(r)	(0x52a8U + 4U * (r))
#define ZX133_WOE_RX_DESC_Q_THD(r)	(0x5300U + 4U * (r))
#define ZX133_WOE_RX_DESC_Q_TIMER(r)	(0x5328U + 4U * (r))
#define ZX133_WOE_RX_CPU_RD_SOFT(r)	(0x5354U + 4U * (r))
#define ZX133_WOE_RX_RD_UPD_WOE(r)	(0x5380U + 4U * (r))

/* =========================================================================
 * 4. `ZX279132` Dual-Core WOE (`WOE0 = +0x00000`, `WOE1 = +0x40000`)
 * ========================================================================= */
#define ZX132_WOE_CORE_STRIDE		0x40000U
#define ZX132_WOE_CTRL			0x0000U /* BIT(0)=tx_en, BIT(1)=rx_en, BIT(2)=woe_en */
#define ZX132_WOE_TX_TRIGGERQ_WR_ADDR	0x0044U
#define ZX132_WOE_TX_DMAD_RD_PTR_ADDR	0x0050U
#define ZX132_WOE_MODE			0x0054U /* 0 */
#define ZX132_WOE_NP_SECTIONS_LEN	0x0080U /* 0x14 (20B) */
#define ZX132_WOE_TXD_LEN		0x0084U /* 0x4c (76B) */
#define ZX132_WOE_DMAD_CFG		0x0088U /* 0x50 */
#define ZX132_WOE_CPU_DMAD_PRI		0x008cU /* 1 */
#define ZX132_WOE_EXTDMAD_RD_TIMEOUT	0x009cU /* 100000 */
#define ZX132_WOE_DEFAULT_TXD(n)	(0x00c0U + 4U * (n)) /* n = 0..18 */
#define ZX132_WOE_DEFAULT_DMAD(n)	(0x0140U + 4U * (n)) /* n = 0..3 */
#define ZX132_WOE_TX_TXD_SWAP		0x0160U /* 0 */
#define ZX132_WOE_NP_SECTION(n)		(0x0180U + 4U * (n)) /* n = 0..9 */
#define ZX132_WOE_PAYLOAD_LEN_LOC	0x0240U /* 0x0006ffff */
#define ZX132_WOE_PAYLOAD_ADDR_LOC_TXD	0x0280U /* 0x0000a801 */
#define ZX132_WOE_TOKEN_LOC_TXD		0x0284U /* 0x00004401 */
#define ZX132_WOE_SDP0_LOC_DMAD		0x02c0U /* 0x00000801 */
#define ZX132_WOE_SDP1_LOC_DMAD		0x02c4U /* 0x00002801 */

/* `ZX279132` LE32 Buffer Ring + LE16 Token Ring + Lockstep CPU_DMAD (`HAL-03`) */
#define ZX132_WOE_TX_BUF_RING_BASE	0x0300U
#define ZX132_WOE_TX_BUF_RING_WR	0x0304U
#define ZX132_WOE_TX_BUF_RING_RD	0x0308U
#define ZX132_WOE_TX_BUF_RING_DEPTH	0x030cU
#define ZX132_WOE_TX_TOK_RING_BASE	0x0314U
#define ZX132_WOE_TX_TOK_RING_WR	0x0318U
#define ZX132_WOE_TX_TOK_RING_RD	0x031cU
#define ZX132_WOE_TX_TOK_RING_DEPTH	0x0320U
#define ZX132_WOE_TX_TXD_RING_BASE	0x0328U
#define ZX132_WOE_TX_TXD_RING_WR	0x032cU
#define ZX132_WOE_TX_TXD_RING_RD	0x0330U
#define ZX132_WOE_TX_TXD_RING_DEPTH	0x0334U
#define ZX132_WOE_CPU_DMAD_RD_UPD	0x0338U
#define ZX132_WOE_CPU_DMAD_BASE		0x033cU
#define ZX132_WOE_CPU_DMAD_WR		0x0340U
#define ZX132_WOE_CPU_DMAD_RD		0x0344U
#define ZX132_WOE_CPU_DMAD_DEPTH	0x0348U
#define ZX132_WOE_TX_INT_THD		0x034cU /* 1 */
#define ZX132_WOE_TX_DMAD_BASE		0x0350U
#define ZX132_WOE_TX_DMAD_WR		0x0354U
#define ZX132_WOE_TX_DMAD_RD		0x0358U
#define ZX132_WOE_TX_DMAD_DEPTH		0x035cU
#define ZX132_WOE_TX_DMAD_CPU_WR	0x0360U
#define ZX132_WOE_EXT_DMAD_BASE		0x0368U
#define ZX132_WOE_EXT_DMAD_WR		0x036cU
#define ZX132_WOE_EXT_DMAD_RD		0x0370U
#define ZX132_WOE_EXT_DMAD_DEPTH	0x0374U

#define ZX132_WOE_TX_TRIGGER_THD	0x0380U /* 0x10 */
#define ZX132_WOE_TIMEOUT		0x03b4U /* 0x2710 */
#define ZX132_WOE_TX_INT_CFG		0x03c0U
#define ZX132_WOE_TX_INT_STATUS		0x03c4U /* Non-W1C: write 0 */
#define ZX132_WOE_TX_PAYLOAD_SIZE	0x0400U /* 2048 */
#define ZX132_WOE_TX_RESET_PTRS		0x04c0U
#define ZX132_WOE_TX_INVALID_SIGN	0x0508U /* 0xffff */

#define ZX132_WOE_RX_PCIE_WR_ADDR	0x0800U
#define ZX132_WOE_RX_DESC_Q_BASE	0x0804U
#define ZX132_WOE_RX_DESC_Q_WR		0x0808U
#define ZX132_WOE_RX_DESC_Q_RD		0x080cU
#define ZX132_WOE_RX_DESC_Q_DEPTH	0x0810U
#define ZX132_WOE_RX_DESC_Q_THD		0x0814U
#define ZX132_WOE_RX_DESC_Q_TIMER	0x0818U
#define ZX132_WOE_RX_SWAP		0x0848U /* 0x3 */
#define ZX132_WOE_RX_DESC_LS_LOC	0x0880U /* 0x80001e01 */
#define ZX132_WOE_RX_SDP0_LOC		0x0884U /* 0x80000000 */
#define ZX132_WOE_RX_MODE		0x08c0U /* 0x20a1 */
#define ZX132_WOE_SER_CTRL		0x0900U
#define ZX132_WOE_RX_INT_CFG		0x0940U /* BIT(1) */
#define ZX132_WOE_RX_INT_CLEAR		0x0944U /* 0xfffffffd */
#define ZX132_WOE_RX_DESC_Q_CPU_RD_PTR	0x0980U

#endif /* _ZTE_NNP_WOE_REGS_H */
