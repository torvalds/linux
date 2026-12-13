// SPDX-License-Identifier: GPL-2.0-only
/* Copyright Altera Corporation (C) 2014. All rights reserved.
 *
 * Adopted from dwmac-sti.c
 */

#include <linux/mfd/altera-sysmgr.h>
#include <linux/clocksource_ids.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/regmap.h>
#include <linux/mdio/mdio-regmap.h>
#include <linux/pcs-lynx.h>
#include <linux/reset.h>
#include <linux/stmmac.h>

#include "dwxgmac2.h"
#include "stmmac.h"
#include "stmmac_platform.h"
#include "stmmac_ptp.h"

#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII 0x0
#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RGMII 0x1
#define SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RMII 0x2
#define SYSMGR_EMACGRP_CTRL_PHYSEL_WIDTH 2
#define SYSMGR_EMACGRP_CTRL_PHYSEL_MASK 0x00000003
#define SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK 0x00000010
#define SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK 0x00000100
#define SYSMGR_GEN10_EMAC_GLOBAL_REG	0x00000040
#define SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL	0x00000001
#define SYSMGR_AGILEX5_TSN_PPSTRIG_SEL BIT(4)

#define SYSMGR_FPGAGRP_MODULE_REG  0x00000028
#define SYSMGR_FPGAGRP_MODULE_EMAC 0x00000004
#define SYSMGR_FPGAINTF_EMAC_REG	0x00000070
#define SYSMGR_FPGAINTF_EMAC_BIT	0x1

#define EMAC_SPLITTER_CTRL_REG			0x0
#define EMAC_SPLITTER_CTRL_SPEED_MASK		0x3
#define EMAC_SPLITTER_CTRL_SPEED_10		0x2
#define EMAC_SPLITTER_CTRL_SPEED_100		0x3
#define EMAC_SPLITTER_CTRL_SPEED_1000		0x0

#define SGMII_ADAPTER_CTRL_REG		0x00
#define SGMII_ADAPTER_ENABLE		0x0000
#define SGMII_ADAPTER_DISABLE		0x0001

#define SMTG_MDIO_ADDR		0x15
#define SMTG_TSC_WORD0		0xC
#define SMTG_TSC_WORD1		0xD
#define SMTG_TSC_WORD2		0xE
#define SMTG_TSC_WORD3		0xF
#define SMTG_TSC_SHIFT		16

struct socfpga_dwmac;
struct socfpga_dwmac_ops {
	int (*set_phy_mode)(struct socfpga_dwmac *dwmac_priv,
			    struct device *dev);
	void (*setup_plat_dat)(struct socfpga_dwmac *dwmac_priv);
};

struct socfpga_dwmac {
	u32	reg_offset;
	u32	reg_shift;
	struct plat_stmmacenet_data *plat_dat;
	struct regmap *sys_mgr_base_addr;
	struct reset_control *stmmac_rst;
	struct reset_control *stmmac_ocp_rst;
	void __iomem *splitter_base;
	void __iomem *tse_pcs_base;
	void __iomem *sgmii_adapter_base;
	bool f2h_ptp_ref_clk;
	bool f2h_ptp_aux_trig;
	phy_interface_t mac_interface;
	const struct socfpga_dwmac_ops *ops;
};

static phy_interface_t socfpga_get_mac_interface(struct socfpga_dwmac *dwmac)
{
	return dwmac->mac_interface;
}

static void socfpga_sgmii_config(struct socfpga_dwmac *dwmac, bool enable)
{
	u16 val = enable ? SGMII_ADAPTER_ENABLE : SGMII_ADAPTER_DISABLE;

	writew(val, dwmac->sgmii_adapter_base + SGMII_ADAPTER_CTRL_REG);
}

