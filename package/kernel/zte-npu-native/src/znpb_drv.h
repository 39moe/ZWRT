/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Native NPU Programmable Microcode Offload (`kmod-zte-npu-native` v3.0.0)
 * Silicon-exact MMIO register definitions, `[prefix-]nnp.bin` (`NNBM`) Base +
 * `.nnp` (`Magic = "NNP\0"`) Anti-Collision Microcode Offload Runtime,
 * STAR SG350H 2.5G XMAC0 + XPCS0 + Uni-SerDes `phylink` engine, 8-ME Telemetry,
 * and `znp-hw-dump-v1` snapshot layout (Zero `.znpb`, Zero `SE-DDR`, < 512B stack).
 */
#ifndef __ZNPB_DRV_H__
#define __ZNPB_DRV_H__

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clk/zx279133-pll.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mdio.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/pcs/pcs-xpcs.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/types.h>

#include "nnp_loader.h"
#include "nnp_ctl_api.h"
#include "nnp_pon.h"

/* 59-bit PPU instruction SRAM physical contract (FG-003, FG-011, FG-017) */
#define ZNPB_PPU_VALID_59BIT_MASK	PPU_VALID_WORD_MASK
#define ZNPB_PPU_INST_IDLE		PPU_INST_IDLE
#define ZNPB_PPU_INST_COMMIT_EOP	PPU_INST_COMMIT_EOP
#define ZNPB_TAIL80_EXPECTED_CRC32	PPU_TAIL80_BE59_CRC32
#define ZNPB_TAIL80_SLOTS		NNP_TAIL80_SLOTS
#define ZNPB_SILICON_ADAPTER_SLOTS	NNP_ADAPTER_SLOTS
#define ZNPB_DEFAULT_PRIMARY_HW_PORT	5U
#define ZNPB_ZX279133_MAX_PC		NNP_ZX279133_MAX_PC
#define ZNPB_ZX279132_MAX_PC		NNP_ZX279132_MAX_PC

#define ZNPB_MAX_CUSTOM_SDTS		128U
#define ZNPB_SPA_RESERVED_MEM_ID	62U
#define ZNPB_SPA_PKT_TYPE_MEM_ID	64U

/* Silicon-verified storage kinds (FG-105, FG-106, FG-107, FG-111: Type 2 SE-DDR banned!) */
#define ZNPB_STORAGE_ERAM		NNP_STORAGE_SMMU0_ERAM
#define ZNPB_STORAGE_ZCAM_HASH		NNP_STORAGE_ZCAM_HASH

/* Shared clock auto-gate registers (atomic refcounted spinlock mandatory!) */
#define ZNPB_NPPT_AUTO_GATE		0x0000b8U
#define ZNPB_NPPT_GATE_SOPC		BIT(4)
#define ZNPB_NPPT_GATE_SCH		BIT(6)
#define ZNPB_NPPT_GATE_RED		BIT(10)
#define ZNPB_NPPT_GATE_SPA		BIT(12)

#define ZNPB_PPS_AGCLK_CFG		0x00001cU
#define ZNPB_PPS_AGCLK_SMMU0		BIT(0)
#define ZNPB_PPS_AGCLK_SE_PARSER	BIT(1)
#define ZNPB_PPS_AGCLK_SE_STAT_PLCR	BIT(2)
#define ZNPB_PPS_AGCLK_PPU_CORE		GENMASK(11, 3)
#define ZNPB_PPS_AGCLK_PPU_REORDER	BIT(12)
#define ZNPB_PPS_AGCLK_132_SKIP_MASK	GENMASK(11, 4)

/* PPU 4-slot cluster loader, BIT(12) readback & 8-ME telemetry registers (PPS base) */
#define ZNPB_PPU_ME_NOT_IDLE		0x090018U
#define ZNPB_PPU_CLUSTER_ME_TABLE	0x090350U
#define ZNPB_PPU_CLUSTER_ME_WORDS	16U
#define ZNPB_PPU_IKEY_AFULL		0x09043cU
#define ZNPB_PPU_PKT_TYPE_DETAIL	0x09045cU
#define ZNPB_PPU_CLUSTER_PC		0x090d00U
#define ZNPB_PPU_CLUSTER_RDY		0x090d04U
#define ZNPB_PPU_CLUSTER_INST_LO	0x090d0cU
#define ZNPB_PPU_CLUSTER_INST_HI	0x090d10U
#define ZNPB_PPU_CLUSTER_RDATA_LO	0x090d58U
#define ZNPB_PPU_CLUSTER_RDATA_HI	0x090d5cU
#define ZNPB_PPU_CLUSTER_PC_MASK	GENMASK(12, 0)
#define ZNPB_PPU_CLUSTER_PC_READ	BIT(12)
#define ZNPB_PPU_CLUSTER_HI_MASK	GENMASK(26, 0)
#define ZNPB_PPU_ME_CNT_BASE		0x0922e0U
#define ZNPB_PPU_THREAD_ACTIVE_LO	0x092720U
#define ZNPB_PPU_CLUSTER_GRANT_LO	0x092768U
#define ZNPB_PPU_BLOCK_RDY		0x0800d0U
#define ZNPB_PPU_BLOCK_INDEX		0x0800d4U
#define ZNPB_PPU_BLOCK_DATA		0x0800d8U

