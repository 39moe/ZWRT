// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scheme B STAR SG350H Primary 2.5G XMAC0/1 + Synopsys DW-XPCS + Uni-SerDes
 * `phylink` Engine (`FG-062`: `2500base-x`, `sgmii`, `10gbase-r`, Zero libm,
 * < 512B stack frames).
 *
 * Implements the exact ZX279133/132 silicon bring-up sequence:
 *   - Platform `dw-xpcs` direct C45 access via `mdiodev_c45_read/write/modify`;
 *   - `2500base-x` PCS type `0x0e` + PMA low-power pulse + PSEQ `Power_Good(4)` +
 *     VEND2 `BMCR_SPEED1000|BMCR_FULLDPLX` + `DIG_CTRL1=BIT(13)` + `PCS_MODE=2`;
 *   - `SGMII` PCS type `1` + PCS low-power PSEQ pulse + GPY211C/YT8821 `config_inband`
 *     AN-disabled polarity matching;
 *   - Post-XPCS `NPPT_GLB_LINK_STATUS (0x84)` link verification & Uni-SerDes RX/TX
 *     re-arm bounce on `2500base-x <-> sgmii` transitions;
 *   - SOPC clock-gate (`0x00b8 BIT(4)`), `SOPC_READY (0x342a4)`, `4295..4395 us`
 *     stabilization window, and `SOPC_SEND_EN (0x342c0)` publication.
 */
#include <linux/delay.h>
#include <linux/mii.h>
#include <linux/of_mdio.h>
#include <linux/property.h>
#include "nnp_drv.h"

#define NNP_XPCS_VR_MII_DIG_CTRL1	0x8000U
#define NNP_XPCS_VR_MII_AN_CTRL	0x8001U
#define NNP_XPCS_VR_XS_PCS_DIG_CTRL1	0x8000U
#define NNP_XPCS_VR_XS_PCS_XAUI_CTRL	0x8004U
#define NNP_XPCS_VR_XS_PCS_DIG_STS	0x8010U
#define NNP_XPCS_MAC_AUTO_SW		BIT(9)
#define NNP_XPCS_2G5_EN		BIT(2)
#define NNP_XPCS_AN_INTR_EN		BIT(0)
#define NNP_XPCS_SGMII_LINK_STS	BIT(4)
#define NNP_XPCS_PCS_MODE_MASK		GENMASK(2, 1)
#define NNP_XPCS_LOW_POWER		BIT(11)
#define NNP_XPCS_SPEED_SEL		BIT(13)
#define NNP_XPCS_SR_MII_SPEED_MASK	(BIT(13) | BIT(6) | BIT(5))
#define NNP_XPCS_DUPLEX		BIT(8)
#define NNP_XPCS_PSEQ_MASK		GENMASK(4, 2)
#define NNP_XPCS_PSEQ_IDLE		0x4U

static inline u32 nnp_xmac_base_off(const struct nnp_priv *priv)
{
	return priv->primary_xmac_idx == 0U ? NNP_XMAC0_BASE : NNP_XMAC1_BASE;
}

static inline u32 nnp_xmac_reset_bit(const struct nnp_priv *priv)
{
	return priv->primary_xmac_idx == 0U ? BIT(10) : BIT(11);
}

static inline u32 nnp_xmac_sopc_ready_reg(const struct nnp_priv *priv)
{
	return priv->primary_xmac_idx == 0U ? 0x342a4U : 0x342a8U;
}

static inline u32 nnp_xmac_sopc_send_reg(const struct nnp_priv *priv)
{
	return priv->primary_xmac_idx == 0U ? 0x342c0U : 0x342c4U;
}

static inline u32 nnp_xmac_sopc_duplex_bit(const struct nnp_priv *priv)
{
	return priv->primary_xmac_idx == 0U ? BIT(4) : BIT(5);
}

void nnp_xmac_set_enabled(struct nnp_priv *priv, bool enabled)
{
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);
	u32 val;

	val = readl(xmac + NNP_XMAC_RX_CTRL);
	writel(enabled ? (val | NNP_XMAC_ENABLE) : (val & ~NNP_XMAC_ENABLE),
	       xmac + NNP_XMAC_RX_CTRL);

	val = readl(xmac + NNP_XMAC_TX_CTRL);
	writel(enabled ? (val | NNP_XMAC_ENABLE) : (val & ~NNP_XMAC_ENABLE),
	       xmac + NNP_XMAC_TX_CTRL);
}

static int nnp_xpcs_read(struct nnp_priv *priv, int devad, int reg)
{
	return mdiodev_c45_read(priv->xpcs_mdiodev, devad, reg);
}

static int nnp_xpcs_write(struct nnp_priv *priv, int devad, int reg, u16 val)
{
	return mdiodev_c45_write(priv->xpcs_mdiodev, devad, reg, val);
}

static int nnp_xpcs_modify(struct nnp_priv *priv, int devad, int reg,
			    u16 mask, u16 set)
{
	return mdiodev_c45_modify(priv->xpcs_mdiodev, devad, reg, mask, set);
}

static int nnp_xpcs_set_bypass(struct nnp_priv *priv, bool enabled)
{
	int val;

	if (!priv->xpcs_mdiodev)
		return 0;
	if (priv->is_zx279132)
		enabled = false;
	val = nnp_xpcs_read(priv, MDIO_MMD_PCS, NNP_XPCS_BYPASS_REG);
	if (val < 0)
		return val;
	if (enabled)
		val |= NNP_XPCS_BYPASS_EN;
	else
		val &= ~NNP_XPCS_BYPASS_EN;
	return nnp_xpcs_write(priv, MDIO_MMD_PCS, NNP_XPCS_BYPASS_REG,
			       (u16)val);
}