static void socfpga_dwmac_fix_mac_speed(void *bsp_priv,
					phy_interface_t interface, int speed,
					unsigned int mode)
{
	struct socfpga_dwmac *dwmac = (struct socfpga_dwmac *)bsp_priv;
	void __iomem *sgmii_adapter_base = dwmac->sgmii_adapter_base;
	phy_interface_t phymode = socfpga_get_mac_interface(dwmac);
	void __iomem *splitter_base = dwmac->splitter_base;
	u32 val;

	if (sgmii_adapter_base)
		socfpga_sgmii_config(dwmac, false);

	if (splitter_base) {
		val = readl(splitter_base + EMAC_SPLITTER_CTRL_REG);
		val &= ~EMAC_SPLITTER_CTRL_SPEED_MASK;

		switch (speed) {
		case 1000:
			val |= EMAC_SPLITTER_CTRL_SPEED_1000;
			break;
		case 100:
			val |= EMAC_SPLITTER_CTRL_SPEED_100;
			break;
		case 10:
			val |= EMAC_SPLITTER_CTRL_SPEED_10;
			break;
		default:
			return;
		}
		writel(val, splitter_base + EMAC_SPLITTER_CTRL_REG);
	}

	if ((phymode == PHY_INTERFACE_MODE_SGMII ||
	     phymode == PHY_INTERFACE_MODE_1000BASEX) && sgmii_adapter_base)
		socfpga_sgmii_config(dwmac, true);
}

static int socfpga_dwmac_parse_data(struct socfpga_dwmac *dwmac, struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct regmap *sys_mgr_base_addr;
	u32 reg_offset, reg_shift;
	int ret, index;
	struct device_node *np_splitter = NULL;
	struct device_node *np_sgmii_adapter = NULL;
	struct resource res_splitter;
	struct resource res_tse_pcs;
	struct resource res_sgmii_adapter;

	sys_mgr_base_addr =
		altr_sysmgr_regmap_lookup_by_phandle(np, "altr,sysmgr-syscon");
	if (IS_ERR(sys_mgr_base_addr)) {
		dev_info(dev, "No sysmgr-syscon node found\n");
		return PTR_ERR(sys_mgr_base_addr);
	}

	ret = of_property_read_u32_index(np, "altr,sysmgr-syscon", 1, &reg_offset);
	if (ret) {
		dev_info(dev, "Could not read reg_offset from sysmgr-syscon!\n");
		return -EINVAL;
	}

	ret = of_property_read_u32_index(np, "altr,sysmgr-syscon", 2, &reg_shift);
	if (ret) {
		dev_info(dev, "Could not read reg_shift from sysmgr-syscon!\n");
		return -EINVAL;
	}

	dwmac->f2h_ptp_ref_clk = of_property_read_bool(np, "altr,f2h_ptp_ref_clk");
	dwmac->f2h_ptp_aux_trig =
		of_property_read_bool(np, "altr,f2h-ptp-aux-trig");

	np_splitter = of_parse_phandle(np, "altr,emac-splitter", 0);
	if (np_splitter) {
		ret = of_address_to_resource(np_splitter, 0, &res_splitter);
		of_node_put(np_splitter);
		if (ret) {
			dev_info(dev, "Missing emac splitter address\n");
			return -EINVAL;
		}

		dwmac->splitter_base = devm_ioremap_resource(dev, &res_splitter);
		if (IS_ERR(dwmac->splitter_base)) {
			dev_info(dev, "Failed to mapping emac splitter\n");
			return PTR_ERR(dwmac->splitter_base);
		}
	}

	np_sgmii_adapter = of_parse_phandle(np,
					    "altr,gmii-to-sgmii-converter", 0);
	if (np_sgmii_adapter) {
		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "hps_emac_interface_splitter_avalon_slave");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_splitter)) {
				dev_err(dev,
					"%s: ERROR: missing emac splitter address\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->splitter_base =
			    devm_ioremap_resource(dev, &res_splitter);

			if (IS_ERR(dwmac->splitter_base)) {
				ret = PTR_ERR(dwmac->splitter_base);
				goto err_node_put;
			}
		}

		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "gmii_to_sgmii_adapter_avalon_slave");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_sgmii_adapter)) {
				dev_err(dev,
					"%s: ERROR: failed mapping adapter\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->sgmii_adapter_base =
			    devm_ioremap_resource(dev, &res_sgmii_adapter);

			if (IS_ERR(dwmac->sgmii_adapter_base)) {
				ret = PTR_ERR(dwmac->sgmii_adapter_base);
				goto err_node_put;
			}
		}

		index = of_property_match_string(np_sgmii_adapter, "reg-names",
						 "eth_tse_control_port");

		if (index >= 0) {
			if (of_address_to_resource(np_sgmii_adapter, index,
						   &res_tse_pcs)) {
				dev_err(dev,
					"%s: ERROR: failed mapping tse control port\n",
					__func__);
				ret = -EINVAL;
				goto err_node_put;
			}

			dwmac->tse_pcs_base =
			    devm_ioremap_resource(dev, &res_tse_pcs);

			if (IS_ERR(dwmac->tse_pcs_base)) {
				ret = PTR_ERR(dwmac->tse_pcs_base);
				goto err_node_put;
			}
		}
	}
	dwmac->reg_offset = reg_offset;
	dwmac->reg_shift = reg_shift;
	dwmac->sys_mgr_base_addr = sys_mgr_base_addr;
	of_node_put(np_sgmii_adapter);

	return 0;

