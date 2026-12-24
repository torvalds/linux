// SPDX-License-Identifier: GPL-2.0
/*
 * StarFive JHB100 System-1 Clock Driver
 *
 * Copyright (C) 2024 StarFive Technology Co., Ltd.
 *
 * Author: Changhuang Liang <changhuang.liang@starfivetech.com>
 *
 */

#include <dt-bindings/clock/starfive,jhb100-crg.h>
#include <linux/init.h>
#include <linux/platform_device.h>

#include "clk-starfive-jh71x0.h"

/* external clocks */
#define JHB100_SYS1CLK_OSC			JH71X0_EXT_PARENT("osc")
#define JHB100_SYS1CLK_PLL0			JH71X0_EXT_PARENT("pll0")
#define JHB100_SYS1CLK_PLL1			JH71X0_EXT_PARENT("pll1")
#define JHB100_SYS1CLK_PLL2			JH71X0_EXT_PARENT("pll2")
#define JHB100_SYS1CLK_PLL4			JH71X0_EXT_PARENT("pll4")
#define JHB100_SYS1CLK_PLL5			JH71X0_EXT_PARENT("pll5")
#define JHB100_SYS1CLK_NPU_NCNOC_INIT		JH71X0_EXT_PARENT("npu_ncnoc_init")

static const struct jh71x0_crg_clk_data jhb100_sys1crg_clk_data[] = {
	/* root */
	JH71X0__DIV(JHB100_SYS1CLK_APB_MAIN_SYS1, "apb_main_sys1", 12,
		    JHB100_SYS1CLK_PLL1),
	/* sensor */
	JH71X0_GATE(JHB100_SYS1CLK_APB_SENSOR_ICG_BUF, "apb_sensor_icg_buf",
		    0, JH71X0_INT_PARENT(JHB100_SYS1CLK_APB_MAIN_SYS1)),
	/* hostss1 */
	JH71X0__DIV(JHB100_SYS1CLK_GPIO_ESPI1_EXT, "gpio_espi1_ext", 14,
		    JHB100_SYS1CLK_PLL2),
	JH71X0__DIV(JHB100_SYS1CLK_HOSTSS1_NCNOC_CFG, "hostss1_ncnoc_cfg", 12,
		    JHB100_SYS1CLK_PLL1),
	JH71X0_GATE(JHB100_SYS1CLK_HOSTSS1_PHY_SCAN_1000_ICG_BUF,
		    "hostss1_phy_scan_1000_icg_buf", 0,
		    JHB100_SYS1CLK_PLL1),
	/* npu */
	JH71X0__DIV(JHB100_SYS1CLK_NPU_NCNOC_CFG, "npu_ncnoc_cfg", 6,
		    JHB100_SYS1CLK_PLL1),
	JH71X0__DIV(JHB100_SYS1CLK_NPU_CORE_DIV, "npu_core_div", 10,
		    JHB100_SYS1CLK_PLL0),
	JH71X0_GATE(JHB100_SYS1CLK_DOM_NPU_CORE_CLK, "dom_npu_core_clk",
		    0, JH71X0_INT_PARENT(JHB100_SYS1CLK_NPU_CORE_DIV)),
	JH71X0_GATE(JHB100_SYS1CLK_DOM_NPU_BUS_CLK, "dom_npu_bus_clk",
		    0, JHB100_SYS1CLK_NPU_NCNOC_INIT),
	JH71X0_GATE(JHB100_SYS1CLK_DOM_NPU_INIT_CLK, "dom_npu_init_clk",
		    0, JH71X0_INT_PARENT(JHB100_SYS1CLK_NPU_NCNOC_CFG)),
	JH71X0_GATE(JHB100_SYS1CLK_DOM_NPU_OSC_CLK, "dom_npu_osc_clk", 0, JHB100_SYS1CLK_OSC),
	/* vout */
	JH71X0__DIV(JHB100_SYS1CLK_VOUT_NCNOC_TARG, "vout_ncnoc_targ", 12,
		    JHB100_SYS1CLK_PLL1),
	JH71X0__DIV(JHB100_SYS1CLK_VOUT_PIX0, "vout_pix0", 4,
		    JHB100_SYS1CLK_PLL4),
	JH71X0__DIV(JHB100_SYS1CLK_VOUT_PIX1, "vout_pix1", 4,
		    JHB100_SYS1CLK_PLL5),
	/* bmcperiph3 */
	JH71X0__DIV(JHB100_SYS1CLK_BMCPER3_NCNOC_TARG, "bmcper3_ncnoc_targ", 12,
		    JHB100_SYS1CLK_PLL1),
	JH71X0__DIV(JHB100_SYS1CLK_BMCPER3_CFG_125, "bmcper3_cfg_125", 10,
		    JHB100_SYS1CLK_PLL1),
};

static const struct jh71x0_crg_domain_info jhb100_sys1crg_info = {
	.clk_data	= jhb100_sys1crg_clk_data,
	.num_clk	= ARRAY_SIZE(jhb100_sys1crg_clk_data),
	.rst_name	= "jhb100-r-sys1",
};

static const struct of_device_id jhb100_sys1crg_match[] = {
	{
		.compatible = "starfive,jhb100-sys1crg",
		.data = &jhb100_sys1crg_info,
	},
	{ /* sentinel */ }
};

static struct platform_driver jhb100_sys1crg_driver = {
	.probe = jh71x0_crg_probe,
	.driver = {
		.name = "clk-starfive-jhb100-sys1",
		.of_match_table = jhb100_sys1crg_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(jhb100_sys1crg_driver);