/* SE SMMU0 / ERAM / Parser / Stat / PLCR / SMMU1 registers (PPS base) */
#define ZNPB_SE_PARSER_ST0		0x0000f8U
#define ZNPB_SE_PARSER_ST1		0x000100U
#define ZNPB_SE_EKEY_SMMU1_CNT		0x0001a0U
#define ZNPB_SE_SMMU1_DIR_RSP_CNT	0x000200U
#define ZNPB_PPS_AGCLK_SE_HASH		BIT(2)
#define ZNPB_SE_PARSER_STATUS		0x040000U
#define ZNPB_SE_PARSER_CMD		0x040004U
#define ZNPB_SE_PARSER_RAM_DONE		0x040008U
#define ZNPB_SE_PARSER_WDATA		0x040040U
#define ZNPB_SE_PARSER_DEBUG_CFG	0x0400c0U
#define ZNPB_SE_PARSER_AGE_DEPTH	0x0400c4U
#define ZNPB_SE_PARSER_G988_CFG		0x0400ccU
#define ZNPB_SE_SMMU1_HASH_BASE		0x044000U
#define ZNPB_SE_SMMU1_DIR_DEPTH		0x044020U
#define ZNPB_SMMU0_CMD			0x048004U
#define ZNPB_SMMU0_ADDR			0x048008U
#define ZNPB_SMMU0_WDATA		0x04800cU
#define ZNPB_SMMU0_RAM_DONE		0x04801cU
#define ZNPB_SMMU0_RDATA		0x048024U
#define ZNPB_SMMU0_FRONT_DONE		0x048084U
#define ZNPB_SMMU0_CMD_WRITE		0x8c000000U
#define ZNPB_SMMU0_CMD_READ		0x0c000000U
#define ZNPB_SMMU0_CMD_SDT_ERAM		0xa8000000U
#define ZNPB_SMMU0_CMD_MASK		GENMASK(31, 11)
#define ZNPB_SMMU0_ADDR_MASK		GENMASK(27, 0)
#define ZNPB_SMMU0_RAM_MASK		GENMASK(1, 0)
#define ZNPB_SE_ALG_WR_DONE		0x050000U
#define ZNPB_SE_ALG_WR_CMD		0x050004U
#define ZNPB_SE_ALG_WR_DATA		0x050008U
#define ZNPB_SE_ALG_RD_DATA		0x050050U
#define ZNPB_SE_ALG_HASH_CRC		0x0500c8U
#define ZNPB_SE_ALG_HASH_BULK		0x050208U
#define ZNPB_SE_ALG_HASH_DEPTH0		0x050280U
#define ZNPB_SE_ALG_HASH_DEPTH1		0x050284U
#define ZNPB_SE_PLCR_TRIG		0x058000U
#define ZNPB_SE_PLCR_ADDR		0x058004U
#define ZNPB_SE_PLCR_WDATA		0x058008U
#define ZNPB_SE_PLCR_RDATA		0x05800cU
#define ZNPB_SE_STAT_RUNTIME_CFG	0x058520U
#define ZNPB_SE_STAT_SDT_CMD		0x058804U
#define ZNPB_SE_STAT_SDT_W0		0x058808U
#define ZNPB_SE_STAT_SDT_W1		0x05880cU
#define ZNPB_SE_STAT_SDT_DONE		0x058818U

/* ZX279132 ERAM QMG hardware hole [12288, 20480) */
#define ZNPB_133_ERAM_START_BLK		12288U
#define ZNPB_132_ERAM_START_BLK		4096U
#define ZNPB_132_QMG_HOLE_START		12288U
#define ZNPB_132_QMG_HOLE_END		20480U
#define ZNPB_ERAM_LIMIT_BLK		32768U

/* NPPT Global / Reset / SPA / SMCT / BMU / QMG / SSCH / IDM / MAC registers */
#define ZNPB_GLB_OAM_EN			0x000010U
#define ZNPB_BMU_BPPE_BASE		0x000054U
#define ZNPB_BMU_JUMBO_BPPE_BASE	0x000058U
#define ZNPB_BMU_DESC_BASE		0x00005cU
#define ZNPB_BMU_NORMAL_BASE		0x000060U
#define ZNPB_BMU_JUMBO_BASE		0x000064U
#define ZNPB_GREG_BUFFER_SIZE		0x000068U
#define ZNPB_GREG_BUFFER_USABLE		0x00006cU
#define ZNPB_NP_READY			0x000080U
#define ZNPB_NP_READY_MASK		0x0001fdU
#define ZNPB_GLB_LINK_STATUS		0x000084U
#define ZNPB_ROUTE_CLK			0x00019cU
#define ZNPB_SDET_FRAME_CFG		0x002040U
#define ZNPB_SDET_DOWN_FRAME_CFG	0x002044U
#define ZNPB_ROUTE_CTRL			0x002438U
#define ZNPB_SIPC_CFG			0x004000U
#define ZNPB_SIPC_RX_GAP		0x004010U
#define ZNPB_SPA_IPV6_CRC_MODE		0x008000U
#define ZNPB_SPA_IND_CMD		0x008054U
#define ZNPB_SPA_IND_STATUS		0x008058U
#define ZNPB_SPA_IND_DATA		0x00805cU
#define ZNPB_SPA_TPID_BASE		0x008284U
#define ZNPB_SPA_TRAP_ETH_TYPE		0x0082e4U
#define ZNPB_SPA_ONU_MAC_HI		0x008300U
#define ZNPB_SPA_ONU_MAC_LO		0x008304U
#define ZNPB_SPA_TRAP_DMAC_HI		0x008398U
#define ZNPB_SPA_TRAP_DMAC_LO		0x00839cU