err_node_put:
	of_node_put(np_sgmii_adapter);
	return ret;
}

static int socfpga_set_phy_mode_common(int phymode, u32 *val)
{
	switch (phymode) {
	case PHY_INTERFACE_MODE_RGMII:
	case PHY_INTERFACE_MODE_RGMII_ID:
	case PHY_INTERFACE_MODE_RGMII_RXID:
	case PHY_INTERFACE_MODE_RGMII_TXID:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RGMII;
		break;
	case PHY_INTERFACE_MODE_MII:
	case PHY_INTERFACE_MODE_GMII:
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_1000BASEX:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;
		break;
	case PHY_INTERFACE_MODE_RMII:
		*val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_RMII;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static void get_smtgtime(struct mii_bus *mii, int smtg_addr, u64 *smtg_time)
{
	u64 ns;

	ns = mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD3);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD2);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD1);
	ns <<= SMTG_TSC_SHIFT;
	ns |= mdiobus_read(mii, smtg_addr, SMTG_TSC_WORD0);

	*smtg_time = ns;
}

static int smtg_crosststamp(ktime_t *device, struct system_counterval_t *system,
			    void *ctx)
{
	struct stmmac_priv *priv = (struct stmmac_priv *)ctx;
	u32 num_snapshot, gpio_value, acr_value;
	void __iomem *ptpaddr = priv->ptpaddr;
	void __iomem *ioaddr = priv->hw->pcsr;
	unsigned long flags;
	u64 smtg_time = 0;
	u64 ptp_time = 0;
	int i, ret;
	u32 v;

	mutex_lock(&priv->aux_ts_lock);
	/* Both internal crosstimestamping and external triggered event
	 * timestamping cannot be run concurrently: the PTP_ACR mask
	 * programming below would disarm an external channel.
	 */
	if (priv->plat->flags & STMMAC_FLAG_EXT_SNAPSHOT_EN) {
		mutex_unlock(&priv->aux_ts_lock);
		return -EBUSY;
	}
	/* Enable Internal snapshot trigger */
	acr_value = readl(ptpaddr + PTP_ACR);
	acr_value &= ~PTP_ACR_MASK;
	switch (priv->plat->int_snapshot_num) {
	case AUX_SNAPSHOT0:
		acr_value |= PTP_ACR_ATSEN0;
		break;
	case AUX_SNAPSHOT1:
		acr_value |= PTP_ACR_ATSEN1;
		break;
	case AUX_SNAPSHOT2:
		acr_value |= PTP_ACR_ATSEN2;
		break;
	case AUX_SNAPSHOT3:
		acr_value |= PTP_ACR_ATSEN3;
		break;
	default:
		mutex_unlock(&priv->aux_ts_lock);
		return -EINVAL;
	}
	writel(acr_value, ptpaddr + PTP_ACR);

	/* Clear FIFO */
	acr_value = readl(ptpaddr + PTP_ACR);
	acr_value |= PTP_ACR_ATSFC;
	writel(acr_value, ptpaddr + PTP_ACR);

	/* Wait for the FIFO clear, so the poll only sees snapshots from
	 * this trigger.
	 */
	ret = readl_poll_timeout(ptpaddr + PTP_ACR, acr_value,
				 !(acr_value & PTP_ACR_ATSFC), 10, 10000);
	if (ret) {
		netdev_err(priv->dev, "%s: Failed to clear snapshot FIFO\n",
			   __func__);
		goto disarm;
	}

	/* Trigger Internal snapshot signal. Create a rising edge by just toggle
	 * the GPO0 to low and back to high.
	 */
	gpio_value = readl(ioaddr + XGMAC_GPIO_STATUS);
	gpio_value &= ~XGMAC_GPIO_GPO0;
	writel(gpio_value, ioaddr + XGMAC_GPIO_STATUS);
	gpio_value |= XGMAC_GPIO_GPO0;
	writel(gpio_value, ioaddr + XGMAC_GPIO_STATUS);

	/* Poll ATSNS instead of the transient TSIS: the ATSNS count is
	 * the FIFO level and is not cleared by reading the register.
	 */
	ret = readl_poll_timeout(ioaddr + XGMAC_TIMESTAMP_STATUS, v,
				 FIELD_GET(XGMAC_TIMESTAMP_ATSNS_MASK, v),
				 100, 10000);
	if (ret) {
		netdev_err(priv->dev, "%s: Wait for time sync operation timeout\n",
			   __func__);
		goto disarm;
	}

	*system = (struct system_counterval_t) {
		.cycles = 0,
		.cs_id = CSID_ARM_ARCH_COUNTER,
		.use_nsecs = false,
	};

	num_snapshot = FIELD_GET(XGMAC_TIMESTAMP_ATSNS_MASK, v);

	/* Repeat until the timestamps are from the FIFO last segment */
	for (i = 0; i < num_snapshot; i++) {
		read_lock_irqsave(&priv->ptp_lock, flags);
		stmmac_get_ptptime(priv, ptpaddr, &ptp_time);
		*device = ns_to_ktime(ptp_time);
		read_unlock_irqrestore(&priv->ptp_lock, flags);
	}

disarm:
	/* Disarm the internal snapshot trigger, so the PTP_ACR mask does
	 * not stay armed behind the software state.
	 */
	acr_value = readl(ptpaddr + PTP_ACR);
	acr_value &= ~PTP_ACR_MASK;
	writel(acr_value, ptpaddr + PTP_ACR);

	if (!ret) {
		get_smtgtime(priv->mii, SMTG_MDIO_ADDR, &smtg_time);
		system->cycles = smtg_time;
	}

	mutex_unlock(&priv->aux_ts_lock);

	return ret;
}

