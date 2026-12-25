// SPDX-License-Identifier: GPL-2.0-only
/*
 * znpb_pon_serdes.c — Declarative Dual-SoC (ZX279133 / ZX279132) × 6-Optical-Mode
 * PON SerDes & PLL Hardware Abstraction Layer for `zte-npu-native.ko` (`W3-G62`).
 *
 * Covers GPON, 10G XG-PON1, 10G XGS-PON, 1G EPON, 10G-EPON Asymmetric & Symmetric,
 * preserving SerDes clock output (`+0x54 BIT(0)`) across `PON_TOP + 0x18` MAC
 * domain switches (`FG-W3-062` / AXI hang redline).
 */
#include <linux/clk/zx279133-pll.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "znpb_pon.h"

static const u32 znpb_133_gpon_prof[49] = {
	0xe0000004U, 0x50a840a1U, 0x013e860fU, 0x0210c073U,
	0x00000048U, 0x00000000U, 0x00ff8000U, 0x00238720U,
	0x80000300U, 0x00070000U, 0x0c633830U, 0x00000e46U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x85a85100U, 0x00000000U, 0x03006b2aU, 0x64002200U,
	0x34000003U, 0x00000100U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x63f48091U, 0x01000000U, 0x10cb3f00U,
	0xa9404000U, 0x10670002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000001cU, 0x8028c000U, 0x000000ffU, 0x55555500U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_133_epon_prof[49] = {
	0xe0000004U, 0x4fa840a1U, 0x013e860fU, 0x0210c073U,
	0x00000048U, 0x00000000U, 0x00ff8000U, 0x00238720U,
	0x80000000U, 0x00020000U, 0x0c633830U, 0x00000007U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0xc5a85100U, 0x00000000U, 0x01002a2aU, 0x66002200U,
	0x34000003U, 0x00000100U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x00648091U, 0x01000000U, 0x00003700U,
	0xa9404000U, 0x10640002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000001cU, 0x80000007U, 0x000000ffU, 0x55555500U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_133_xgpon_prof[49] = {
	0xe0000004U, 0x50a840a1U, 0x013e860fU, 0x0210c073U,
	0x00000048U, 0x00000000U, 0x00ff8000U, 0x00238520U,
	0x80000200U, 0x00030000U, 0x0c633830U, 0x00000007U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x05a85100U, 0x00000000U, 0x0f002b2aU, 0x60002200U,
	0x34000003U, 0x00000100U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x63f48091U, 0x01000000U, 0x10cb3f00U,
	0xa9404000U, 0x10670002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000001cU, 0x802dc100U, 0x000000ffU, 0x55555500U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_133_xgspon_prof[49] = {
	0xe0000004U, 0x50a840a1U, 0x013e860fU, 0x0210c073U,
	0x00000048U, 0x00000000U, 0x00ff8000U, 0x00238120U,
	0x80001000U, 0x00020000U, 0x0c633830U, 0x00000e46U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x05a85100U, 0x00000000U, 0x0f002b2aU, 0x60002200U,
	0x34000003U, 0x00000100U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x63f48091U, 0x01000000U, 0x10cb3f00U,
	0xa9404000U, 0x10670002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000001cU, 0x802dc500U, 0x000000ffU, 0x55555555U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_133_10gepon_asym_prof[49] = {
	0xe0000004U, 0x50a840a1U, 0x013e864fU, 0x0418c1f3U,
	0x0000004cU, 0x00290000U, 0x00ff8000U, 0x00238220U,
	0x80000100U, 0x00050000U, 0x0c633830U, 0x00000e46U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x05a85100U, 0x02000000U, 0x4f002b2aU, 0x60002220U,
	0x34000003U, 0x00000d00U, 0x00000080U, 0x00000000U,
	0x200574a8U, 0x67748093U, 0x01000000U, 0x40003f00U,
	0xa9404000U, 0x10108002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000201cU, 0x8028e100U, 0x000000ffU, 0x55555500U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_133_10gepon_sym_prof[49] = {
	0xe0000004U, 0x50a840a1U, 0x013e864fU, 0x0210c073U,
	0x00000048U, 0x00000000U, 0x00ff8000U, 0x00238120U,
	0x80001000U, 0x00020000U, 0x0c633830U, 0x00000e46U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x05a85100U, 0x00000000U, 0x4f002b2aU, 0x60002200U,
	0x34000003U, 0x00000100U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x67748091U, 0x01000000U, 0x40003f00U,
	0xa9404000U, 0x10670002U, 0x000000daU, 0xf20000c8U,
	0x103f103fU, 0x01000200U, 0x00020001U, 0x10000000U,
	0x0000001cU, 0x802dc500U, 0x000000ffU, 0x55555500U,
	0x55555555U, 0x00555555U, 0x30000818U, 0x40002000U,
	0x0000000cU, 0x01000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_gpon_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0105c787U, 0x18d80200U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020325U,
	0x8f000000U, 0x0047000aU, 0x0c633930U, 0x00000007U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x03a81140U, 0x00000000U, 0x030068eaU, 0x24092210U,
	0x00000009U, 0x00000000U, 0x00000080U, 0x00000000U,
	0x200514a8U, 0x00000091U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000001cU, 0x00000000U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_epon_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0105c787U, 0x19000200U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020125U,
	0x8f000000U, 0x0045000aU, 0x0c633930U, 0x00000007U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x03a81140U, 0x00000000U, 0x010058eaU, 0x26292210U,
	0x00000029U, 0x00000000U, 0x00000080U, 0x00000000U,
	0x200514a8U, 0x00000091U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000001cU, 0x00000000U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_xgpon_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0105c787U, 0x18d80200U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020525U,
	0x8f000500U, 0x0043000aU, 0x0c633930U, 0x00000aa8U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x05a81140U, 0x00000000U, 0x0f00296aU, 0xa00d2210U,
	0x0000000dU, 0x00000000U, 0x00000080U, 0x00000000U,
	0x200514a8U, 0x00000091U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000001cU, 0x00000100U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_xgspon_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0105c787U, 0x18d80200U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020125U,
	0x8f000300U, 0x0042000aU, 0x0c633930U, 0x000000abU,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x04681140U, 0x00000000U, 0x0f00281aU, 0xa00d2210U,
	0x0000000dU, 0x00000000U, 0x00000080U, 0x00000000U,
	0x200514a8U, 0x00000091U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000005cU, 0x00000500U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_10gepon_asym_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0145c787U, 0x04000300U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020425U,
	0x8f000000U, 0x0045000aU, 0x0c633930U, 0x00000aa8U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x04681140U, 0x00000000U, 0x8f04281aU, 0xa00d2230U,
	0x0000000dU, 0x00000400U, 0x00000080U, 0x00000000U,
	0x200554a8U, 0x00002013U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000005cU, 0x00000100U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const u32 znpb_132_10gepon_sym_prof[49] = {
	0x2af8c874U, 0x41d124a0U, 0x0145c787U, 0x19000200U,
	0x21965008U, 0x00190002U, 0x00000800U, 0x00020125U,
	0x8f000504U, 0x0042000aU, 0x0c633930U, 0x00000aa8U,
	0x00000020U, 0x00002000U, 0x00000000U, 0x00ff0000U,
	0x04681140U, 0x00000000U, 0x8f00281aU, 0xa00d2210U,
	0x0000000dU, 0x00000000U, 0x00000080U, 0x00000000U,
	0x200514a8U, 0x00000091U, 0x01000000U, 0x00003a00U,
	0x005fff0fU, 0x00000002U, 0x000000daU, 0x00000048U,
	0x00000000U, 0x00000400U, 0xffff0000U, 0x10000000U,
	0x0000005cU, 0x00000500U, 0xa352943fU, 0x33333333U,
	0x33333333U, 0x03003333U, 0x00000818U, 0x0000000dU,
	0x00000000U, 0x00000000U, 0x00000080U, 0x00010000U,
	0x00000000U,
};

static const struct znpb_pon_serdes_desc znpb_pon_serdes_table[] = {
	{ NNP_PON_MODE_EPON,         false, true,  1U, 0x20101054U, 0x04000000U, "133-epon",     znpb_133_epon_prof },
	{ NNP_PON_MODE_10GEPON_ASYM, false, true,  4U, 0x20101054U, 0x04000000U, "133-10gepona", znpb_133_10gepon_asym_prof },
	{ NNP_PON_MODE_10GEPON_SYM,  false, true,  6U, 0x20101054U, 0x04000000U, "133-10gepons", znpb_133_10gepon_sym_prof },
	{ NNP_PON_MODE_GPON,         false, false, 0U, 0x00202054U, 0x042673e2U, "133-gpon",     znpb_133_gpon_prof },
	{ NNP_PON_MODE_XGSPON,       false, false, 7U, 0x00202054U, 0x042673e2U, "133-xgspon",   znpb_133_xgspon_prof },
	{ NNP_PON_MODE_XGPON,        false, false, 3U, 0x00202054U, 0x042673e2U, "133-xgpon",    znpb_133_xgpon_prof },

	{ NNP_PON_MODE_EPON,         true,  true,  1U, 0x00202855U, 0x0a000000U, "132-epon",     znpb_132_epon_prof },
	{ NNP_PON_MODE_10GEPON_ASYM, true,  true,  4U, 0x00202855U, 0x0a000000U, "132-10gepona", znpb_132_10gepon_asym_prof },
	{ NNP_PON_MODE_10GEPON_SYM,  true,  true,  6U, 0x00202855U, 0x0a000000U, "132-10gepons", znpb_132_10gepon_sym_prof },
	{ NNP_PON_MODE_GPON,         true,  false, 0U, 0x20202054U, 0x0a2673e3U, "132-gpon",     znpb_132_gpon_prof },
	{ NNP_PON_MODE_XGSPON,       true,  false, 7U, 0x20202054U, 0x0a2673e3U, "132-xgspon",   znpb_132_xgspon_prof },
	{ NNP_PON_MODE_XGPON,        true,  false, 3U, 0x20202054U, 0x0a2673e3U, "132-xgpon",    znpb_132_xgpon_prof },
};

const struct znpb_pon_serdes_desc *
znpb_pon_serdes_lookup(bool is_zx279132, u8 *mode_inout)
{
	u8 mode = mode_inout ? *mode_inout : NNP_PON_MODE_XGPON;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(znpb_pon_serdes_table); ++i) {
		const struct znpb_pon_serdes_desc *d =
			&znpb_pon_serdes_table[i];

		if (d->is_zx279132 == is_zx279132 && d->mode == mode)
			return d;
	}
	if (mode_inout)
		*mode_inout = NNP_PON_MODE_XGPON;
	return is_zx279132 ? &znpb_pon_serdes_table[11] :
			     &znpb_pon_serdes_table[5];
}

void znpb_pon_serdes_isolate(struct znpb_pon_ctx *pon)
{
	u32 val;

	if (!pon || !pon->core || pon->core->is_zx279132 ||
	    !pon->serdes_base || !pon->topcrm_base)
		return;
	if (!(readl(pon->topcrm_base + 0x44U) & BIT(0)) ||
	    (readl(pon->topcrm_base + 0x70U) & GENMASK(1, 0)) != GENMASK(1, 0))
		return;

	/* Squelch RX/CDR WITHOUT clearing SerDes clock output (`+0x54 BIT(0)`) */
	val = readl(pon->serdes_base + 0x90U);
	writel((val & ~GENMASK(14, 13)) | BIT(14), pon->serdes_base + 0x90U);
	val = readl(pon->serdes_base + 0x40U);
	writel(val | BIT(15), pon->serdes_base + 0x40U);
	(void)readl(pon->serdes_base + 0x40U);
}

void znpb_pon_serdes_unlock(struct znpb_pon_ctx *pon)
{
	if (!pon || !pon->serdes_base || !pon->topcrm_base)
		return;
	if (!(readl(pon->topcrm_base + 0x44U) & BIT(0)) ||
	    (readl(pon->topcrm_base + 0x70U) & GENMASK(1, 0)) != GENMASK(1, 0))
		return;

	writel(readl(pon->serdes_base + 0x90U) & ~GENMASK(14, 13),
	       pon->serdes_base + 0x90U);
	writel(readl(pon->serdes_base + 0x40U) & ~BIT(15),
	       pon->serdes_base + 0x40U);
	(void)readl(pon->serdes_base + 0x40U);
}

static void znpb_pon_write_profile49(struct znpb_pon_ctx *pon,
				     const u32 *profile, bool override_a0)
{
	unsigned int i;

	for (i = 0; i < 49U; ++i) {
		u32 w = (override_a0 && i == 40U) ?
			pon->gpon_serdes_a0 : profile[i];

		writel(w, pon->serdes_base + 4U * i);
	}
}

static void znpb_132_serdes_apply(struct znpb_pon_ctx *pon,
				  const struct znpb_pon_serdes_desc *desc,
				  bool force)
{
	bool epon_pll = nnp_pon_mode_is_epon(desc->mode);
	u32 val;

	if (!pon->serdes_pll_base)
		return;
	if (!force &&
	    (readl(pon->serdes_pll_base + 0x20U) & BIT(0)) &&
	    (readl(pon->serdes_base + 0xd0U) & BIT(0)) &&
	    readl(pon->topcrm_base + 0xc0U) == desc->pll_cfg0 &&
	    readl(pon->serdes_base + 0x1cU) == desc->profile[0x1cU / 4U] &&
	    readl(pon->serdes_base + 0x48U) == desc->profile[0x48U / 4U] &&
	    readl(pon->serdes_base + 0x94U) == desc->profile[0x94U / 4U]) {
		pon->serdes_seq_tag = "132-retained";
		return;
	}

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x10U,
				    GENMASK(5, 4), BIT(5), true);
	writel(desc->pll_cfg0, pon->topcrm_base + 0xc0U);
	writel(desc->pll_cfg1, pon->topcrm_base + 0xc4U);
	writel(desc->pll_cfg1 | BIT(28), pon->topcrm_base + 0xc4U);

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x0cU,
				    GENMASK(9, 8), BIT(9), true);

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x70U,
				    GENMASK(1, 0), 0U, true);
	usleep_range(10000, 11000);
	zx279133_topcrm_update_bits(pon->topcrm_base + 0x70U,
				    GENMASK(1, 0), GENMASK(1, 0), true);
	udelay(50);

	writel(0xffffffffU, pon->pon_base + 0x44U);
	writel(1U, pon->pon_base + 0x80U);

	writel(0x2af8c074U, pon->serdes_pll_base + 0x00U);
	writel(0x447424a0U, pon->serdes_pll_base + 0x04U);
	writel(epon_pll ? 0x01050707U : 0x01050700U,
	       pon->serdes_pll_base + 0x08U);
	writel(0x00000107U, pon->serdes_pll_base + 0x0cU);
	writel(0x00003100U, pon->serdes_pll_base + 0x10U);
	writel(0x4000003aU, pon->serdes_pll_base + 0x14U);
	writel(0x00000002U, pon->serdes_pll_base + 0x18U);
	writel(epon_pll ? 0x00130200U : 0x00130000U,
	       pon->serdes_pll_base + 0x1cU);
	writel(0x00003101U, pon->serdes_pll_base + 0x10U);
	(void)readl_poll_timeout(pon->serdes_pll_base + 0x20U, val,
				 val & BIT(0), 200, 20000);

	znpb_pon_write_profile49(pon, desc->profile, false);

	writel((readl(pon->serdes_base + 0x90U) & ~GENMASK(14, 13)) | BIT(14),
	       pon->serdes_base + 0x90U);
	writel(readl(pon->serdes_base + 0x40U) | BIT(15),
	       pon->serdes_base + 0x40U);
	val = (readl(pon->serdes_base + 0x7cU) | BIT(30)) & 0xc0ffffffU;
	writel(val | 0x15000000U, pon->serdes_base + 0x7cU);
	val = readl(pon->serdes_base + 0x80U) | BIT(12) | BIT(28);
	val = (val & 0xf000f000U) | 0x0ff00ff0U;
	writel(val, pon->serdes_base + 0x80U);
	writel(0x00808020U, pon->serdes_base + 0xb4U);
	writel(0x20200000U, pon->serdes_base + 0xb0U);
	writel(readl(pon->serdes_base + 0x54U) | BIT(0),
	       pon->serdes_base + 0x54U);
	(void)readl_poll_timeout(pon->serdes_base + 0xd0U, val,
				 val & BIT(0), 1000, 80000);
	pon->serdes_seq_tag = desc->seq_name;
}

int znpb_pon_serdes_apply(struct znpb_pon_ctx *pon,
			  const struct znpb_pon_serdes_desc *desc,
			  bool keep_profile, bool force)
{
	bool override_a0;
	u32 val;
	int ret;

	if (!pon || !desc || !pon->serdes_base || !pon->topcrm_base)
		return -EINVAL;
	if (pon->core && pon->core->is_zx279132) {
		znpb_132_serdes_apply(pon, desc, force);
		return 0;
	}
	if (keep_profile) {
		pon->serdes_seq_tag = "133-retained";
		return 0;
	}

	override_a0 = (desc->mode == NNP_PON_MODE_GPON &&
		       pon->has_gpon_serdes_a0);

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x10U,
				    GENMASK(5, 4), BIT(5), true);
	(void)readl(pon->topcrm_base + 0x10U);

	writel(readl(pon->topcrm_base + 0xc4U) | BIT(28),
	       pon->topcrm_base + 0xc4U);
	udelay(20);
	writel(desc->pll_cfg0, pon->topcrm_base + 0xc0U);
	writel(desc->pll_cfg1, pon->topcrm_base + 0xc4U);
	udelay(50);

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x0cU,
				    GENMASK(9, 8), BIT(9), true);
	udelay(20);

	zx279133_topcrm_update_bits(pon->topcrm_base + 0x70U,
				    GENMASK(1, 0), 0U, true);
	usleep_range(10000, 11000);
	zx279133_topcrm_update_bits(pon->topcrm_base + 0x70U,
				    GENMASK(1, 0), GENMASK(1, 0), true);
	usleep_range(10000, 11000);

	znpb_pon_write_profile49(pon, desc->profile, override_a0);

	writel((readl(pon->serdes_base + 0x90U) & ~GENMASK(14, 13)) | BIT(14),
	       pon->serdes_base + 0x90U);
	writel(readl(pon->serdes_base + 0x40U) | BIT(15),
	       pon->serdes_base + 0x40U);
	writel(readl(pon->serdes_base + 0x54U) | BIT(0),
	       pon->serdes_base + 0x54U);

	ret = readl_poll_timeout(pon->serdes_base + 0xd0U, val,
				 val & BIT(0), 1000, 250000);
	pon->serdes_seq_tag = ret ? "133-pll-pending" : desc->seq_name;
	return 0;
}