#define ZNPB_SMCT_SEL_CFG0		0x00c000U
#define ZNPB_SMCT_SEL_CFG1		0x00c004U
#define ZNPB_SMCT_CTRL			0x00c008U
#define ZNPB_SMCT_COS_TH0		0x00c028U
#define ZNPB_SMCT_COS_TH1		0x00c02cU
#define ZNPB_SMCT_COS_TH2		0x00c030U
#define ZNPB_SMCT_COS_TH3		0x00c034U
#define ZNPB_SMCT_MC_TH			0x00c038U
#define ZNPB_SMCT_INPORT_TH0		0x00c03cU
#define ZNPB_SMCT_NP1_TH		0x00c05cU
#define ZNPB_SMCT_IDM_SSCH_TH		0x00c060U

#define ZNPB_ISU_CFG			0x010000U
#define ZNPB_ISU_INIT_REQ		0x010004U
#define ZNPB_ISU_DWRR_WEIGHT		0x010040U
#define ZNPB_ISU_RING_GAP		0x01010cU
#define ZNPB_ODMA_ISU_SP_EN		0x014000U
#define ZNPB_RED_CFG			0x020004U
#define ZNPB_RED_NP1_Q0_TH		0x020010U
#define ZNPB_RED_IND_CMD		0x020014U
#define ZNPB_RED_IND_DONE		0x020018U
#define ZNPB_RED_IND_DATA		0x02001cU
#define ZNPB_BMU_NORMAL_COUNT_REG	0x020030U
#define ZNPB_BMU_JUMBO_COUNT_REG	0x020034U
#define ZNPB_RED_IN_SHARE_MAX		0x020040U
#define ZNPB_132_RED_ALL_SHARE_MAX	0x020050U
#define ZNPB_RED_UP_IN_SHARE_MAX	0x020060U
#define ZNPB_RED_DOWN_IN_SHARE_MAX	0x020064U
#define ZNPB_132_RED_CW_IN_SHARE_MAX	0x020068U
#define ZNPB_RED_ALL_OUT_SHARE_MAX	0x02006cU
#define ZNPB_RED_DOWN_OUT_MAX		0x020070U
#define ZNPB_RED_UP_OUT_MAX		0x020074U
#define ZNPB_BMU_USABLE_SIZE		0x020078U
#define ZNPB_RED_DESC_WATERMARK		0x020084U
#define ZNPB_QMG_WOE_RED_WATERMARK	0x020088U
#define ZNPB_RED_CPU133_CFG		0x02024cU
#define ZNPB_RED_NP1_ISU_TH		0x020260U
#define ZNPB_RED_IDM_IN_SHARE_MAX	0x020344U
#define ZNPB_RED_WOE_IN_SHARE_MAX	0x020348U
#define ZNPB_RED_WOE_OUT_SHARE_MAX	0x02034cU
#define ZNPB_RED_NP1_Q1_TH		0x020354U
#define ZNPB_RED_NP1_DESC_WM		0x020368U
#define ZNPB_RED_QUEUE_COUNT		401U
#define ZNPB_QMG_RAM_REQ		0x024000U
#define ZNPB_QMG_RAM_DONE		0x024004U
#define ZNPB_QMG_WATERMARK		0x024014U
#define ZNPB_QMG_DESC_OUT		0x024018U
#define ZNPB_QMG_WOE_OUT		0x024020U
#define ZNPB_QMG_DESC_IN		0x024060U
#define ZNPB_QMG_VR_GAP			0x024068U
#define ZNPB_USCH_CFG			0x028000U
#define ZNPB_USCH_AGING_TIME		0x028004U
#define ZNPB_USCH_SW_AGE_CFG		0x028008U
#define ZNPB_USCH_IND_CMD		0x028014U
#define ZNPB_USCH_IND_DONE		0x028018U
#define ZNPB_USCH_IND_DATA		0x02801cU
#define ZNPB_USCH_SPEND_BYTE		0x028024U
#define ZNPB_USCH_FILL_TIME		0x028028U
#define ZNPB_USCH_PON_SHARP_FILL	0x028034U
#define ZNPB_USCH_PON_SHARP_MAX		0x028038U
#define ZNPB_USCH_QUESCH_MOUNT(t)	(0x028340U + 4U * (t))
#define ZNPB_SSCH_CFG			0x02c000U
#define ZNPB_SSCH_AGING_TIME		0x02c004U
#define ZNPB_SSCH_IND_CMD		0x02c014U
#define ZNPB_SSCH_IND_DONE		0x02c018U
#define ZNPB_SSCH_IND_DATA		0x02c01cU
#define ZNPB_SSCH_SPEND_BYTE		0x02c024U
#define ZNPB_SSCH_FILL_TIME		0x02c028U
#define ZNPB_SSCH_MODE0			0x02c02cU
#define ZNPB_SSCH_MODE1			0x02c030U
#define ZNPB_SSCH_QEN0			0x02c060U
#define ZNPB_SSCH_QEN1			0x02c064U
#define ZNPB_WSCH_CFG			0x02c400U
#define ZNPB_WSCH_SPEND_BYTE		0x02c440U
#define ZNPB_WSCH_FILL_TIME		0x02c444U
#define ZNPB_WSCH_NP1_FILL(q)		(0x02c460U + 4U * (q))
#define ZNPB_WSCH_NP1_MAX(q)		(0x02c490U + 4U * (q))
#define ZNPB_WOE_SCH_CFG		0x02c800U
#define ZNPB_WOE_SCH_FILL_TIME		0x02c828U
#define ZNPB_UOPC_TCONT_CMD		0x030000U
#define ZNPB_UOPC_BURST_NUM		0x03004cU
#define ZNPB_UOPC_GAP_MODE		0x030064U
#define ZNPB_UOPC_FIFO_DEPTH		0x030200U
#define ZNPB_UOPC_FIFO_ENABLE0		0x030204U
#define ZNPB_UOPC_FIFO_ENABLE1		0x030208U
#define ZNPB_UOPC_FIFO_SELECT0		0x03020cU
#define ZNPB_UOPC_FIFO_SELECT1		0x030210U
#define ZNPB_UOPC_FIFO_BASE0		0x030218U
#define ZNPB_UOPC_FIFO_BASE1		0x03021cU
#define ZNPB_UOPC_FIFO_BASE2		0x030220U
#define ZNPB_UOPC_FIFO_BASE3		0x030224U
#define ZNPB_UOPC_FIFO_BASE4		0x030228U
#define ZNPB_UOPC_INFO_AFULL_GAP	0x030240U
#define ZNPB_UOPC_PRE_AFULL_GAP0	0x030254U
#define ZNPB_UOPC_PRE_AFULL_GAP1	0x030258U
#define ZNPB_SOPC_CRC_PADDING		0x0343c4U
#define ZNPB_SOPC_FIFO_THRESHOLD	0x0343d0U
#define ZNPB_SOPC_DUPLEX_REG		0x0343f0U
#define ZNPB_DMA_AXI_MODE		0x038000U
#define ZNPB_DMA_AXI_RID0		0x038080U
#define ZNPB_DMA_AXI_RID1		0x038084U
#define ZNPB_DMA_AXI_WID		0x038088U
#define ZNPB_DMA_RDSE_GAP		0x038398U
#define ZNPB_BMU_ENABLE			0x03c000U
#define ZNPB_BMU_BPPI_THRESH		0x03c004U
#define ZNPB_BMU_BPO_THRESH		0x03c008U
#define ZNPB_BMU_NORMAL_CFG		0x03c048U
#define ZNPB_BMU_JUMBO_CFG		0x03c04cU
#define ZNPB_BMU_NORMAL_IDX_MAX		0x03c058U
#define ZNPB_BMU_JUMBO_IDX_MAX		0x03c05cU
#define ZNPB_BMU_NORMAL_RLS_CFG		0x03c060U
#define ZNPB_BMU_JUMBO_RLS_CFG		0x03c064U
#define ZNPB_BMU_BPPE_CNT		0x03c080U
#define ZNPB_GEPHY_REFCLK_REG		0x200018U
#define ZNPB_IDM_BASE			0x280000U
#define ZNPB_SYS_SOFT_RESET		0x2c0004U