static int socfpga_gen5_set_phy_mode(struct socfpga_dwmac *dwmac,
				     struct device *dev)
{
	struct regmap *sys_mgr_base_addr = dwmac->sys_mgr_base_addr;
	phy_interface_t phymode = socfpga_get_mac_interface(dwmac);
	u32 reg_offset = dwmac->reg_offset;
	u32 reg_shift = dwmac->reg_shift;
	u32 ctrl, val, module;

	if (socfpga_set_phy_mode_common(phymode, &val)) {
		dev_err(dev, "bad phy mode %d\n", phymode);
		return -EINVAL;
	}

	/* Overwrite val to GMII if splitter core is enabled. The splitter
	 * converts the GMII interface of the EMAC core to the mode given by
	 * phy-mode.
	 */
	if (dwmac->splitter_base)
		val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;

	/* Assert reset to the enet controller before changing the phy mode */
	reset_control_assert(dwmac->stmmac_ocp_rst);
	reset_control_assert(dwmac->stmmac_rst);

	regmap_read(sys_mgr_base_addr, reg_offset, &ctrl);
	ctrl &= ~(SYSMGR_EMACGRP_CTRL_PHYSEL_MASK << reg_shift);
	ctrl |= val << reg_shift;

	if (dwmac->f2h_ptp_ref_clk ||
	    phymode == PHY_INTERFACE_MODE_MII ||
	    phymode == PHY_INTERFACE_MODE_GMII ||
	    phymode == PHY_INTERFACE_MODE_SGMII) {
		regmap_read(sys_mgr_base_addr, SYSMGR_FPGAGRP_MODULE_REG,
			    &module);
		module |= (SYSMGR_FPGAGRP_MODULE_EMAC << (reg_shift / 2));
		regmap_write(sys_mgr_base_addr, SYSMGR_FPGAGRP_MODULE_REG,
			     module);
	}