static int nnp_xpcs_wait_reset(struct nnp_priv *priv)
{
	int val, ret;

	ret = read_poll_timeout(nnp_xpcs_read, val,
				val < 0 || !(val & BIT(15)), 859, 859 * 400,
				false, priv, MDIO_MMD_PCS, MII_BMCR);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	ret = read_poll_timeout(nnp_xpcs_read, val,
				val < 0 || !(val & BIT(15)), 859, 859 * 400,
				false, priv, MDIO_MMD_VEND2, MII_BMCR);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	return nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
				BIT(3) | BIT(8), 0);
}

static int nnp_xpcs_clear_mode(struct nnp_priv *priv)
{
	int ret;

	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR, BMCR_ANENABLE, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
			       NNP_XPCS_AN_INTR_EN | NNP_XPCS_SGMII_LINK_STS,
			       0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_DIG_CTRL1,
			       NNP_XPCS_MAC_AUTO_SW | NNP_XPCS_2G5_EN, 0);
	if (ret)
		return ret;
	return nnp_xpcs_modify(priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_CTRL1,
				NNP_XPCS_2G5_EN, 0);
}

static int nnp_xpcs_apply_sgmii_vend2(struct nnp_priv *priv, int speed,
				       int duplex, bool sgmii_an)
{
	u16 an_ctrl = NNP_XPCS_SGMII_LINK_STS |
		      FIELD_PREP(NNP_XPCS_PCS_MODE_MASK, 2);
	u16 dig1 = 0x2000U;
	u16 bmcr = 0U;
	int ret;

	if (speed == SPEED_1000)
		bmcr |= BMCR_SPEED1000;
	else if (speed == SPEED_100)
		bmcr |= BMCR_SPEED100;
	else if (speed != SPEED_10)
		return -EOPNOTSUPP;

	if (duplex != DUPLEX_HALF)
		bmcr |= BMCR_FULLDPLX;
	if (sgmii_an) {
		an_ctrl |= NNP_XPCS_AN_INTR_EN;
		dig1 |= NNP_XPCS_MAC_AUTO_SW;
		bmcr |= BMCR_ANENABLE;
	}
	ret = nnp_xpcs_write(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
			      an_ctrl);
	if (ret)
		return ret;
	ret = nnp_xpcs_write(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_DIG_CTRL1,
			      dig1);
	if (ret)
		return ret;
	return nnp_xpcs_write(priv, MDIO_MMD_VEND2, MII_BMCR, bmcr);
}

static int nnp_xpcs_sgmii_quirk(struct nnp_priv *priv)
{
	int val, ret;

	ret = nnp_xpcs_wait_reset(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_clear_mode(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, 7, 1);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_XAUI_CTRL, BIT(0), 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PMAPMD, MII_BMCR,
			       NNP_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR,
			       NNP_XPCS_SR_MII_SPEED_MASK, BIT(6));
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR,
			       NNP_XPCS_DUPLEX, NNP_XPCS_DUPLEX);
	if (ret)
		return ret;

	(void)read_poll_timeout(nnp_xpcs_read, val,
				val < 0 ||
				FIELD_GET(NNP_XPCS_PSEQ_MASK, (u32)val) ==
				NNP_XPCS_PSEQ_IDLE,
				859, 20000, false, priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_STS);
	if (val < 0)
		return val;

	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_LOW_POWER, NNP_XPCS_LOW_POWER);
	if (ret)
		return ret;
	ret = read_poll_timeout(nnp_xpcs_read, val,
				val < 0 ||
				FIELD_GET(NNP_XPCS_PSEQ_MASK, (u32)val) !=
				NNP_XPCS_PSEQ_IDLE,
				859, 859 * 400, true, priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_STS);
	if (ret)
		return ret;
	if (val < 0)
		return val;

	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_LOW_POWER, 0);
	if (ret)
		return ret;
	(void)read_poll_timeout(nnp_xpcs_read, val,
				val < 0 ||
				FIELD_GET(NNP_XPCS_PSEQ_MASK, (u32)val) ==
				NNP_XPCS_PSEQ_IDLE,
				859, 50000, false, priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_STS);
	if (val < 0)
		return val;

	return nnp_xpcs_apply_sgmii_vend2(priv, SPEED_1000, DUPLEX_FULL, false);
}

static int nnp_xpcs_2500basex_quirk(struct nnp_priv *priv)
{
	int val, ret;

	ret = nnp_xpcs_wait_reset(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_clear_mode(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, 7, 0x0eU);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PMAPMD, MII_BMCR,
			       NNP_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PMAPMD, MII_BMCR,
			       NNP_XPCS_LOW_POWER, NNP_XPCS_LOW_POWER);
	if (ret)
		return ret;
	usleep_range(859, 959);
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PMAPMD, MII_BMCR,
			       NNP_XPCS_LOW_POWER, 0);
	if (ret)
		return ret;

	(void)read_poll_timeout(nnp_xpcs_read, val,
				val < 0 ||
				FIELD_GET(NNP_XPCS_PSEQ_MASK, (u32)val) ==
				NNP_XPCS_PSEQ_IDLE,
				859, 20000, false, priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_STS);
	if (val < 0)
		return val;

	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR,
			       BMCR_ANENABLE | BMCR_SPEED1000 | BMCR_SPEED100 |
			       BMCR_FULLDPLX,
			       BMCR_SPEED1000 | BMCR_FULLDPLX);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2,
			       NNP_XPCS_VR_MII_DIG_CTRL1,
			       NNP_XPCS_MAC_AUTO_SW | NNP_XPCS_2G5_EN |
			       BIT(13), BIT(13));
	if (ret)
		return ret;
	return nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
				NNP_XPCS_AN_INTR_EN | NNP_XPCS_SGMII_LINK_STS |
				NNP_XPCS_PCS_MODE_MASK,
				priv->is_zx279132 ? 0U :
				FIELD_PREP(NNP_XPCS_PCS_MODE_MASK, 2));
}