/* XMAC0/1 & SMAC1..3 registers & MMC counters */
#define ZNPB_XMAC0_BASE			0x140000U
#define ZNPB_XMAC1_BASE			0x180000U
#define ZNPB_XMAC_TX_CTRL		0x0000U
#define ZNPB_XMAC_RX_CTRL		0x0010U
#define ZNPB_XMAC_FRAME_CFG		0x0020U
#define ZNPB_XMAC_FLOW_CTRL		0x01c0U
#define ZNPB_XMAC_RX_FLOW		0x0240U
#define ZNPB_XMAC_MODE_CFG		0x0280U
#define ZNPB_XMAC_EEE_CTRL		0x0340U
#define ZNPB_XMAC_EEE_TIMER		0x0350U
#define ZNPB_XMAC_DUPLEX		0x0500U
#define ZNPB_XMAC_MMC_TX_OCTETS		0x2050U
#define ZNPB_XMAC_MMC_TX_FRAMES		0x2070U
#define ZNPB_XMAC_MMC_RX_FRAMES		0x2400U
#define ZNPB_XMAC_MMC_RX_OCTETS		0x2420U
#define ZNPB_XMAC_MISC_CFG		0x3400U
#define ZNPB_XMAC_ENABLE		BIT(0)
#define ZNPB_XMAC_SPEED_MASK		GENMASK(31, 29)
#define ZNPB_XMAC_RX_IPC		BIT(9)
#define ZNPB_XMAC_HALF_DUPLEX		BIT(24)
#define ZNPB_XMAC_TFE			BIT(1)
#define ZNPB_XMAC_PT_MASK		GENMASK(31, 16)
#define ZNPB_XMAC_PAUSE_TIME		0xffffU
#define ZNPB_XMAC_RX_FLOW_EN		BIT(0)
#define ZNPB_XMAC_EEE_ENABLE_MASK	0x000b0000U
#define ZNPB_XMAC_EEE_TIMER_MASK	GENMASK(31, 16)
#define ZNPB_XMAC_EEE_TIMER_ENABLE	BIT(5)

#define ZNPB_XPCS_BYPASS_REG		0x8005U
#define ZNPB_XPCS_BYPASS_EN		BIT(4)