	if (dwmac->f2h_ptp_ref_clk)
		ctrl |= SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK << (reg_shift / 2);
	else
		ctrl &= ~(SYSMGR_EMACGRP_CTRL_PTP_REF_CLK_MASK <<
			  (reg_shift / 2));

	regmap_write(sys_mgr_base_addr, reg_offset, ctrl);

	/* Deassert reset for the phy configuration to be sampled by
	 * the enet controller, and operation to start in requested mode
	 */
	reset_control_deassert(dwmac->stmmac_ocp_rst);
	reset_control_deassert(dwmac->stmmac_rst);
	if (phymode == PHY_INTERFACE_MODE_SGMII)
		socfpga_sgmii_config(dwmac, true);

	return 0;
}

static int socfpga_gen10_set_phy_mode(struct socfpga_dwmac *dwmac,
				      struct device *dev)
{
	struct regmap *sys_mgr_base_addr = dwmac->sys_mgr_base_addr;
	phy_interface_t phymode = socfpga_get_mac_interface(dwmac);
	u32 reg_offset = dwmac->reg_offset;
	u32 reg_shift = dwmac->reg_shift;
	u32 ctrl, val, module;
	bool fpga_intf;

	if (socfpga_set_phy_mode_common(phymode, &val))
		return -EINVAL;

	/* Overwrite val to GMII if splitter core is enabled. The splitter
	 * converts the GMII interface of the EMAC core to the mode given by
	 * phy-mode.
	 */
	if (dwmac->splitter_base)
		val = SYSMGR_EMACGRP_CTRL_PHYSEL_ENUM_GMII_MII;

	/* Assert reset to the enet controller before changing the phy mode */
	reset_control_assert(dwmac->stmmac_ocp_rst);
	reset_control_assert(dwmac->stmmac_rst);

	if (dwmac->f2h_ptp_ref_clk &&
	    regmap_set_bits(sys_mgr_base_addr, SYSMGR_GEN10_EMAC_GLOBAL_REG,
			    SYSMGR_GEN10_EMAC_GLOBAL_PTP_CLK_SEL))
		dev_err(dev, "cannot select the FPGA PTP reference clock\n");

	regmap_read(sys_mgr_base_addr, reg_offset, &ctrl);
	ctrl &= ~(SYSMGR_EMACGRP_CTRL_PHYSEL_MASK);
	ctrl |= val;

	if (phymode == PHY_INTERFACE_MODE_MII ||
	    phymode == PHY_INTERFACE_MODE_GMII ||
	    phymode == PHY_INTERFACE_MODE_SGMII) {
		ctrl |= SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK;
		fpga_intf = true;
	} else {
		ctrl &= ~SYSMGR_GEN10_EMACGRP_CTRL_PTP_REF_SEL_MASK;
		fpga_intf = dwmac->f2h_ptp_ref_clk;
	}