static inline bool nnp_is_xmac1_10gbaser(const struct nnp_priv *priv,
					  phy_interface_t interface)
{
	return priv->primary_xmac_idx == 1U &&
	       interface == PHY_INTERFACE_MODE_10GBASER;
}

static int nnp_xpcs_10gbaser_quirk(struct nnp_priv *priv)
{
	int ctrl, ret;

	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL2, 0);
	if (ret)
		return ret;
	ctrl = nnp_xpcs_read(priv, MDIO_MMD_PCS, MDIO_CTRL1);
	if (ctrl < 0)
		return ctrl;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL1,
			      (u16)(ctrl | MDIO_CTRL1_LPOWER));
	if (ret)
		return ret;
	usleep_range(1000, 1100);
	return nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL1,
			       (u16)(ctrl & ~MDIO_CTRL1_LPOWER));
}

/*
 * Program XPCS for standalone XMAC1 10GBASE-R before phylink samples MMD3 3.1
 * (e.g. ZX279132 G100 SFP 10GBASE-R).
 */
static int nnp_xpcs_10gbaser_setup(struct nnp_priv *priv)
{
	int ctrl, ret;

	ret = nnp_xpcs_wait_reset(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR,
			       BMCR_ANENABLE, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
			       NNP_XPCS_AN_INTR_EN | NNP_XPCS_SGMII_LINK_STS |
			       NNP_XPCS_PCS_MODE_MASK, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_DIG_CTRL1,
			       NNP_XPCS_MAC_AUTO_SW | NNP_XPCS_2G5_EN, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_DIG_CTRL1,
			       BIT(10) | BIT(9) | BIT(12) | NNP_XPCS_2G5_EN,
			       0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_DIG_CTRL1, 0, BIT(13));
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, 0x8007, GENMASK(12, 10), 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_XAUI_CTRL, BIT(0), 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL2, 0);
	if (ret)
		return ret;
	ctrl = nnp_xpcs_read(priv, MDIO_MMD_PCS, MDIO_CTRL1);
	if (ctrl < 0)
		return ctrl;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL1,
			      (u16)(ctrl | MDIO_CTRL1_LPOWER));
	if (ret)
		return ret;
	usleep_range(214000, 216000);
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL1,
			      (u16)(ctrl & ~MDIO_CTRL1_LPOWER));
	if (ret)
		return ret;
	if (priv->is_zx279132)
		return 0;
	return nnp_xpcs_set_bypass(priv, true);
}

static int nnp_xpcs_1000basex_quirk(struct nnp_priv *priv, bool an_en)
{
	u16 bmcr = BMCR_SPEED1000 | BMCR_FULLDPLX;
	int val, ret;

	ret = nnp_xpcs_wait_reset(priv);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, MII_BMCR,
			       BMCR_ANENABLE, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_AN_CTRL,
			       NNP_XPCS_AN_INTR_EN | NNP_XPCS_SGMII_LINK_STS |
			       NNP_XPCS_PCS_MODE_MASK, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_VEND2, NNP_XPCS_VR_MII_DIG_CTRL1,
			       NNP_XPCS_MAC_AUTO_SW | NNP_XPCS_2G5_EN, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_DIG_CTRL1,
			       NNP_XPCS_2G5_EN | BIT(9) | BIT(10) | BIT(12),
			       0);
	if (ret)
		return ret;
	ret = nnp_xpcs_write(priv, MDIO_MMD_PCS, MDIO_CTRL2, 1);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS,
			       NNP_XPCS_VR_XS_PCS_XAUI_CTRL, BIT(0), 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_SPEED_SEL, 0);
	if (ret)
		return ret;
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_LOW_POWER, NNP_XPCS_LOW_POWER);
	if (ret)
		return ret;
	usleep_range(1000, 1200);
	ret = nnp_xpcs_modify(priv, MDIO_MMD_PCS, MII_BMCR,
			       NNP_XPCS_LOW_POWER, 0);
	if (ret)
		return ret;
	(void)read_poll_timeout(nnp_xpcs_read, val,
				val < 0 ||
				FIELD_GET(NNP_XPCS_PSEQ_MASK, val) ==
				NNP_XPCS_PSEQ_IDLE,
				859, 20000, false, priv, MDIO_MMD_PCS,
				NNP_XPCS_VR_XS_PCS_DIG_STS);
	if (an_en)
		bmcr |= BMCR_ANENABLE | BMCR_ANRESTART;
	ret = nnp_xpcs_write(priv, MDIO_MMD_VEND2,
			      NNP_XPCS_VR_MII_DIG_CTRL1, 0x2000);
	if (ret)
		return ret;
	return nnp_xpcs_write(priv, MDIO_MMD_VEND2, MII_BMCR, bmcr);
}