#define ZNPB_SMAC_BASE(i)		(0x40000U * ((i) + 1U))
#define ZNPB_SMAC_SOPC_READY(i)		(0x034294U + 4U * (i))
#define ZNPB_SMAC_SOPC_SEND_EN(i)	(0x0342b0U + 4U * (i))
#define ZNPB_SMAC_MMC_TX_OCTETS		0x0714U
#define ZNPB_SMAC_MMC_TX_FRAMES		0x0718U
#define ZNPB_SMAC_MMC_RX_FRAMES		0x0780U
#define ZNPB_SMAC_MMC_RX_OCTETS		0x0784U

/* BMU & IDM geometry */
#define ZNPB_BMU_BPPE_SIZE		0x00020000U
#define ZNPB_BMU_JUMBO_BPPE_OFF		0x00010000U
#define ZNPB_BMU_NORMAL_COUNT		0x00001800U
#define ZNPB_BMU_ONU_NORMAL_COUNT	0x00001fe0U
#define ZNPB_BMU_NORMAL_SIZE		0x00000840U
#define ZNPB_BMU_JUMBO_COUNT		0x00000020U
#define ZNPB_BMU_JUMBO_SIZE		0x00002600U
#define ZNPB_BMU_DESC_SIZE		0x00200000U
#define ZNPB_BMU_MIN_MEM_SIZE		0x00ecc000U
#define ZNPB_BMU_ONU_MEM_SIZE		0x012db800U
#define ZNPB_SE_HASH_REQ_SIZE		0x01000000U
#define ZNPB_IDM_FREE_RING0		0x001a0000U
#define ZNPB_IDM_FREE_RING1		0x001a4000U
#define ZNPB_IDM_FREE_RING2		0x001a8000U
#define ZNPB_IDM_FREE_RING3		0x001e8000U
#define ZNPB_IDM_FREE_RING4		0x00228000U
#define ZNPB_IDM_REQ_SIZE		0x00268000U

#define ZNPB_NUM_CLOCKS			6
#define ZNPB_IDM_RX_QUEUES		24U
#define ZNPB_IDM_RX_RING_SIZE		2048U
#define ZNPB_IDM_BP_RING_SIZE		4096U
#define ZNPB_IDM_RX_BUF_COUNT		2048U
#define ZNPB_RX_DMA_HT_SIZE		8192U
#define ZNPB_RX_DMA_HT_MASK		(ZNPB_RX_DMA_HT_SIZE - 1U)
#define ZNPB_RX_DMA_HT_EMPTY		0xffffU
#define ZNPB_IDM_TX_QUEUES		4U
#define ZNPB_IDM_TX_DEPTH		1024U
#define ZNPB_IDM_OMCI_TX_QUEUE		0U
#define ZNPB_IDM_CPU_TX_QUEUE		1U
#define ZNPB_IDM_Q0_SLOTS		32U
#define ZNPB_IDM_Q0_SLOT_BYTES		2048U
#define ZNPB_IDM_TX_CTRL_BASE		0x00400000U
#define ZNPB_PON_OMCI_SPA_SELECTOR	0x0eU
#define ZNPB_IDM_TX_SELECTOR		0x0fU
#define ZNPB_MAX_GE_PORTS		4U
#define ZNPB_RX_BUF_BYTES		2048U
static_assert((ZNPB_RX_BUF_BYTES & 63U) == 0U,
	      "IDM RX buffer size must be 64B-cacheline aligned");

/* 32-byte IDM DMA Buffer Descriptor (`1 BD = 1 Contiguous Frame`, FG-002) */
struct znpb_idm_desc {
	__le32 address;
	__le32 length_flags;
	__le32 metadata[6];
};
static_assert(sizeof(struct znpb_idm_desc) == 32, "IDM BD must be 32 bytes");

struct znpb_parsed_sdt {
	bool active;
	u8 sdt_no;
	u8 storage_kind;
	u8 row_bytes;
	u8 key_bytes;
	u8 zcam_width;
	u8 zcam_tid;
	u32 depth;
	u32 base_blk;
	u32 node_w0;
	u32 node_w1;
};

/* Unified `znp-hw-dump-v1` + `nnp` Capabilities Snapshot Structure */
#define ZNP_HWDUMP_MAGIC		0x48504e5aU /* "ZNPH" LE */
#define ZNP_HWDUMP_VERSION		1U
#define ZNP_HWDUMP_MAX_IRAM		16384U
#define ZNP_HWDUMP_SPA_PORTS		64U

struct znpb_hw_snapshot {
	u32 magic;
	u16 version;
	u16 is_zx279132;
	u32 active_rom_crc32;
	u32 iram_slots;
	u32 bmu_free_buffers;
	u32 custom_sdt_count;
	u32 loaded_nnp_count;
	u32 active_flows;
	u64 rx_packets;
	u64 tx_packets;
	u64 rx_wiretap_frames;
	u64 builtin_caps_mask;
	u64 active_caps_mask;
	char base_profile[24];
	u32 spa_port_addr0[ZNP_HWDUMP_SPA_PORTS];
	u64 iram[ZNP_HWDUMP_MAX_IRAM];
};

struct znpb_rx_buf {
	void *virt;
	dma_addr_t dma;
	bool in_hw;
};

struct znpb_tx_slot {
	struct sk_buff *skb;
	dma_addr_t dma;
	u32 len;
};