	if (fpga_intf) {
		regmap_read(sys_mgr_base_addr, SYSMGR_FPGAINTF_EMAC_REG,
			    &module);
		module |= (SYSMGR_FPGAINTF_EMAC_BIT << reg_shift);
		regmap_write(sys_mgr_base_addr, SYSMGR_FPGAINTF_EMAC_REG,
			     module);
	}

	regmap_write(sys_mgr_base_addr, reg_offset, ctrl);

	/* Deassert reset for the phy configuration to be sampled by
	 * the enet controller, and operation to start in requested mode
	 */
	reset_control_deassert(dwmac->stmmac_ocp_rst);
	reset_control_deassert(dwmac->stmmac_rst);
	if (phymode == PHY_INTERFACE_MODE_SGMII)
		socfpga_sgmii_config(dwmac, true);
	return 0;
}

static int socfpga_agilex5_set_phy_mode(struct socfpga_dwmac *dwmac,
					struct device *dev)
{
	/* Take the trigger of auxiliary snapshot 1 from the FPGA fabric, or
	 * from the HPS I/O pin multiplexer. This must be set before the EMAC
	 * leaves reset, which socfpga_gen10_set_phy_mode() does last.
	 */
	regmap_update_bits(dwmac->sys_mgr_base_addr, dwmac->reg_offset,
			   SYSMGR_AGILEX5_TSN_PPSTRIG_SEL,
			   dwmac->f2h_ptp_aux_trig ?
			   SYSMGR_AGILEX5_TSN_PPSTRIG_SEL : 0);

	return socfpga_gen10_set_phy_mode(dwmac, dev);
}

static int socfpga_dwmac_pcs_init(struct stmmac_priv *priv)
{
	struct socfpga_dwmac *dwmac = priv->plat->bsp_priv;
	struct regmap_config pcs_regmap_cfg = {
		.reg_bits = 16,
		.val_bits = 16,
		.reg_shift = REGMAP_UPSHIFT(1),
	};
	struct mdio_regmap_config mrc;
	struct regmap *pcs_regmap;
	struct phylink_pcs *pcs;
	struct mii_bus *pcs_bus;

	if (!dwmac->tse_pcs_base)
		return 0;

	pcs_regmap = devm_regmap_init_mmio(priv->device, dwmac->tse_pcs_base,
					   &pcs_regmap_cfg);
	if (IS_ERR(pcs_regmap))
		return PTR_ERR(pcs_regmap);

	memset(&mrc, 0, sizeof(mrc));
	mrc.regmap = pcs_regmap;
	mrc.parent = priv->device;
	mrc.valid_addr = 0x0;
	mrc.autoscan = false;

	/* Can't use ndev->name here because it will not have been initialised,
	 * and in any case, the user can rename network interfaces at runtime.
	 */
	snprintf(mrc.name, MII_BUS_ID_SIZE, "%s-pcs-mii",
		 dev_name(priv->device));
	pcs_bus = devm_mdio_regmap_register(priv->device, &mrc);
	if (IS_ERR(pcs_bus))
		return PTR_ERR(pcs_bus);

	pcs = lynx_pcs_create_mdiodev(pcs_bus, 0);
	if (IS_ERR(pcs))
		return PTR_ERR(pcs);

	priv->hw->phylink_pcs = pcs;
	return 0;
}

static void socfpga_dwmac_pcs_exit(struct stmmac_priv *priv)
{
	if (!priv->hw->phylink_pcs)
		return;

	lynx_pcs_destroy(priv->hw->phylink_pcs);
	priv->hw->phylink_pcs = NULL;
}

static struct phylink_pcs *socfpga_dwmac_select_pcs(struct stmmac_priv *priv,
						    phy_interface_t interface)
{
	return priv->hw->phylink_pcs;
}

static int socfpga_dwmac_init(struct device *dev, void *bsp_priv)
{
	struct socfpga_dwmac *dwmac = bsp_priv;

	return dwmac->ops->set_phy_mode(dwmac, dev);
}