static void nnp_xmac_reset_pulse(struct nnp_priv *priv)
{
	void __iomem *reset = priv->nppt_base + NNP_SYS_SOFT_RESET;
	u32 mask = nnp_xmac_reset_bit(priv);
	u32 val = readl(reset);

	writel(val & ~mask, reset);
	usleep_range(1718, 1818);
	writel(val | mask, reset);
}

static void nnp_xmac_program_regs(struct nnp_priv *priv, u32 speed_code,
				   int duplex)
{
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);
	u32 val;

	writel(0x00010000U, xmac + NNP_XMAC_TX_CTRL);
	val = readl(xmac + NNP_XMAC_TX_CTRL);
	writel((val & ~NNP_XMAC_SPEED_MASK) |
	       FIELD_PREP(NNP_XMAC_SPEED_MASK, speed_code),
	       xmac + NNP_XMAC_TX_CTRL);

	val = readl(xmac + NNP_XMAC_DUPLEX);
	if (duplex == DUPLEX_HALF)
		writel(val | NNP_XMAC_HALF_DUPLEX, xmac + NNP_XMAC_DUPLEX);
	else
		writel(val & ~NNP_XMAC_HALF_DUPLEX, xmac + NNP_XMAC_DUPLEX);

	writel(priv->is_zx279132 ? 0x3e800086U :
				   (0x3e8000c6U | NNP_XMAC_RX_IPC),
	       xmac + NNP_XMAC_RX_CTRL);
	writel(0x80000001U, xmac + NNP_XMAC_FRAME_CFG);
	writel(2U, xmac + NNP_XMAC_MODE_CFG);
	writel(readl(xmac + NNP_XMAC_MISC_CFG) | BIT(9),
	       xmac + NNP_XMAC_MISC_CFG);
}

static void nnp_xmac_set_pause(struct nnp_priv *priv, bool tx_pause,
				bool rx_pause)
{
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);
	u32 flow;

	flow = readl(xmac + NNP_XMAC_FLOW_CTRL);
	if (rx_pause)
		flow |= NNP_XMAC_TFE;
	else
		flow &= ~NNP_XMAC_TFE;
	flow &= ~NNP_XMAC_PT_MASK;
	if (tx_pause || rx_pause)
		flow |= FIELD_PREP(NNP_XMAC_PT_MASK, NNP_XMAC_PAUSE_TIME);
	writel(flow, xmac + NNP_XMAC_FLOW_CTRL);

	flow = readl(xmac + NNP_XMAC_RX_FLOW);
	if (tx_pause)
		flow |= NNP_XMAC_RX_FLOW_EN;
	else
		flow &= ~NNP_XMAC_RX_FLOW_EN;
	writel(flow, xmac + NNP_XMAC_RX_FLOW);
	WRITE_ONCE(priv->xmac_tx_pause, tx_pause);
	WRITE_ONCE(priv->xmac_rx_pause, rx_pause);
}

static int nnp_xmac_post_uni_rearm(struct nnp_priv *priv)
{
	u32 link_bit = BIT(priv->primary_xmac_idx);
	u32 glb_link = 0;
	unsigned long timeout_us;
	int ret;

	if (!priv->serdes)
		return 0;

	if (!priv->is_zx279132 && priv->primary_xmac_idx != 0U)
		return 0;

	if (!priv->serdes_rearm_needed) {
		(void)readl_poll_timeout(
			priv->nppt_base + NNP_GLB_LINK_STATUS,
			glb_link, glb_link & link_bit, 1000, 20000);
		if (glb_link & link_bit)
			return 0;
	}

	if (priv->is_zx279132) {
		timeout_us = 1000000UL;
	} else {
		usleep_range(2000, 2500);
		timeout_us = 200000UL;
	}

	if (priv->serdes_powered) {
		ret = phy_power_off(priv->serdes);
		if (ret)
			return ret;
		priv->serdes_powered = false;
	}
	ret = phy_power_on(priv->serdes);
	if (ret)
		return ret;
	priv->serdes_powered = true;
	priv->serdes_rearm_needed = false;
	if (!priv->is_zx279132)
		usleep_range(2000, 2500);

	(void)readl_poll_timeout(priv->nppt_base + NNP_GLB_LINK_STATUS,
				 glb_link, glb_link & link_bit, 1000,
				 timeout_us);
	return 0;
}

static int nnp_xmac1_10gbaser_preinit(struct nnp_priv *priv)
{
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);
	u32 gate, val;
	int ret;

	nnp_xmac_set_enabled(priv, false);
	gate = nnp_nppt_gate_get(priv, NNP_NPPT_GATE_SOPC);

	ret = nnp_xpcs_wait_reset(priv);
	if (ret)
		goto out_gate;
	if (priv->serdes && priv->serdes_powered) {
		ret = phy_power_off(priv->serdes);
		if (ret)
			goto out_gate;
		priv->serdes_powered = false;
	}
	nnp_xmac_reset_pulse(priv);
	usleep_range(10000, 12000);
	if (priv->serdes) {
		ret = phy_power_on(priv->serdes);
		if (ret)
			goto out_gate;
		priv->serdes_powered = true;
		usleep_range(2000, 2500);
	}
	ret = nnp_xpcs_10gbaser_quirk(priv);
	if (!ret && !priv->is_zx279132)
		ret = nnp_xpcs_set_bypass(priv, true);
	if (ret)
		goto out_gate;

	nnp_xmac_program_regs(priv, 0U, DUPLEX_FULL);

	val = readl(priv->nppt_base + NNP_SOPC_DUPLEX_REG);
	writel(val & ~nnp_xmac_sopc_duplex_bit(priv),
	       priv->nppt_base + NNP_SOPC_DUPLEX_REG);

	writel(readl(xmac + NNP_XMAC_TX_CTRL) | 0x10000U,
	       xmac + NNP_XMAC_TX_CTRL);
	writel(priv->is_zx279132 ? 0x3e800086U :
				   (0x3e8000c6U | NNP_XMAC_RX_IPC),
	       xmac + NNP_XMAC_RX_CTRL);
	writel(0x80000001U, xmac + NNP_XMAC_FRAME_CFG);
	writel(readl(xmac + NNP_XMAC_MISC_CFG) | 0x200U,
	       xmac + NNP_XMAC_MISC_CFG);

	usleep_range(4295, 4395);
	writel(1U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
	nnp_xmac_set_enabled(priv, true);
	ret = 0;

out_gate:
	nnp_nppt_gate_put(priv, gate);
	return ret;
}