struct znpb_ge_subport {
	struct znpb_priv *priv;
	struct net_device *ndev;
	struct phy_device *phydev;
	struct device_node *phy_np;
	phy_interface_t phy_mode;
	u8 hw_port;
	u8 mac_idx;
	bool active;
};

struct znpb_pon_ctx;

struct znpb_netdev_priv {
	struct znpb_priv *core;
	u8 hw_port;
	u8 mac_idx;
	bool is_primary_xmac;
	bool is_pon_port;
	u16 companion_tpid; /* 0=normal, 0x0703=lan1, 0x0701=mini-olt, 0x0702=fttr0 */
};

/*
 * Global Strict Lock Partial Order (FG-W3-010):
 *   xmac_lock (independent phylink leaf)
 *   datapath_lock (mutex level 1) -> np_ind_lock (mutex level 2) ->
 *     { gate_lock | tx_lock | irq_lock } (atomic leaf spinlocks, never nested,
 *     ZERO sleeping / request_firmware / GFP_KERNEL inside any spinlock).
 *   All request_firmware() & nnp_validate_fw_relpath() execute BEFORE datapath_lock!
 */
struct znpb_priv {
	struct device *dev;
	struct net_device *primary_ndev;
	struct znpb_ge_subport ge_ports[ZNPB_MAX_GE_PORTS];
	u32 ge_port_count;

	/* Optional ZX279201 companion switch ports multiplexed over XMAC0 4-TPID trunk */
	bool companion_port;
	u32 xmac_open_refs;
	struct net_device *companion_lan_ndev;
	struct phy_device *companion_lan_phydev;
	struct device_node *companion_lan_phy_np;
	phy_interface_t companion_lan_phy_mode;
	struct net_device *companion_miniolt_ndev;
	struct net_device *companion_fttr_ndev;

	/* Primary XMAC0/1 + XPCS + Uni-SerDes + phylink (`lan1` on SG350H) */
	u32 primary_xmac_idx;
	struct phy *serdes;
	struct mdio_device *xpcs_mdiodev;
	struct dw_xpcs *xpcs;
	struct phylink_config phylink_config;
	struct phylink *phylink;
	phy_interface_t host_interface;
	phy_interface_t serdes_interface;
	bool serdes_powered;
	bool serdes_rearm_needed;
	bool sfp_optional;
	bool xpcs_runtime_held;
	bool primary_link_up;
	bool xmac_tx_pause;
	bool xmac_rx_pause;
	struct mutex xmac_lock;

	void __iomem *nppt_base;
	void __iomem *pps_base;
	void __iomem *bmu_mem;
	void __iomem *se_hash_mem;
	void __iomem *idm_mem;
	phys_addr_t bmu_phys;
	phys_addr_t bmu_size;
	phys_addr_t se_hash_phys;
	phys_addr_t se_hash_size;
	phys_addr_t idm_phys;
	phys_addr_t idm_size;
	u32 bmu_normal_count;

	struct regmap *pon_route;
	struct regmap *idm_cci;
	struct clk_bulk_data clocks[ZNPB_NUM_CLOCKS];
	bool clk_was_enabled[ZNPB_NUM_CLOCKS];
	int rx_irq;
	int local_irq;

	bool is_zx279132;
	bool multi_port_mode;
	bool has_pon_port;
	bool hw_ready;
	u8 primary_hw_port;
	u8 pon_hw_port;
	bool pon_is_epon;
	bool pon_has_vlan_rewrite;
	bool pon_child_populated;
	struct net_device *pon_ndev;
	struct znpb_pon_ctx *pon;
	u32 ssch_port_rate_kbps[NNP_TM_UNI_HW_PORT_MAX];
	u32 ssch_queue_rate_kbps[NNP_TM_UNI_HW_PORT_MAX * NNP_SSCH_QUEUES_PER_PORT];
	u8 ssch_port_sp_mask[NNP_TM_UNI_HW_PORT_MAX];
	u32 plcr_configured_count;
	struct notifier_block oc_nb;
	bool oc_nb_registered;
	u32 fw_crc32;
	u32 fw_first_pc;
	u32 fw_ver_major;
	u32 fw_ver_minor;
	u32 manifest_wcet;
	u32 custom_sdt_count;
	u32 reload_generation;
	u8 zcam_tid_next[4];
	struct znpb_parsed_sdt custom_sdts[ZNPB_MAX_CUSTOM_SDTS];

	/* Native NPU Base ([prefix-]nnp.bin) & Offload (.nnp) Runtime */
	struct nnp_runtime nnp_rt;

	/* Single-port SPA sandbox state */
	u32 spa_sandbox_saved[64];
	bool spa_sandbox_armed[64];

	/* Locks: `datapath_lock` -> `np_ind_lock` -> atomic leaf `gate_lock` */
	struct mutex datapath_lock;
	struct mutex np_ind_lock;
	spinlock_t gate_lock;
	spinlock_t tx_lock;
	spinlock_t q0_tx_lock;
	spinlock_t irq_lock;
	u16 nppt_gate_ref[32];
	u16 pps_agclk_ref[32];