static void socfpga_gen5_setup_plat_dat(struct socfpga_dwmac *dwmac)
{
	struct plat_stmmacenet_data *plat_dat = dwmac->plat_dat;

	plat_dat->core_type = DWMAC_CORE_GMAC;

	/* Rx watchdog timer in dwmac is buggy in this hw */
	plat_dat->riwt_off = true;
}

static void socfpga_agilex5_setup_plat_dat(struct socfpga_dwmac *dwmac)
{
	struct plat_stmmacenet_data *plat_dat = dwmac->plat_dat;

	plat_dat->core_type = DWMAC_CORE_XGMAC;

	/* Enable TSO */
	plat_dat->flags |= STMMAC_FLAG_TSO_EN;

	/* Disable split header */
	plat_dat->flags |= STMMAC_FLAG_SPH_DISABLE;

	/* Enable TBS */
	switch (plat_dat->tx_queues_to_use) {
	case 8:
		plat_dat->tx_queues_cfg[7].tbs_en = true;
		fallthrough;
	case 7:
		plat_dat->tx_queues_cfg[6].tbs_en = true;
		break;
	default:
		/* Tx Queues 0 - 5 doesn't support TBS on Agilex5 */
		break;
	}

	/* Hw supported cross-timestamp */
	plat_dat->int_snapshot_num = AUX_SNAPSHOT0;
	plat_dat->crosststamp = smtg_crosststamp;
}

static void socfpga_dwmac_setup_multi_irq(struct device *dev,
					  struct plat_stmmacenet_data *plat,
					  struct stmmac_resources *res)
{
	int i;

	for (i = 0; i < plat->rx_queues_to_use; i++) {
		if (res->rx_irq[i] <= 0) {
			dev_dbg(dev, "Missing RX queue %d interrupt\n", i);
			goto mac_irq_mode;
		}
	}

	for (i = 0; i < plat->tx_queues_to_use; i++) {
		if (res->tx_irq[i] <= 0) {
			dev_dbg(dev, "Missing TX queue %d interrupt\n", i);
			goto mac_irq_mode;
		}
	}

	plat->flags |= STMMAC_FLAG_MULTI_MSI_EN;
	dev_info(dev, "Multi-IRQ mode (per queue IRQs) selected\n");
	return;

mac_irq_mode:
	plat->flags &= ~STMMAC_FLAG_MULTI_MSI_EN;
	dev_dbg(dev, "MAC IRQ mode selected\n");
}

static int socfpga_dwmac_probe(struct platform_device *pdev)
{
	struct plat_stmmacenet_data *plat_dat;
	struct stmmac_resources stmmac_res;
	struct device		*dev = &pdev->dev;
	int			ret;
	struct socfpga_dwmac	*dwmac;
	const struct socfpga_dwmac_ops *ops;

	ops = device_get_match_data(&pdev->dev);
	if (!ops) {
		dev_err(&pdev->dev, "no of match data provided\n");
		return -EINVAL;
	}

	ret = stmmac_get_platform_resources(pdev, &stmmac_res);
	if (ret)
		return ret;

	plat_dat = devm_stmmac_probe_config_dt(pdev, stmmac_res.mac);
	if (IS_ERR(plat_dat))
		return PTR_ERR(plat_dat);

	dwmac = devm_kzalloc_obj(dev, *dwmac);
	if (!dwmac)
		return -ENOMEM;

	dwmac->stmmac_ocp_rst = devm_reset_control_get_optional(dev, "stmmaceth-ocp");
	if (IS_ERR(dwmac->stmmac_ocp_rst)) {
		ret = PTR_ERR(dwmac->stmmac_ocp_rst);
		dev_err(dev, "error getting reset control of ocp %d\n", ret);
		return ret;
	}

	reset_control_deassert(dwmac->stmmac_ocp_rst);

	ret = socfpga_dwmac_parse_data(dwmac, dev);
	if (ret) {
		dev_err(dev, "Unable to parse OF data\n");
		return ret;
	}

	/* The socfpga driver needs to control the stmmac reset to set the phy
	 * mode. Create a copy of the core reset handle so it can be used by
	 * the driver later.
	 */
	dwmac->stmmac_rst = plat_dat->stmmac_rst;
	dwmac->ops = ops;
	dwmac->plat_dat = plat_dat;

	plat_dat->bsp_priv = dwmac;
	plat_dat->fix_mac_speed = socfpga_dwmac_fix_mac_speed;
	plat_dat->init = socfpga_dwmac_init;
	plat_dat->pcs_init = socfpga_dwmac_pcs_init;
	plat_dat->pcs_exit = socfpga_dwmac_pcs_exit;
	plat_dat->select_pcs = socfpga_dwmac_select_pcs;

	dwmac->mac_interface = plat_dat->phy_interface;

	ops->setup_plat_dat(dwmac);

	socfpga_dwmac_setup_multi_irq(dev, plat_dat, &stmmac_res);

	return devm_stmmac_pltfr_probe(pdev, plat_dat, &stmmac_res);
}