static struct phylink_pcs *
nnp_mac_select_pcs(struct phylink_config *config, phy_interface_t interface)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);

	if (interface != PHY_INTERFACE_MODE_10GBASER &&
	    interface != PHY_INTERFACE_MODE_2500BASEX &&
	    interface != PHY_INTERFACE_MODE_1000BASEX &&
	    interface != PHY_INTERFACE_MODE_SGMII)
		return ERR_PTR(-EOPNOTSUPP);
	return xpcs_to_phylink_pcs(priv->xpcs);
}

static int nnp_mac_prepare(struct phylink_config *config, unsigned int mode,
			    phy_interface_t interface)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);
	phy_interface_t prev;
	int ret;

	if (!priv->serdes)
		return 0;
	if (priv->serdes_interface == interface && priv->serdes_powered) {
		if (nnp_is_xmac1_10gbaser(priv, interface))
			return nnp_xmac1_10gbaser_preinit(priv);
		return 0;
	}
	if (interface != PHY_INTERFACE_MODE_10GBASER &&
	    interface != PHY_INTERFACE_MODE_2500BASEX &&
	    interface != PHY_INTERFACE_MODE_1000BASEX &&
	    interface != PHY_INTERFACE_MODE_SGMII)
		return -EOPNOTSUPP;

	prev = priv->serdes_interface;
	nnp_flow_offload_flush_port(priv, priv->primary_hw_port ?
				     priv->primary_hw_port :
				     NNP_DEFAULT_PRIMARY_HW_PORT);
	nnp_xmac_set_enabled(priv, false);
	if (priv->serdes_powered) {
		ret = phy_power_off(priv->serdes);
		if (ret)
			return ret;
		priv->serdes_powered = false;
	}
	ret = phy_set_mode_ext(priv->serdes, PHY_MODE_ETHERNET, interface);
	if (!ret)
		ret = phy_power_on(priv->serdes);
	if (!ret) {
		priv->serdes_powered = true;
		priv->serdes_interface = interface;
		priv->host_interface = interface;
		priv->serdes_rearm_needed = true;
		usleep_range(2000, 2500);
		if (nnp_is_xmac1_10gbaser(priv, interface))
			return nnp_xmac1_10gbaser_preinit(priv);
		return 0;
	}
	if (prev != PHY_INTERFACE_MODE_NA &&
	    !phy_set_mode_ext(priv->serdes, PHY_MODE_ETHERNET, prev) &&
	    !phy_power_on(priv->serdes))
		priv->serdes_powered = true;
	return ret;
}

static void nnp_mac_config(struct phylink_config *config, unsigned int mode,
			    const struct phylink_link_state *state)
{
}

static int nnp_mac_finish(struct phylink_config *config, unsigned int mode,
			   phy_interface_t interface)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);
	int ret;

	if (interface != PHY_INTERFACE_MODE_10GBASER &&
	    interface != PHY_INTERFACE_MODE_2500BASEX &&
	    interface != PHY_INTERFACE_MODE_1000BASEX &&
	    interface != PHY_INTERFACE_MODE_SGMII)
		return -EOPNOTSUPP;

	if (nnp_is_xmac1_10gbaser(priv, interface)) {
		ret = nnp_xpcs_10gbaser_setup(priv);
		if (!ret)
			ret = nnp_xmac_post_uni_rearm(priv);
		return ret;
	}

	if (priv->is_zx279132 && priv->primary_xmac_idx == 1U &&
	    phylink_autoneg_inband(mode)) {
		if (interface == PHY_INTERFACE_MODE_2500BASEX) {
			ret = nnp_xpcs_2500basex_quirk(priv);
			if (!ret)
				ret = nnp_xpcs_set_bypass(priv, true);
			if (!ret)
				ret = nnp_xmac_post_uni_rearm(priv);
			return ret;
		}
		if (interface == PHY_INTERFACE_MODE_1000BASEX) {
			ret = nnp_xpcs_1000basex_quirk(priv, false);
			if (!ret)
				ret = nnp_xpcs_set_bypass(priv, true);
			if (!ret)
				ret = nnp_xmac_post_uni_rearm(priv);
			return ret;
		}
	}

	return nnp_xpcs_set_bypass(priv, true);
}