	/* IDM 32B DMA rings + Queue 0 32-slot coherent OMCI/OAM ring */
	struct znpb_idm_desc *rx_descs;
	dma_addr_t rx_descs_dma;
	__be32 *rx_normal_bp;
	dma_addr_t rx_normal_bp_dma;
	struct znpb_idm_desc *tx_descs;
	dma_addr_t tx_descs_dma;
	u8 *q0_tx_buf;
	dma_addr_t q0_tx_dma;
	struct znpb_rx_buf rx_pool[ZNPB_IDM_RX_BUF_COUNT];
	u16 rx_dma_ht[ZNPB_RX_DMA_HT_SIZE];
	struct znpb_tx_slot tx_slots[ZNPB_IDM_TX_DEPTH];
	u16 rx_cons[ZNPB_IDM_RX_QUEUES];
	u16 rx_bp_prod;
	u16 tx_prod;
	u16 tx_cons;
	u16 tx_done_hw;
	u16 tx_pending;
	u16 q0_tx_prod;
	u16 q0_tx_done_hw;
	u16 q0_tx_pending;
	u32 idm_int_mask;
	u64 rx_poll_calls;
	u64 rx_desc_hits;
	u64 rx_desc_misses;
	u64 rx_packets_ok;
	u64 rx_wiretap_frames;
	u64 rx_fakeip_frames;
	u64 rx_acl_audit_frames;
	struct net_device *tap_ndev;
	u64 rx_omci_frames;
	u64 rx_epon_oam_frames;
	u64 rx_runt_drops;
	u64 rx_hw_csum_ok;
	u64 rx_woe_warmup_frames;
	u64 tx_xmit_calls;
	u64 tx_packets_ok;
	u64 tx_pon_data_frames;
	u64 tx_q0_omci_frames;
	u64 tx_q0_oam_frames;
	u64 tx_hw_csum_ok;
	u64 tx_sw_csum_fallback;
	u32 rx_last_dma;
	u32 rx_last_w1;
	u32 rx_last_m3;
	struct napi_struct napi;

	/* Auto + manual-override Linux 7.3.8 TC_SETUP_FT flow offload state */
	bool hw_flow_offload_en;
	s8 ft_ctl_override; /* -1=auto, 0=manual off, 1=manual on */
	struct znpb_ft_state *ft_state;
	struct nnp_acl_zcam_mgr *acl_mgr;
	struct nnp_woe_zcam_mgr *woe_mgr;
	u64 sqm_configured_mask64;
	bool mc_mode;
	bool slota_mode;
	u64 tx_gso_sw_segmented;

#ifdef CONFIG_DEBUG_FS
	struct dentry *dbg_dir;
#endif
};

/* znpb_hw.c */
u32 znpb_crc32_ieee_bytes(const u8 *buf, size_t len);
u32 znpb_crc32_words59(const u64 *words, size_t count);
void znpb_synthesize_tail80(u64 out_tail[ZNPB_TAIL80_SLOTS]);
void znpb_gate_refs_reset(struct znpb_priv *priv);
u32 znpb_nppt_gate_get(struct znpb_priv *priv, u32 mask);
void znpb_nppt_gate_put(struct znpb_priv *priv, u32 acquired);
u32 znpb_pps_agclk_get(struct znpb_priv *priv, u32 mask);
void znpb_pps_agclk_put(struct znpb_priv *priv, u32 acquired);

int znpb_ppu_write_block4_verified(struct znpb_priv *priv, u32 pc,
				   const u64 inst[4]);
int znpb_ppu_read_block4(struct znpb_priv *priv, u32 pc, u64 out_inst[4]);
int znpb_ppu_scrub_idle_range(struct znpb_priv *priv, u32 start_pc, u32 count);
u32 znpb_sandbox_prologue_pc(const struct znpb_priv *priv);
int znpb_sandbox_prologue_arm(struct znpb_priv *priv, u32 port, u32 target_pc);
int znpb_sandbox_prologue_scrub(struct znpb_priv *priv);

int znpb_spa_indirect_read(struct znpb_priv *priv, u32 mem_id, u32 addr,
			   u32 *out_val);
int znpb_spa_indirect_write(struct znpb_priv *priv, u32 mem_id, u32 addr,
			    u32 val);
int znpb_smmu0_write(struct znpb_priv *priv, u32 addr_ind, const u32 *data,
		     unsigned int words, u32 cmd);
int znpb_smmu0_read_reversed(struct znpb_priv *priv, u32 addr_ind, u32 data[4],
			     u32 cmd);
int znpb_eram_write_verify_blk16(struct znpb_priv *priv, u32 blk_addr,
				 const u8 raw16[16]);
int znpb_zcam_write_entry_slot(struct znpb_priv *priv,
			       const struct znpb_parsed_sdt *sdt,
			       u8 zblock, u8 zcell, u8 zaddr,
			       const u8 *key, const u8 *resp, bool valid);
int znpb_zcam_write_entry(struct znpb_priv *priv,
			  const struct znpb_parsed_sdt *sdt,
			  const u8 *key, const u8 *resp, bool valid);
int znpb_seed_sdt0_ingress(struct znpb_priv *priv);

int znpb_hw_cold_reset_tm_se_locked(struct znpb_priv *priv);
int znpb_hw_post_mcode_enable_locked(struct znpb_priv *priv);
int znpb_hw_bringup_nnp_base(struct znpb_priv *priv,
			     const u8 *img_buf, size_t img_len);
int znpb_load_base_live(struct znpb_priv *priv, const char *relpath,
			bool force_unload_nnp);
