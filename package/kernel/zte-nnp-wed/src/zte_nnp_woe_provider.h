/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zte_nnp_woe_provider.h — Multi-Vendor WOE Hardware Lease & Track-B 32B Contract
 *
 * Enforces strict mutual exclusion between:
 *   - Track A (`kmod-zte-nnp-wed`): MediaTek Connac2 (`MT7915/7916`) & Connac3
 *     (`MT7993/7992/7996` Wi-Fi 7 EHT/MLO) `76B MT_TXD + fw_txp` (`desc_mode = 0`)
 *     via standard Linux `7.3.10` `mtk_soc_wed_ops`;
 *   - Track B (`ZTE_WOE_PROF_QCA_ATH12K_32B` reserved contract): Qualcomm
 *     `QCN9224 / Dual-QCN6224 (17cb:1109)` `ath12k` `32B TCL3/REO8` (`desc_mode = 1`)
 *     with `64 KiB` PCIe Inbound iATU doorbell window (`0x19200000`) and PPU
 *     `chip_gen2 == 2` (`NNP_WOE_CHIP_QCA32B`), sharing `ZX279133` global
 *     `WOE_GLB_DESC_MODE (NPPT+0x0190)` & `32 MiB woe_ddr` without conflict (`HAL-18`).
 *
 * Zero C bitfields (`FG-030`). Host & Kernel C11 compatible.
 */
#ifndef _ZTE_NNP_WOE_PROVIDER_H
#define _ZTE_NNP_WOE_PROVIDER_H

#ifdef __KERNEL__
#include <linux/build_bug.h>
#include <linux/types.h>
struct pci_dev;
#define ZTE_WOE_PROV_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct pci_dev;
typedef uint64_t phys_addr_t;
typedef uint32_t u32;
#define ZTE_WOE_PROV_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

/* Global `NPPT + 0x0190` (`WOE_GLB_DESC_MODE`) & `WOE + 0x40c0/0x40c4` modes */
#define ZTE_WOE_GLB_DESC_MODE_MTK_76B	0U /* 16B/20B NP_SEC -> 76B MT_TXD+fw_txp */
#define ZTE_WOE_GLB_DESC_MODE_QCA_32B	1U /* 32B NP_SEC     -> 32B QCA TCL3/REO8 */
#define ZTE_NNP_WOE_UNMAPPED_BAND	0xffU

/* Frozen Track-B (`QCN9224 / QCN6224` `ath12k`) 32B Hardware Constants (`HAL-18`) */
#define ZTE_WOE_QCA_TCL3_DESC_BYTES	32U
#define ZTE_WOE_QCA_REO8_DESC_BYTES	32U
#define ZTE_WOE_QCA_NP_SEC_BYTES	32U
#define ZTE_WOE_QCA_IATU_TARGET_PHYS	0x19200000ULL /* ZX279133 WOE MMIO base */
#define ZTE_WOE_QCA_IATU_WINDOW_BYTES	0x00010000U   /* 64 KiB Inbound iATU window */
#define ZTE_WOE_QCA_GLB_DESC_REG_OFF	0x00000190U   /* NPPT + 0x0190 */
#define ZTE_WOE_QCA_TX_DESC_LEN_REG_OFF	0x000040c0U   /* WOE  + 0x40c0 = 32 */
#define ZTE_WOE_QCA_TXD_LEN_REG_OFF	0x000040c4U   /* WOE  + 0x40c4 = 32 */
#define ZTE_WOE_QCA_DMAD_EXT_REG_OFF	0x000041a4U   /* WOE  + 0x41a4 = 1 */
#define ZTE_WOE_QCA_PAYLOAD_LOC_REG_OFF	0x000042c0U   /* WOE  + 0x42c0 = 0x0801 */

enum zte_nnp_woe_profile {
	ZTE_WOE_PROF_NONE            = 0,
	ZTE_WOE_PROF_MTK_CONNAC2     = 1, /* MT7915/7916: [1024..3071] + [4096..6143] */
	ZTE_WOE_PROF_MTK_CONNAC3_2B  = 2, /* MT7993/7992: [8192..10239] + [10240..12287] */
	ZTE_WOE_PROF_MTK_CONNAC3_3B  = 3, /* MT7996 3B:   1024 + 1536 + 1536 == 4096 <= TKPLA */
	ZTE_WOE_PROF_QCA_ATH12K_32B  = 4, /* QCN9224/6224: desc_mode=1 (32B TCL3/REO8 + iATU) */
};

/*
 * Frozen Track-B 32-byte `NP_SECTION` layout emitted by PPU Stage-5 when
 * `chip_gen2 == 2` (`NNP_WOE_CHIP_QCA32B`), carrying lossless 12-bit `peer_id`
 * (`wcid12`) and 6-bit `vdev_id` (`bss6`) with zero C bitfields (`FG-030`).
 */
struct zte_nnp_woe_qca32b_np_sec {
	uint32_t buf_addr_lo32;      /* DW0: Buffer physical address [31:0] */
	uint32_t buf_info_cookie32;  /* DW1: [7:0] paddr_hi8 | [28:12] sw_cookie17 */
	uint32_t tcl_ctrl_encap32;   /* DW2: encap_type=2(Eth), search_type, to_fw=0 */
	uint32_t len16_and_tid_qos32;/* DW3: [15:0] data_length | [26:24] tid3 */
	uint32_t meta_peer_vdev32;   /* DW4: [11:0] peer_id12 | [21:16] vdev_id6 */
	uint32_t tcl_flags_dscp32;   /* DW5: L3/L4 checksum & mesh/mld flags */
	uint32_t reserved_dw6;       /* DW6: 0 */
	uint32_t ring_id_loop32;     /* DW7: [27:20] ring_id | [31:28] looping_count */
};
ZTE_WOE_PROV_STATIC_ASSERT(sizeof(struct zte_nnp_woe_qca32b_np_sec) == 32U,
			   "Track-B QCA 32B NP_SECTION must be exactly 32 bytes");

struct zte_nnp_woe_lease_info {
	uint32_t profile;      /* enum zte_nnp_woe_profile */
	uint8_t  is_zx279132;
	uint8_t  desc_mode;    /* 0 = MTK 76B, 1 = QCA 32B */
	uint8_t  max_bands;    /* 3 on ZX279133, 2 on ZX279132 */
	uint8_t  active_bands;
	uint64_t reg_phys;
	uint64_t ddr_phys;
	uint64_t ddr_size;
};

int zte_nnp_woe_claim(enum zte_nnp_woe_profile prof, const char *owner_tag,
		      struct zte_nnp_woe_lease_info *out_info);
void zte_nnp_woe_release(enum zte_nnp_woe_profile prof, const char *owner_tag);
enum zte_nnp_woe_profile zte_nnp_woe_active_profile(void);

/*
 * Reserved Track-B PCIe Inbound iATU Window Mapper (`0x19200000`, `64 KiB`).
 * Requires an active `ZTE_WOE_PROF_QCA_ATH12K_32B` lease on `ZX279133`.
 */
int zte_nnp_pcie_map_inbound_iatu(struct pci_dev *pdev,
				  phys_addr_t target_phys,
				  size_t win_bytes,
				  u32 *out_pci_bus_addr);

#endif /* _ZTE_NNP_WOE_PROVIDER_H */