static void nnp_mac_link_down(struct phylink_config *config, unsigned int mode,
			       phy_interface_t interface)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);

	mutex_lock(&priv->xmac_lock);
	WRITE_ONCE(priv->primary_link_up, false);
	nnp_zx279132_sync_xmac1_up_mux(priv);
	if (!nnp_is_xmac1_10gbaser(priv, interface)) {
		nnp_xmac_set_enabled(priv, false);
		writel(0U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
	}
	mutex_unlock(&priv->xmac_lock);

	nnp_flow_offload_flush_port(priv, priv->primary_hw_port ?
				     priv->primary_hw_port :
				     NNP_DEFAULT_PRIMARY_HW_PORT);
}

static bool nnp_phy_needs_sgmii_an(unsigned int mode, struct phy_device *phy)
{
	if (phylink_autoneg_inband(mode))
		return true;
	if (!phy || !phy->drv)
		return true;
	if (phy->drv->config_inband)
		return false; /* GPY211C, RTL8221B/8226B */
	if ((phy->phy_id & 0xfffffff0U) == 0x4f51ea10U)
		return false; /* Motorcomm YT8821 */
	return true;
}

static void nnp_mac_link_up(struct phylink_config *config,
			     struct phy_device *phy, unsigned int mode,
			     phy_interface_t interface, int speed, int duplex,
			     bool tx_pause, bool rx_pause)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);
	u32 gate, val, speed_code;
	bool sgmii_an = false;
	int ret;

	mutex_lock(&priv->xmac_lock);
	if (!priv->hw_ready)
		goto out_unlock;

	if (interface == PHY_INTERFACE_MODE_SGMII) {
		speed_code = (speed == SPEED_10) ? 7U :
			     (speed == SPEED_100) ? 4U :
			     (speed == SPEED_1000) ? 3U : U32_MAX;
		if (speed_code == U32_MAX)
			goto out_unlock;
		sgmii_an = nnp_phy_needs_sgmii_an(mode, phy);
	} else if (interface == PHY_INTERFACE_MODE_1000BASEX) {
		if (speed != SPEED_1000)
			goto out_unlock;
		speed_code = 3U;
	} else if (interface == PHY_INTERFACE_MODE_2500BASEX) {
		if (speed != SPEED_2500)
			goto out_unlock;
		speed_code = 6U;
	} else if (nnp_is_xmac1_10gbaser(priv, interface)) {
		if (speed != SPEED_10000)
			goto out_unlock;
		/* XMAC1 was pre-initialized in nnp_mac_prepare() before MMD3 3.1 poll. */
		nnp_xmac_set_pause(priv, tx_pause, rx_pause);
		WRITE_ONCE(priv->primary_link_up, true);
		nnp_zx279132_sync_xmac1_up_mux(priv);
		goto out_unlock;
	} else if (interface == PHY_INTERFACE_MODE_10GBASER) {
		if (speed != SPEED_10000)
			goto out_unlock;
		speed_code = 0U;
	} else {
		goto out_unlock;
	}

	nnp_xmac_set_enabled(priv, false);
	gate = nnp_nppt_gate_get(priv, NNP_NPPT_GATE_SOPC);
	writel(0U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
	nnp_xmac_reset_pulse(priv);

	if (interface == PHY_INTERFACE_MODE_SGMII) {
		ret = nnp_xpcs_sgmii_quirk(priv);
		if (!ret)
			ret = nnp_xpcs_set_bypass(priv, true);
		if (!ret)
			ret = nnp_xpcs_apply_sgmii_vend2(priv, speed, duplex,
							  sgmii_an);
	} else if (interface == PHY_INTERFACE_MODE_1000BASEX) {
		ret = nnp_xpcs_1000basex_quirk(priv,
						phylink_autoneg_inband(mode));
		if (!ret)
			ret = nnp_xpcs_set_bypass(priv, true);
	} else if (interface == PHY_INTERFACE_MODE_10GBASER) {
		ret = nnp_xpcs_wait_reset(priv);
		if (!ret)
			ret = nnp_xpcs_10gbaser_quirk(priv);
		if (!ret)
			ret = nnp_xpcs_set_bypass(priv, true);
	} else {
		ret = nnp_xpcs_2500basex_quirk(priv);
		if (!ret)
			ret = nnp_xpcs_set_bypass(priv, true);
	}
	if (ret) {
		dev_err(priv->dev, "XMAC%u XPCS %s setup failed: %d\n",
			priv->primary_xmac_idx, phy_modes(interface), ret);
		goto out_gate;
	}

	nnp_xmac_program_regs(priv, speed_code, duplex);
	ret = nnp_xmac_post_uni_rearm(priv);
	if (ret)
		goto out_gate;

	val = readl(priv->nppt_base + NNP_SOPC_DUPLEX_REG);
	if (interface == PHY_INTERFACE_MODE_SGMII && duplex == DUPLEX_HALF)
		val |= nnp_xmac_sopc_duplex_bit(priv);
	else
		val &= ~nnp_xmac_sopc_duplex_bit(priv);
	writel(val, priv->nppt_base + NNP_SOPC_DUPLEX_REG);

	(void)readl_poll_timeout(
		priv->nppt_base + nnp_xmac_sopc_ready_reg(priv),
		val, val & BIT(0), 100, 10000);
	usleep_range(4295, 4395);
	writel(1U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
	nnp_xmac_set_enabled(priv, true);

	if (interface == PHY_INTERFACE_MODE_SGMII) {
		ret = nnp_xpcs_apply_sgmii_vend2(priv, speed, duplex, sgmii_an);
		if (ret) {
			nnp_xmac_set_enabled(priv, false);
			writel(0U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
			goto out_gate;
		}
	}

	nnp_xmac_set_pause(priv, tx_pause, rx_pause);
	WRITE_ONCE(priv->primary_link_up, true);
	nnp_zx279132_sync_xmac1_up_mux(priv);

out_gate:
	nnp_nppt_gate_put(priv, gate);
out_unlock:
	mutex_unlock(&priv->xmac_lock);
}

static void nnp_mac_disable_tx_lpi(struct phylink_config *config)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);

	mutex_lock(&priv->xmac_lock);
	writel(readl(xmac + NNP_XMAC_EEE_CTRL) & ~NNP_XMAC_EEE_ENABLE_MASK,
	       xmac + NNP_XMAC_EEE_CTRL);
	writel(readl(xmac + NNP_XMAC_EEE_TIMER) & ~NNP_XMAC_EEE_TIMER_ENABLE,
	       xmac + NNP_XMAC_EEE_TIMER);
	mutex_unlock(&priv->xmac_lock);
}