static const struct socfpga_dwmac_ops socfpga_gen5_ops = {
	.set_phy_mode = socfpga_gen5_set_phy_mode,
	.setup_plat_dat = socfpga_gen5_setup_plat_dat,
};

static const struct socfpga_dwmac_ops socfpga_gen10_ops = {
	.set_phy_mode = socfpga_gen10_set_phy_mode,
	.setup_plat_dat = socfpga_gen5_setup_plat_dat,
};

static const struct socfpga_dwmac_ops socfpga_agilex5_ops = {
	.set_phy_mode = socfpga_agilex5_set_phy_mode,
	.setup_plat_dat = socfpga_agilex5_setup_plat_dat,
};

static void socfpga_agilex5_tsn_gmac_setup_plat_dat(struct socfpga_dwmac *dwmac)
{
	struct plat_stmmacenet_data *plat_dat = dwmac->plat_dat;

	socfpga_agilex5_setup_plat_dat(dwmac);

	/* The FPGA GMII-to-RGMII converter is only in the RGMII path. It
	 * presents GMII to the MAC and adds both RGMII delays, so only
	 * phy-mode "rgmii-id" describes the board correctly.
	 */
	if (!phy_interface_mode_is_rgmii(plat_dat->phy_interface))
		return;

	dwmac->mac_interface = PHY_INTERFACE_MODE_GMII;
	plat_dat->has_internal_tx_delay = true;
	plat_dat->has_internal_rx_delay = true;
}

static const struct socfpga_dwmac_ops socfpga_agilex5_tsn_gmac_ops = {
	.set_phy_mode = socfpga_agilex5_set_phy_mode,
	.setup_plat_dat = socfpga_agilex5_tsn_gmac_setup_plat_dat,
};

static const struct of_device_id socfpga_dwmac_match[] = {
	{ .compatible = "altr,socfpga-stmmac", .data = &socfpga_gen5_ops },
	{ .compatible = "altr,socfpga-stmmac-a10-s10", .data = &socfpga_gen10_ops },
	{ .compatible = "altr,socfpga-stmmac-agilex5", .data = &socfpga_agilex5_ops },
	{ .compatible = "altr,socfpga-stmmac-agilex5-tsn", .data = &socfpga_agilex5_tsn_gmac_ops },
	{ }
};
MODULE_DEVICE_TABLE(of, socfpga_dwmac_match);

static struct platform_driver socfpga_dwmac_driver = {
	.probe  = socfpga_dwmac_probe,
	.driver = {
		.name           = "socfpga-dwmac",
		.pm		= &stmmac_pltfr_pm_ops,
		.of_match_table = socfpga_dwmac_match,
	},
};
module_platform_driver(socfpga_dwmac_driver);

MODULE_DESCRIPTION("Altera SOC DWMAC Specific Glue layer");
MODULE_LICENSE("GPL v2");