int znpb_load_nnp_live(struct znpb_priv *priv, const char *relpath);
int znpb_unload_nnp_live(struct znpb_priv *priv, const char *mod_name_or_all);

void znpb_hw_quiesce(struct znpb_priv *priv);
void znpb_hw_prepare_gephy_smac(struct znpb_priv *priv);
void znpb_smac_link_up(struct znpb_priv *priv, unsigned int smac_idx,
		       int speed, int duplex);
void znpb_smac_link_down(struct znpb_priv *priv, unsigned int smac_idx);
void znpb_zx279132_sync_xmac1_up_mux(struct znpb_priv *priv);

/* znpb_xmac.c */
int znpb_xmac_probe_init(struct znpb_priv *priv, struct net_device *ndev);
int znpb_xmac_open(struct znpb_priv *priv, struct net_device *ndev);
void znpb_xmac_stop(struct znpb_priv *priv);
void znpb_xmac_remove_cleanup(struct znpb_priv *priv);
void znpb_xmac_set_enabled(struct znpb_priv *priv, bool enabled);

/* znpb_hwdump.c */
int znpb_capture_live_snapshot(struct znpb_priv *priv,
			       struct znpb_hw_snapshot *snap);
int znpb_format_hwdump_v1_json(const struct znpb_hw_snapshot *snap,
			       const char *fw_tag, char *out_buf,
			       size_t out_cap);
extern const struct ethtool_ops znpb_ethtool_ops;

#define ZNPB_PPS_PLCR_CFG		0x058000U
#define ZNPB_PPS_PLCR_TICK_DIV		0x058004U

int znpb_tm_configure_port_shaper_locked(struct znpb_priv *priv, u8 uni_hw_port,
					 u32 rate_kbps);
int znpb_tm_configure_port_shaper(struct znpb_priv *priv, u8 uni_hw_port,
				  u32 rate_kbps);
int znpb_tm_configure_queue_shaper_locked(struct znpb_priv *priv,
					  u8 uni_hw_port, u8 qid,
					  u32 rate_kbps, u16 dwrr_weight);
int znpb_tm_configure_queue_shaper(struct znpb_priv *priv, u8 uni_hw_port,
				   u8 qid, u32 rate_kbps, u16 dwrr_weight);
int znpb_tm_set_ssch_mode_locked(struct znpb_priv *priv, u8 uni_hw_port,
				 u8 sp_mask8);
int znpb_tm_set_ssch_mode(struct znpb_priv *priv, u8 uni_hw_port, u8 sp_mask8);
int znpb_tm_configure_companion_port(struct znpb_priv *priv, u8 uni_hw_port,
				     u32 rate_kbps, bool q5_sp_strict);
int znpb_plcr_configure_meter(struct znpb_priv *priv, u16 meter_id,
			      u32 cir_kbps, u32 pir_kbps, u32 burst_ms);
void znpb_oc_recalibrate(struct znpb_priv *priv);

void znpb_debugfs_init(struct znpb_priv *priv);
void znpb_debugfs_remove(struct znpb_priv *priv);

struct znpb_ft_telemetry {
	u32 active_v4;
	u32 active_v6;
	u32 active_nh;
	u32 collisions;
	u32 port_flushes;
	u32 cap_flushes;
};

/* znpb_flow_offload.c */
int znpb_flow_offload_init(struct znpb_priv *priv, bool enabled);
void znpb_flow_offload_bump_gen4(struct znpb_priv *priv);
void znpb_flow_offload_flush_port(struct znpb_priv *priv, u8 hw_port);
void znpb_flow_offload_sync_caps_locked(struct znpb_priv *priv,
					bool hw_already_wiped);
u32 znpb_flow_offload_active_flows_locked(const struct znpb_priv *priv);
void znpb_flow_offload_read_telemetry(struct znpb_priv *priv,
				      struct znpb_ft_telemetry *out);
int znpb_flow_offload_debugfs_show(struct seq_file *m, struct znpb_priv *priv);
int znpb_flow_offload_set_enabled(struct znpb_priv *priv, bool enabled);
int znpb_flow_offload_set_auto(struct znpb_priv *priv);
int znpb_flow_offload_update_nh_port(struct znpb_priv *priv, u16 nh_idx,
				     u8 new_dst_hw_port, u16 opt_vlan_vid);
int znpb_flow_offload_roam_redirect(struct znpb_priv *priv,
				    const u8 sta_dmac[ETH_ALEN],
				    u8 new_dst_hw_port, u16 opt_vlan_vid,
				    u32 *out_updated_nhs);
int znpb_ndo_setup_tc(struct net_device *dev, enum tc_setup_type type,
		      void *type_data);

/* znpb_main.c shared datapath & IDM Queue 0 OMCI / EPON OAM TX */
netdev_tx_t znpb_netdev_xmit(struct sk_buff *skb, struct net_device *ndev);
netdev_features_t znpb_features_check(struct sk_buff *skb,
				      struct net_device *dev,
				      netdev_features_t features);
int znpb_idm_q0_xmit_omci(struct znpb_priv *priv, const u8 *wire_in,
			  u16 wire_in_len, u16 omcc_gem_id, bool add_ppu_hdr);
int znpb_idm_q0_xmit_epon_oam(struct znpb_priv *priv, const u8 *oam_frame,
			      u16 frame_len, u16 llid_idx);

#endif /* __ZNPB_DRV_H__ */