static int nnp_mac_enable_tx_lpi(struct phylink_config *config, u32 timer,
				  bool tx_clk_stop)
{
	struct nnp_priv *priv =
		container_of(config, struct nnp_priv, phylink_config);
	void __iomem *xmac = priv->nppt_base + nnp_xmac_base_off(priv);

	if (timer > FIELD_MAX(NNP_XMAC_EEE_TIMER_MASK))
		return -EINVAL;
	mutex_lock(&priv->xmac_lock);
	writel(readl(xmac + NNP_XMAC_EEE_CTRL) | NNP_XMAC_EEE_ENABLE_MASK,
	       xmac + NNP_XMAC_EEE_CTRL);
	writel(FIELD_PREP(NNP_XMAC_EEE_TIMER_MASK, timer) |
	       NNP_XMAC_EEE_TIMER_ENABLE,
	       xmac + NNP_XMAC_EEE_TIMER);
	mutex_unlock(&priv->xmac_lock);
	return 0;
}

static const struct phylink_mac_ops nnp_phylink_ops = {
	.mac_select_pcs = nnp_mac_select_pcs,
	.mac_prepare = nnp_mac_prepare,
	.mac_config = nnp_mac_config,
	.mac_finish = nnp_mac_finish,
	.mac_link_down = nnp_mac_link_down,
	.mac_link_up = nnp_mac_link_up,
	.mac_disable_tx_lpi = nnp_mac_disable_tx_lpi,
	.mac_enable_tx_lpi = nnp_mac_enable_tx_lpi,
};

int nnp_xmac_probe_init(struct nnp_priv *priv, struct net_device *ndev)
{
	struct device *dev = priv->dev;
	struct device_node *pcs_np;
	int ret;

	priv->serdes_interface = PHY_INTERFACE_MODE_NA;
	pcs_np = of_parse_phandle(dev->of_node, "pcs-handle", 0);
	if (!pcs_np)
		return 0; /* Board without XPCS primary port: fallback mode */

	priv->serdes = devm_phy_optional_get(dev, "serdes");
	if (IS_ERR(priv->serdes)) {
		of_node_put(pcs_np);
		return dev_err_probe(dev, PTR_ERR(priv->serdes),
				     "failed to get Uni-SerDes PHY\n");
	}

	priv->xpcs_mdiodev = fwnode_mdio_find_device(of_fwnode_handle(pcs_np));
	if (!priv->xpcs_mdiodev) {
		of_node_put(pcs_np);
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "XPCS MDIO device unavailable\n");
	}

	priv->xpcs = xpcs_create_fwnode(of_fwnode_handle(pcs_np));
	of_node_put(pcs_np);
	if (IS_ERR(priv->xpcs)) {
		ret = PTR_ERR(priv->xpcs);
		priv->xpcs = NULL;
		mdio_device_put(priv->xpcs_mdiodev);
		priv->xpcs_mdiodev = NULL;
		return dev_err_probe(dev, ret, "failed to create XPCS\n");
	}

	ret = device_get_phy_mode(dev);
	priv->host_interface = (ret < 0) ? PHY_INTERFACE_MODE_2500BASEX :
					   (phy_interface_t)ret;

	priv->sfp_optional = of_property_read_bool(dev->of_node,
						   "zte,sfp-optional");

	if (priv->serdes) {
		ret = phy_init(priv->serdes);
		if (ret) {
			dev_err(dev, "Uni-SerDes phy_init failed: %d\n", ret);
			goto err_xpcs;
		}
		ret = phy_set_mode_ext(priv->serdes, PHY_MODE_ETHERNET,
				       priv->host_interface);
		if (!ret)
			ret = phy_power_on(priv->serdes);
		if (ret) {
			if (!priv->sfp_optional || ret != -ETIMEDOUT) {
				dev_err(dev,
					"Uni-SerDes mode/power_on failed: %d\n",
					ret);
				phy_exit(priv->serdes);
				goto err_xpcs;
			}
			dev_warn(dev,
				 "optional SFP SerDes power-on failed (%d); XMAC%u link remains down\n",
				 ret, priv->primary_xmac_idx);
			priv->serdes_powered = false;
		} else {
			priv->serdes_powered = true;
			priv->serdes_interface = priv->host_interface;
		}
	}

	priv->phylink_config.dev = &ndev->dev;
	priv->phylink_config.type = PHYLINK_NETDEV;
	priv->phylink_config.mac_capabilities =
		MAC_2500FD | MAC_1000FD | MAC_100 | MAC_10;
	if (priv->host_interface == PHY_INTERFACE_MODE_10GBASER) {
		priv->phylink_config.mac_capabilities |= MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_10GBASER,
			  priv->phylink_config.supported_interfaces);
	}
	__set_bit(PHY_INTERFACE_MODE_2500BASEX,
		  priv->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_1000BASEX,
		  priv->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII,
		  priv->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_2500BASEX,
		  priv->phylink_config.lpi_interfaces);
	__set_bit(PHY_INTERFACE_MODE_1000BASEX,
		  priv->phylink_config.lpi_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII,
		  priv->phylink_config.lpi_interfaces);
	priv->phylink_config.lpi_capabilities =
		MAC_2500FD | MAC_1000FD | MAC_100FD;
	priv->phylink_config.lpi_timer_default = 1000;
	xpcs_config_eee_mult_fact(priv->xpcs, 1);

	priv->phylink = phylink_create(&priv->phylink_config, dev_fwnode(dev),
				       priv->host_interface, &nnp_phylink_ops);
	if (IS_ERR(priv->phylink)) {
		ret = PTR_ERR(priv->phylink);
		dev_err(dev, "phylink_create failed: %d\n", ret);
		priv->phylink = NULL;
		goto err_serdes;
	}
	return 0;

