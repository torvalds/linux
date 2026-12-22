// SPDX-License-Identifier: GPL-2.0
/*
 * Synaptics DWMAC platform driver
 *
 * Copyright (C) 2026 Synaptics Incorporated
 * Author: Jisheng Zhang <jszhang@kernel.org>
 *
 */

#include <linux/bitfield.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>

#include "stmmac_platform.h"

/* PHY interface selector occupies bits [4:1], but bit 4 is unused. */
#define CTL_PHY_INTF_SEL	GENMASK(4, 1)
#define CTL_PHY_INTF_RGMII	FIELD_PREP(CTL_PHY_INTF_SEL, PHY_INTF_SEL_RGMII)
#define CTL_PHY_INTF_RMII	FIELD_PREP(CTL_PHY_INTF_SEL, PHY_INTF_SEL_RMII)

#define SYNA_RGMII0_CTRL	0xa18
#define SYNA_RGMII1_CTRL	0xa3c
#define SYNA_TW_PORT_CTRL	0xa04
#define SYNA_MDIO_MASTER_SEL	BIT(4)

struct syna_dwmac {
	struct plat_stmmacenet_data *plat;
	struct regmap *regmap;
	u32 rgmii_ctl;
	u32 mdio_sel;
	struct device *dev;
};

/* Only one MAC can provide the shared external MDIO bus. */
static unsigned long syna_mdio_claimed;

static void syna_dwmac_release_mdio(void *data)
{
	clear_bit(0, &syna_mdio_claimed);
}

static int syna_dwmac_claim_mdio(struct syna_dwmac *dwmac)
{
	if (!dwmac->plat->mdio_bus_data)
		return 0;

	if (test_and_set_bit(0, &syna_mdio_claimed))
		return dev_err_probe(dwmac->dev, -EINVAL,
				     "Shared MDIO bus already claimed\n");

	return devm_add_action_or_reset(dwmac->dev, syna_dwmac_release_mdio, NULL);
}

static int syna_dwmac_set_phy_intf_sel(void *bsp_priv, u8 phy_intf_sel)
{
	struct syna_dwmac *dwmac = bsp_priv;
	u32 phyif;

	switch (phy_intf_sel) {
	case PHY_INTF_SEL_RMII:
		phyif = CTL_PHY_INTF_RMII;
		break;
	case PHY_INTF_SEL_RGMII:
		phyif = CTL_PHY_INTF_RGMII;
		break;
	default:
		return -EINVAL;
	}

	return regmap_update_bits(dwmac->regmap, dwmac->rgmii_ctl, CTL_PHY_INTF_SEL, phyif);
}

static int syna_dwmac_init(struct device *dev, void *priv)
{
	struct syna_dwmac *dwmac = priv;

	/* Only the MAC providing the shared MDIO bus selects its master. */
	if (!dwmac->plat->mdio_bus_data)
		return 0;

	return regmap_update_bits(dwmac->regmap, SYNA_TW_PORT_CTRL,
				  SYNA_MDIO_MASTER_SEL, dwmac->mdio_sel);
}

static int syna_dwmac_probe(struct platform_device *pdev)
{
	struct stmmac_resources stmmac_res;
	struct plat_stmmacenet_data *plat;
	struct syna_dwmac *dwmac;
	int ret;

	ret = stmmac_get_platform_resources(pdev, &stmmac_res);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to get resources\n");

	plat = devm_stmmac_probe_config_dt(pdev, stmmac_res.mac);
	if (IS_ERR(plat))
		return dev_err_probe(&pdev->dev, PTR_ERR(plat),
				     "dt configuration failed\n");

	/* Require an explicit, enabled MDIO child; do not scan a legacy bus. */
	if (!of_device_is_available(plat->mdio_node)) {
		if (!plat->phy_node && !of_phy_is_fixed_link(pdev->dev.of_node))
			return dev_err_probe(&pdev->dev, -EINVAL,
					     "phy-handle or fixed-link required without an enabled MDIO node\n");

		devm_kfree(&pdev->dev, plat->mdio_bus_data);
		plat->mdio_bus_data = NULL;
	}

	dwmac = devm_kzalloc(&pdev->dev, sizeof(*dwmac), GFP_KERNEL);
	if (!dwmac)
		return -ENOMEM;

	dwmac->regmap = syscon_regmap_lookup_by_phandle_args(pdev->dev.of_node,
							     "syna,syscon", 1,
							     &dwmac->rgmii_ctl);
	if (IS_ERR(dwmac->regmap))
		return dev_err_probe(&pdev->dev, PTR_ERR(dwmac->regmap),
				     "Failed to get syscon regmap\n");

	/* Interface-control offsets identify the hardware MAC, unlike aliases. */
	switch (dwmac->rgmii_ctl) {
	case SYNA_RGMII0_CTRL:
		dwmac->mdio_sel = 0;
		break;
	case SYNA_RGMII1_CTRL:
		dwmac->mdio_sel = SYNA_MDIO_MASTER_SEL;
		break;
	default:
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "Unknown Ethernet interface register %#x\n",
				     dwmac->rgmii_ctl);
	}

	dwmac->dev = &pdev->dev;
	dwmac->plat = plat;
	plat->bsp_priv = dwmac;
	plat->init = syna_dwmac_init;
	plat->set_phy_intf_sel = syna_dwmac_set_phy_intf_sel;

	ret = syna_dwmac_claim_mdio(dwmac);
	if (ret)
		return ret;

	return devm_stmmac_pltfr_probe(pdev, plat, &stmmac_res);
}

static const struct of_device_id syna_dwmac_match[] = {
	{ .compatible = "syna,sl2610-dwmac" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, syna_dwmac_match);

static struct platform_driver syna_dwmac_driver = {
	.probe = syna_dwmac_probe,
	.driver = {
		.name = "syna-dwmac",
		.pm = &stmmac_pltfr_pm_ops,
		.of_match_table = syna_dwmac_match,
	},
};
module_platform_driver(syna_dwmac_driver);

MODULE_AUTHOR("Jisheng Zhang <jszhang@kernel.org>");
MODULE_DESCRIPTION("Synaptics DWMAC platform driver");
MODULE_LICENSE("GPL");