err_serdes:
	if (priv->serdes) {
		if (priv->serdes_powered) {
			(void)phy_power_off(priv->serdes);
			priv->serdes_powered = false;
		}
		(void)phy_exit(priv->serdes);
	}
err_xpcs:
	xpcs_destroy(priv->xpcs);
	priv->xpcs = NULL;
	mdio_device_put(priv->xpcs_mdiodev);
	priv->xpcs_mdiodev = NULL;
	return ret;
}

int nnp_xmac_open(struct nnp_priv *priv, struct net_device *ndev)
{
	struct device_node *phy_np;
	struct phy_device *phydev;
	int ret;

	if (!priv->phylink) {
		netif_carrier_on(ndev);
		return 0;
	}

	if (priv->sfp_optional && !priv->serdes_powered && priv->serdes) {
		ret = phy_set_mode_ext(priv->serdes, PHY_MODE_ETHERNET,
				       priv->host_interface);
		if (!ret)
			ret = phy_power_on(priv->serdes);
		if (!ret) {
			priv->serdes_powered = true;
			priv->serdes_interface = priv->host_interface;
			priv->serdes_rearm_needed = false;
			usleep_range(2000, 2500);
		} else {
			dev_warn(priv->dev,
				 "SFP SerDes still unavailable (%d); XMAC%u link remains down\n",
				 ret, priv->primary_xmac_idx);
		}
	}

	if (!priv->xpcs_runtime_held && priv->xpcs_mdiodev &&
	    priv->xpcs_mdiodev->bus && priv->xpcs_mdiodev->bus->parent) {
		ret = pm_runtime_resume_and_get(priv->xpcs_mdiodev->bus->parent);
		if (ret < 0)
			return ret;
		priv->xpcs_runtime_held = true;
	}

	phy_np = of_parse_phandle(priv->dev->of_node, "phy-handle", 0);
	if (phy_np) {
		phydev = of_phy_find_device(phy_np);
		of_node_put(phy_np);
		if (phydev) {
			phy_interface_copy(
				phydev->host_interfaces,
				priv->phylink_config.supported_interfaces);
			phy_device_free(phydev);
		}
	}

	ret = phylink_of_phy_connect(priv->phylink, priv->dev->of_node, 0);
	if (ret) {
		if (priv->xpcs_runtime_held) {
			pm_runtime_put_sync(priv->xpcs_mdiodev->bus->parent);
			priv->xpcs_runtime_held = false;
		}
		return ret;
	}
	phylink_start(priv->phylink);
	return 0;
}

void nnp_xmac_stop(struct nnp_priv *priv)
{
	if (!priv->phylink)
		return;

	phylink_stop(priv->phylink);
	phylink_disconnect_phy(priv->phylink);
	nnp_xmac_set_enabled(priv, false);
	writel(0U, priv->nppt_base + nnp_xmac_sopc_send_reg(priv));
	(void)nnp_xpcs_set_bypass(priv, false);

	if (priv->xpcs_runtime_held && priv->xpcs_mdiodev &&
	    priv->xpcs_mdiodev->bus && priv->xpcs_mdiodev->bus->parent) {
		pm_runtime_put_sync(priv->xpcs_mdiodev->bus->parent);
		priv->xpcs_runtime_held = false;
	}
}

void nnp_xmac_remove_cleanup(struct nnp_priv *priv)
{
	if (priv->phylink) {
		phylink_destroy(priv->phylink);
		priv->phylink = NULL;
	}
	if (priv->serdes) {
		if (priv->serdes_powered) {
			(void)phy_power_off(priv->serdes);
			priv->serdes_powered = false;
		}
		(void)phy_exit(priv->serdes);
		priv->serdes = NULL;
	}
	if (priv->xpcs) {
		xpcs_destroy(priv->xpcs);
		priv->xpcs = NULL;
	}
	if (priv->xpcs_runtime_held && priv->xpcs_mdiodev &&
	    priv->xpcs_mdiodev->bus && priv->xpcs_mdiodev->bus->parent) {
		pm_runtime_put_sync(priv->xpcs_mdiodev->bus->parent);
		priv->xpcs_runtime_held = false;
	}
	if (priv->xpcs_mdiodev) {
		mdio_device_put(priv->xpcs_mdiodev);
		priv->xpcs_mdiodev = NULL;
	}
}
