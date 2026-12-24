// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/mfd/syscon.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset-controller.h>
#include <linux/spinlock.h>
#include <dt-bindings/clock/en7523-clk.h>
#include <dt-bindings/reset/airoha,an7583-reset.h>
#include <dt-bindings/reset/airoha,an7589-reset.h>
#include <dt-bindings/reset/airoha,en7523-reset.h>
#include <dt-bindings/reset/airoha,en7581-reset.h>
#include <dt-bindings/clock/econet,en751221-scu.h>
#include <dt-bindings/reset/econet,en751221-scu.h>
#include <dt-bindings/soc/airoha,scu-ssr.h>

#define RST_NR_PER_BANK			32

#define REG_PCI_CONTROL			0x88
#define   REG_PCI_CONTROL_PERSTOUT	BIT(29)
#define   REG_PCI_CONTROL_PERSTOUT1	BIT(26)
#define   REG_PCI_CONTROL_REFCLK_EN0	BIT(23)
#define   REG_PCI_CONTROL_REFCLK_EN1	BIT(22)
#define   REG_PCI_CONTROL_PERSTOUT2	BIT(16)
#define REG_GSW_CLK_DIV_SEL		0x1b4
#define REG_EMI_CLK_DIV_SEL		0x1b8
#define REG_BUS_CLK_DIV_SEL		0x1bc
#define REG_SPI_CLK_DIV_SEL		0x1c4
#define REG_SPI_CLK_FREQ_SEL		0x1c8
#define REG_NPU_CLK_DIV_SEL		0x1fc
#define REG_CRYPTO_CLKSRC		0x200
#define REG_RESET_CONTROL2		0x830
#define   REG_RESET2_CONTROL_PCIE2	BIT(27)
#define REG_RESET_CONTROL1		0x834
#define   REG_RESET_CONTROL_PCIEHB	BIT(29)
#define   REG_RESET_CONTROL_PCIE1	BIT(27)
#define   REG_RESET_CONTROL_PCIE2	BIT(26)
#define REG_HIR				0x064
#define   REG_HIR_MASK			GENMASK(31, 16)
/* EN7581 */
#define REG_NP_SCU_PCIC			0x88
#define REG_NP_SCU_SSR3			0x94
#define REG_SSUSB_HSGMII_SEL_MASK	BIT(29)
#define REG_SSUSB_HSGMII_SEL_HSGMII	FIELD_PREP_CONST(REG_SSUSB_HSGMII_SEL_MASK, 0x0)
#define REG_SSUSB_HSGMII_SEL_USB	FIELD_PREP_CONST(REG_SSUSB_HSGMII_SEL_MASK, 0x1)
#define REG_NP_SCU_SSTR			0x9c
#define REG_PCIE_XSI0_SEL_MASK		GENMASK(14, 13)
#define REG_PCIE_XSI0_SEL_PCIE		FIELD_PREP_CONST(REG_PCIE_XSI0_SEL_MASK, 0x0)
#define REG_PCIE_XSI0_SEL_XFI		FIELD_PREP_CONST(REG_PCIE_XSI0_SEL_MASK, 0x1)
#define REG_PCIE_XSI0_SEL_HSGMII	FIELD_PREP_CONST(REG_PCIE_XSI0_SEL_MASK, 0x2)
#define REG_PCIE_XSI1_SEL_MASK		GENMASK(12, 11)
#define REG_PCIE_XSI1_SEL_PCIE		FIELD_PREP_CONST(REG_PCIE_XSI1_SEL_MASK, 0x0)
#define REG_PCIE_XSI1_SEL_XFI		FIELD_PREP_CONST(REG_PCIE_XSI1_SEL_MASK, 0x1)
#define REG_PCIE_XSI1_SEL_HSGMII	FIELD_PREP_CONST(REG_PCIE_XSI1_SEL_MASK, 0x2)
#define REG_USB_PCIE_SEL_MASK		BIT(3)
#define REG_USB_PCIE_SEL_PCIE		FIELD_PREP_CONST(REG_USB_PCIE_SEL_MASK, 0x0)
#define REG_USB_PCIE_SEL_USB		FIELD_PREP_CONST(REG_USB_PCIE_SEL_MASK, 0x1)
#define REG_CRYPTO_CLKSRC2		0x20c
/* AN7589 */
#define REG_PM_UPS_CLKSRC		0x210
/* EN751221 */
#define EN751221_REG_SPI_DIV		0x0cc
#define EN751221_REG_SPI_DIV_MASK	GENMASK(31, 8)
#define EN751221_SPI_BASE		500000000
#define EN751221_SPI_BASE_EN7526C	400000000
#define EN751221_SPI_DIV_DEFAULT	40
#define EN751221_REG_BUS		0x284
#define EN751221_REG_BUS_MASK		GENMASK(21, 12)
#define EN751221_REG_SSR3		0x094
#define EN751221_REG_SSR3_GSW_MASK	GENMASK(9, 8)

#define REG_RST_CTRL2			0x830
#define REG_RST_CTRL1			0x834
#define   REG_PCIE_HB_RST		BIT(29)
#define REG_RST_CTRL3			0x838
#define EN751221_REG_RST_DMT		0x84
#define EN751221_REG_RST_USB		0xec

#define EN751221_MAX_CLKS		5

enum en_hir {
	HIR_UNKNOWN	= -1,
	HIR_TC3169	= 0,
	HIR_TC3182	= 1,
	HIR_RT65168	= 2,
	HIR_RT63165	= 3,
	HIR_RT63365	= 4,
	HIR_MT751020	= 5,
	HIR_MT7505	= 6,
	HIR_EN751221	= 7,
	HIR_EN7526C	= 8,
	HIR_EN751627	= 9,
	HIR_EN7580	= 10,
	HIR_EN7528	= 11,
	HIR_EN7523	= 12,
	HIR_EN7581	= 13,
	HIR_MAX		= 14,
};

#define EN_SERDES_PHY_NUM		4

struct en_clk_desc {
	int id;
	const char *name;
	u32 base_reg;
	u8 base_bits;
	u8 base_shift;
	union {
		const unsigned int *base_values;
		unsigned int base_value;
	};
	size_t n_base_values;

	u16 div_reg;
	u8 div_bits;
	u8 div_shift;
	const struct clk_div_table *div_table;
};

struct en_clk_gate {
	void __iomem *base;
	struct clk_hw hw;
};

struct en_clk {
	struct regmap *map;
	const struct en_clk_desc *desc;
	struct clk_hw hw;
};

struct en_rst_data {
	const u16 *bank_ofs;
	const u16 *idx_map;
	void __iomem *base;
	struct reset_controller_dev rcdev;
};

struct en_serdes_phy_instance {
	struct phy *phy;
	unsigned int serdes_port;
};

struct en_clk_priv {
	void __iomem *base;
	/* protect SCU register */
	spinlock_t lock;
	struct en_serdes_phy_instance *serdes_phys[EN_SERDES_PHY_NUM];
};

struct en_clk_soc_data {
	u32 num_clocks;
	u32 num_base_clocks;
	const struct en_clk_desc *base_clks;
	const struct clk_ops pcie_ops;
	int (*hw_init)(struct platform_device *pdev,
		       struct clk_hw_onecell_data *clk_data);
	void (*pci_unprepare)(struct device *dev, struct en_clk_gate *cg);
};

static const u32 gsw_base[] = { 400000000, 500000000 };
static const u32 emi_base[] = { 333000000, 400000000 };
static const u32 bus_base[] = { 500000000, 540000000 };
/* From documentation divisor 1 is n/a */
static const struct clk_div_table bus_div[] = {
	{ .val = 1, .div = 2 },
	{ .val = 2, .div = 3 },
	{ .val = 3, .div = 4 },
	{ .val = 4, .div = 5 },
	{ .val = 5, .div = 6 },
	{ .val = 6, .div = 7 },
	{ .val = 7, .div = 8 },
	{ /* sentinel */ }
};
static const u32 slic_base[] = { 100000000, 3125000 };
static const struct clk_div_table slic_div[] = {
	{ .val = 0, .div = 20 },
	{ .val = 1, .div = 2 },
	{ .val = 2, .div = 4 },
	{ .val = 3, .div = 6 },
	{ .val = 4, .div = 8 },
	{ .val = 5, .div = 10 },
	{ .val = 6, .div = 12 },
	{ .val = 7, .div = 14 },
	{ .val = 8, .div = 16 },
	{ .val = 9, .div = 18 },
	{ .val = 10, .div = 20 },
	{ .val = 11, .div = 22 },
	{ .val = 12, .div = 24 },
	{ .val = 13, .div = 26 },
	{ .val = 14, .div = 28 },
	{ .val = 15, .div = 30 },
	{ .val = 16, .div = 32 },
	{ .val = 17, .div = 34 },
	{ .val = 18, .div = 36 },
	{ .val = 19, .div = 38 },
	{ .val = 20, .div = 40 },
	{ .val = 21, .div = 42 },
	{ .val = 22, .div = 44 },
	{ .val = 23, .div = 46 },
	{ .val = 24, .div = 48 },
	{ .val = 25, .div = 50 },
	{ .val = 26, .div = 52 },
	{ .val = 27, .div = 54 },
	{ .val = 28, .div = 56 },
	{ .val = 29, .div = 58 },
	{ .val = 30, .div = 60 },
	{ .val = 31, .div = 62 },
	{ /* sentinel */ }
};
static const struct clk_div_table spi_div[] = {
	{ .val = 0, .div = 40 },
	{ .val = 1, .div = 2 },
	{ .val = 2, .div = 4 },
	{ .val = 3, .div = 6 },
	{ .val = 4, .div = 8 },
	{ .val = 5, .div = 10 },
	{ .val = 6, .div = 12 },
	{ .val = 7, .div = 14 },
	{ .val = 8, .div = 16 },
	{ .val = 9, .div = 18 },
	{ .val = 10, .div = 20 },
	{ .val = 11, .div = 22 },
	{ .val = 12, .div = 24 },
	{ .val = 13, .div = 26 },
	{ .val = 14, .div = 28 },
	{ .val = 15, .div = 30 },
	{ .val = 16, .div = 32 },
	{ .val = 17, .div = 34 },
	{ .val = 18, .div = 36 },
	{ .val = 19, .div = 38 },
	{ .val = 20, .div = 40 },
	{ .val = 21, .div = 42 },
	{ .val = 22, .div = 44 },
	{ .val = 23, .div = 46 },
	{ .val = 24, .div = 48 },
	{ .val = 25, .div = 50 },
	{ .val = 26, .div = 52 },
	{ .val = 27, .div = 54 },
	{ .val = 28, .div = 56 },
	{ .val = 29, .div = 58 },
	{ .val = 30, .div = 60 },
	{ .val = 31, .div = 62 },
	{ /* sentinel */ }
};
static const u32 npu_base[] = { 333000000, 400000000, 500000000 };
/* EN7581 */
static const u32 emi7581_base[] = { 540000000, 480000000, 400000000, 300000000 };
static const u32 bus7581_base[] = { 600000000, 540000000 };
static const u32 npu7581_base[] = { 800000000, 750000000, 720000000, 600000000 };
static const u32 crypto_base[] = { 540000000, 480000000 };
static const u32 emmc7581_base[] = { 200000000, 150000000 };
/* EN751221 */
static const u32 gsw751221_base[] = { 500000000, 250000000, 400000000, 200000000 };
/* AN7583 */
static const u32 gsw7583_base[] = { 540672000, 270336000, 400000000, 200000000 };
static const u32 emi7583_base[] = { 540672000, 480000000, 400000000, 300000000 };
static const u32 bus7583_base[] = { 600000000, 540672000, 480000000, 400000000 };
static const u32 spi7583_base[] = { 400000000, 12500000 };
static const u32 npu7583_base[] = { 666000000, 800000000, 720000000, 600000000 };
static const u32 crypto7583_base[] = { 540672000, 400000000 };
static const u32 emmc7583_base[] = { 150000000, 200000000 };
/* AN7589 */
static const u32 emi7589_base[] = { 400000000, 540672000, 480000000, 600000000,
				    685000000, 720000000, 800000000, 800000000 };
static const u32 bus7589_base[] = { 540672000, 600000000, 720000000, 800000000,
				    850000000, 960000000, 960000000, 960000000 };
static const u32 npu7589_base[] = { 540000000, 685000000, 720000000, 800000000,
				    850000000, 600000000, 960000000, 960000000 };
static const u32 crypto7589_base[] = { 480000000, 720000000, 960000000, 850000000 };
static const u32 emmc7589_base[] = { 360000000, 400000000 };
static const u32 efuse7589_base[] = { 200000000, 100000000 };
static const u32 tinynpu7589_base[] = { 425000000, 480000000, 540000000, 720000000 };
static const u32 ecc7589_base[] = { 300000000, 600000000 };
static const u32 pm_ups7589_base[] = { 400000000, 480000000 };
static const u32 dq_ups7589_base[] = { 200000000, 270000000, 480000000, 540000000 };
static const u32 tm_ups7589_base[] = { 400000000, 540000000, 720000000, 800000000,
				       720000000, 850000000, 600000000, 685000000 };
static const u32 acp7589_base[] = { 480000000, 720000000 };

static const struct en_clk_desc en7523_base_clks[] = {
	{
		.id = EN7523_CLK_GSW,
		.name = "gsw",

		.base_reg = REG_GSW_CLK_DIV_SEL,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = gsw_base,
		.n_base_values = ARRAY_SIZE(gsw_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_EMI,
		.name = "emi",

		.base_reg = REG_EMI_CLK_DIV_SEL,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = emi_base,
		.n_base_values = ARRAY_SIZE(emi_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_BUS,
		.name = "bus",

		.base_reg = REG_BUS_CLK_DIV_SEL,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = bus_base,
		.n_base_values = ARRAY_SIZE(bus_base),

		.div_bits = 3,
		.div_shift = 0,
		.div_table = bus_div,
	}, {
		.id = EN7523_CLK_SLIC,
		.name = "slic",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = slic_base,
		.n_base_values = ARRAY_SIZE(slic_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 24,
		.div_table = slic_div,
	}, {
		.id = EN7523_CLK_SPI,
		.name = "spi",

		.base_reg = REG_SPI_CLK_DIV_SEL,

		.base_value = 400000000,

		.div_bits = 5,
		.div_shift = 8,
		.div_table = spi_div,
	}, {
		.id = EN7523_CLK_NPU,
		.name = "npu",

		.base_reg = REG_NPU_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = npu_base,
		.n_base_values = ARRAY_SIZE(npu_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_CRYPTO,
		.name = "crypto",

		.base_reg = REG_CRYPTO_CLKSRC,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = emi_base,
		.n_base_values = ARRAY_SIZE(emi_base),
	}
};

static const struct en_clk_desc en7581_base_clks[] = {
	{
		.id = EN7523_CLK_GSW,
		.name = "gsw",

		.base_reg = REG_GSW_CLK_DIV_SEL,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = gsw_base,
		.n_base_values = ARRAY_SIZE(gsw_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_EMI,
		.name = "emi",

		.base_reg = REG_EMI_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = emi7581_base,
		.n_base_values = ARRAY_SIZE(emi7581_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_BUS,
		.name = "bus",

		.base_reg = REG_BUS_CLK_DIV_SEL,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = bus7581_base,
		.n_base_values = ARRAY_SIZE(bus7581_base),

		.div_bits = 3,
		.div_shift = 0,
		.div_table = bus_div,
	}, {
		.id = EN7523_CLK_SLIC,
		.name = "slic",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = slic_base,
		.n_base_values = ARRAY_SIZE(slic_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 24,
		.div_table = slic_div,
	}, {
		.id = EN7523_CLK_SPI,
		.name = "spi",

		.base_reg = REG_SPI_CLK_DIV_SEL,

		.base_value = 400000000,

		.div_bits = 5,
		.div_shift = 8,
		.div_table = spi_div,
	}, {
		.id = EN7523_CLK_NPU,
		.name = "npu",

		.base_reg = REG_NPU_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = npu7581_base,
		.n_base_values = ARRAY_SIZE(npu7581_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_CRYPTO,
		.name = "crypto",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = crypto_base,
		.n_base_values = ARRAY_SIZE(crypto_base),
	}, {
		.id = EN7581_CLK_EMMC,
		.name = "emmc",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 12,
		.base_values = emmc7581_base,
		.n_base_values = ARRAY_SIZE(emmc7581_base),
	}
};

static const struct en_clk_desc an7583_base_clks[] = {
	{
		.id = EN7523_CLK_GSW,
		.name = "gsw",

		.base_reg = REG_GSW_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = gsw7583_base,
		.n_base_values = ARRAY_SIZE(gsw7583_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_EMI,
		.name = "emi",

		.base_reg = REG_EMI_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = emi7583_base,
		.n_base_values = ARRAY_SIZE(emi7583_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_BUS,
		.name = "bus",

		.base_reg = REG_BUS_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 8,
		.base_values = bus7583_base,
		.n_base_values = ARRAY_SIZE(bus7583_base),

		.div_bits = 3,
		.div_shift = 0,
		.div_table = bus_div,
	}, {
		.id = EN7523_CLK_SLIC,
		.name = "slic",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 1,
		.base_values = slic_base,
		.n_base_values = ARRAY_SIZE(slic_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 24,
		.div_table = slic_div,
	}, {
		.id = EN7523_CLK_SPI,
		.name = "spi",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = spi7583_base,
		.n_base_values = ARRAY_SIZE(spi7583_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 8,
		.div_table = spi_div,
	}, {
		.id = EN7523_CLK_NPU,
		.name = "npu",

		.base_reg = REG_NPU_CLK_DIV_SEL,
		.base_bits = 2,
		.base_shift = 9,
		.base_values = npu7583_base,
		.n_base_values = ARRAY_SIZE(npu7583_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_CRYPTO,
		.name = "crypto",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = crypto7583_base,
		.n_base_values = ARRAY_SIZE(crypto7583_base),
	}, {
		.id = EN7581_CLK_EMMC,
		.name = "emmc",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 13,
		.base_values = emmc7583_base,
		.n_base_values = ARRAY_SIZE(emmc7583_base),
	}, {
		.id = AN7583_CLK_MDIO0,
		.name = "mdio0",

		.base_reg = REG_CRYPTO_CLKSRC2,

		.base_value = 25000000,

		.div_bits = 4,
		.div_shift = 15,
	}, {
		.id = AN7583_CLK_MDIO1,
		.name = "mdio1",

		.base_reg = REG_CRYPTO_CLKSRC2,

		.base_value = 25000000,

		.div_bits = 4,
		.div_shift = 19,
	}
};

static const struct en_clk_desc an7589_base_clks[] = {
	{
		.id = EN7523_CLK_EMI,
		.name = "emi",

		.base_reg = REG_EMI_CLK_DIV_SEL,
		.base_bits = 3,
		.base_shift = 8,
		.base_values = emi7589_base,
		.n_base_values = ARRAY_SIZE(emi7589_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_BUS,
		.name = "bus",

		.base_reg = REG_BUS_CLK_DIV_SEL,
		.base_bits = 3,
		.base_shift = 8,
		.base_values = bus7589_base,
		.n_base_values = ARRAY_SIZE(bus7589_base),

		.div_bits = 3,
		.div_shift = 0,
		.div_table = bus_div,
	}, {
		.id = EN7523_CLK_SLIC,
		.name = "slic",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 1,
		.base_values = slic_base,
		.n_base_values = ARRAY_SIZE(slic_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 24,
		.div_table = slic_div,
	}, {
		.id = EN7523_CLK_SPI,
		.name = "spi",

		.base_reg = REG_SPI_CLK_FREQ_SEL,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = spi7583_base,
		.n_base_values = ARRAY_SIZE(spi7583_base),

		.div_reg = REG_SPI_CLK_DIV_SEL,
		.div_bits = 5,
		.div_shift = 8,
		.div_table = spi_div,
	}, {
		.id = EN7523_CLK_NPU,
		.name = "npu",

		.base_reg = REG_NPU_CLK_DIV_SEL,
		.base_bits = 3,
		.base_shift = 9,
		.base_values = npu7589_base,
		.n_base_values = ARRAY_SIZE(npu7589_base),

		.div_bits = 3,
		.div_shift = 0,
	}, {
		.id = EN7523_CLK_CRYPTO,
		.name = "crypto",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 2,
		.base_shift = 0,
		.base_values = crypto7589_base,
		.n_base_values = ARRAY_SIZE(crypto7589_base),
	}, {
		.id = EN7581_CLK_EMMC,
		.name = "emmc",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 16,
		.base_values = emmc7589_base,
		.n_base_values = ARRAY_SIZE(emmc7589_base),
	}, {
		.id = AN7583_CLK_MDIO0,
		.name = "mdio0",

		.base_reg = REG_CRYPTO_CLKSRC2,

		.base_value = 25000000,

		.div_bits = 4,
		.div_shift = 18,
	}, {
		.id = AN7583_CLK_MDIO1,
		.name = "mdio1",

		.base_reg = REG_CRYPTO_CLKSRC2,

		.base_value = 25000000,

		.div_bits = 4,
		.div_shift = 22,
	}, {
		.id = AN7589_CLK_MDIO2,
		.name = "mdio2",

		.base_reg = REG_NPU_CLK_DIV_SEL,

		.base_value = 25000000,

		.div_bits = 4,
		.div_shift = 16,
	}, {
		.id = AN7589_CLK_EFUSE,
		.name = "efuse",

		.base_reg = REG_CRYPTO_CLKSRC2,
		.base_bits = 1,
		.base_shift = 6,
		.base_values = efuse7589_base,
		.n_base_values = ARRAY_SIZE(efuse7589_base),
	}, {
		.id = AN7589_CLK_TINY_NPU,
		.name = "tinynpu",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 2,
		.base_shift = 14,
		.base_values = tinynpu7589_base,
		.n_base_values = ARRAY_SIZE(tinynpu7589_base),
	}, {
		.id = AN7589_CLK_ECC,
		.name = "ecc",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 1,
		.base_shift = 8,
		.base_values = ecc7589_base,
		.n_base_values = ARRAY_SIZE(ecc7589_base),
	}, {
		.id = AN7589_CLK_PM_UPS,
		.name = "pm_ups",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 1,
		.base_shift = 0,
		.base_values = pm_ups7589_base,
		.n_base_values = ARRAY_SIZE(pm_ups7589_base),
	}, {
		.id = AN7589_CLK_DQ_UPS,
		.name = "dq_ups",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 2,
		.base_shift = 1,
		.base_values = dq_ups7589_base,
		.n_base_values = ARRAY_SIZE(dq_ups7589_base),
	}, {
		.id = AN7589_CLK_TM_UPS,
		.name = "tm_ups",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 3,
		.base_shift = 3,
		.base_values = tm_ups7589_base,
		.n_base_values = ARRAY_SIZE(tm_ups7589_base),
	}, {
		.id = AN7589_CLK_ACP,
		.name = "acp",

		.base_reg = REG_PM_UPS_CLKSRC,
		.base_bits = 1,
		.base_shift = 7,
		.base_values = acp7589_base,
		.n_base_values = ARRAY_SIZE(acp7589_base),
	}
};

static const u16 en7581_rst_ofs[] = {
	REG_RST_CTRL2,
	REG_RST_CTRL1,
	REG_NP_SCU_PCIC,
};

static const u16 an7589_rst_ofs[] = {
	REG_RST_CTRL2,
	REG_RST_CTRL1,
	REG_RST_CTRL3,
};

static const u16 en751221_rst_ofs[] = {
	REG_RST_CTRL2,
	REG_RST_CTRL1,
	EN751221_REG_RST_DMT,
	EN751221_REG_RST_USB,
};

static const u16 en7523_rst_map[] = {
	/* RST_CTRL2 */
	[EN7523_XPON_PHY_RST]		= 0,
	[EN7523_XSI_MAC_RST]		= 7,
	[EN7523_XSI_PHY_RST]		= 8,
	[EN7523_NPU_RST]		= 9,
	[EN7523_I2S_RST]		= 10,
	[EN7523_TRNG_RST]		= 11,
	[EN7523_TRNG_MSTART_RST]	= 12,
	[EN7523_DUAL_HSI0_RST]		= 13,
	[EN7523_DUAL_HSI1_RST]		= 14,
	[EN7523_HSI_RST]		= 15,
	[EN7523_DUAL_HSI0_MAC_RST]	= 16,
	[EN7523_DUAL_HSI1_MAC_RST]	= 17,
	[EN7523_HSI_MAC_RST]		= 18,
	[EN7523_WDMA_RST]		= 19,
	[EN7523_WOE0_RST]		= 20,
	[EN7523_WOE1_RST]		= 21,
	[EN7523_HSDMA_RST]		= 22,
	[EN7523_I2C2RBUS_RST]		= 23,
	[EN7523_TDMA_RST]		= 24,
	/* RST_CTRL1 */
	[EN7523_PCM1_ZSI_ISI_RST]	= RST_NR_PER_BANK + 0,
	[EN7523_FE_PDMA_RST]		= RST_NR_PER_BANK + 1,
	[EN7523_FE_QDMA_RST]		= RST_NR_PER_BANK + 2,
	[EN7523_PCM_SPIWP_RST]		= RST_NR_PER_BANK + 4,
	[EN7523_CRYPTO_RST]		= RST_NR_PER_BANK + 6,
	[EN7523_TIMER_RST]		= RST_NR_PER_BANK + 8,
	[EN7523_PCM1_RST]		= RST_NR_PER_BANK + 11,
	[EN7523_UART_RST]		= RST_NR_PER_BANK + 12,
	[EN7523_GPIO_RST]		= RST_NR_PER_BANK + 13,
	[EN7523_GDMA_RST]		= RST_NR_PER_BANK + 14,
	[EN7523_I2C_MASTER_RST]		= RST_NR_PER_BANK + 16,
	[EN7523_PCM2_ZSI_ISI_RST]	= RST_NR_PER_BANK + 17,
	[EN7523_SFC_RST]		= RST_NR_PER_BANK + 18,
	[EN7523_UART2_RST]		= RST_NR_PER_BANK + 19,
	[EN7523_GDMP_RST]		= RST_NR_PER_BANK + 20,
	[EN7523_FE_RST]			= RST_NR_PER_BANK + 21,
	[EN7523_USB_HOST_P0_RST]	= RST_NR_PER_BANK + 22,
	[EN7523_GSW_RST]		= RST_NR_PER_BANK + 23,
	[EN7523_SFC2_PCM_RST]		= RST_NR_PER_BANK + 25,
	[EN7523_PCIE0_RST]		= RST_NR_PER_BANK + 26,
	[EN7523_PCIE1_RST]		= RST_NR_PER_BANK + 27,
	[EN7523_PCIE_HB_RST]		= RST_NR_PER_BANK + 29,
	[EN7523_XPON_MAC_RST]		= RST_NR_PER_BANK + 31,
};

static const u16 en7581_rst_map[] = {
	/* RST_CTRL2 */
	[EN7581_XPON_PHY_RST]		= 0,
	[EN7581_CPU_TIMER2_RST]		= 2,
	[EN7581_HSUART_RST]		= 3,
	[EN7581_UART4_RST]		= 4,
	[EN7581_UART5_RST]		= 5,
	[EN7581_I2C2_RST]		= 6,
	[EN7581_XSI_MAC_RST]		= 7,
	[EN7581_XSI_PHY_RST]		= 8,
	[EN7581_NPU_RST]		= 9,
	[EN7581_I2S_RST]		= 10,
	[EN7581_TRNG_RST]		= 11,
	[EN7581_TRNG_MSTART_RST]	= 12,
	[EN7581_DUAL_HSI0_RST]		= 13,
	[EN7581_DUAL_HSI1_RST]		= 14,
	[EN7581_HSI_RST]		= 15,
	[EN7581_DUAL_HSI0_MAC_RST]	= 16,
	[EN7581_DUAL_HSI1_MAC_RST]	= 17,
	[EN7581_HSI_MAC_RST]		= 18,
	[EN7581_WDMA_RST]		= 19,
	[EN7581_WOE0_RST]		= 20,
	[EN7581_WOE1_RST]		= 21,
	[EN7581_HSDMA_RST]		= 22,
	[EN7581_TDMA_RST]		= 24,
	[EN7581_EMMC_RST]		= 25,
	[EN7581_SOE_RST]		= 26,
	[EN7581_PCIE2_RST]		= 27,
	[EN7581_XFP_MAC_RST]		= 28,
	[EN7581_USB_HOST_P1_RST]	= 29,
	[EN7581_USB_HOST_P1_U3_PHY_RST]	= 30,
	/* RST_CTRL1 */
	[EN7581_PCM1_ZSI_ISI_RST]	= RST_NR_PER_BANK + 0,
	[EN7581_FE_PDMA_RST]		= RST_NR_PER_BANK + 1,
	[EN7581_FE_QDMA_RST]		= RST_NR_PER_BANK + 2,
	[EN7581_PCM_SPIWP_RST]		= RST_NR_PER_BANK + 4,
	[EN7581_CRYPTO_RST]		= RST_NR_PER_BANK + 6,
	[EN7581_TIMER_RST]		= RST_NR_PER_BANK + 8,
	[EN7581_PCM1_RST]		= RST_NR_PER_BANK + 11,
	[EN7581_UART_RST]		= RST_NR_PER_BANK + 12,
	[EN7581_GPIO_RST]		= RST_NR_PER_BANK + 13,
	[EN7581_GDMA_RST]		= RST_NR_PER_BANK + 14,
	[EN7581_I2C_MASTER_RST]		= RST_NR_PER_BANK + 16,
	[EN7581_PCM2_ZSI_ISI_RST]	= RST_NR_PER_BANK + 17,
	[EN7581_SFC_RST]		= RST_NR_PER_BANK + 18,
	[EN7581_UART2_RST]		= RST_NR_PER_BANK + 19,
	[EN7581_GDMP_RST]		= RST_NR_PER_BANK + 20,
	[EN7581_FE_RST]			= RST_NR_PER_BANK + 21,
	[EN7581_USB_HOST_P0_RST]	= RST_NR_PER_BANK + 22,
	[EN7581_GSW_RST]		= RST_NR_PER_BANK + 23,
	[EN7581_SFC2_PCM_RST]		= RST_NR_PER_BANK + 25,
	[EN7581_PCIE0_RST]		= RST_NR_PER_BANK + 26,
	[EN7581_PCIE1_RST]		= RST_NR_PER_BANK + 27,
	[EN7581_CPU_TIMER_RST]		= RST_NR_PER_BANK + 28,
	[EN7581_PCIE_HB_RST]		= RST_NR_PER_BANK + 29,
	[EN7581_XPON_MAC_RST]		= RST_NR_PER_BANK + 31,

	/* RST_PCIC */
	[EN7581_PCIC_PERSTOUT0_RST]	= 2 * RST_NR_PER_BANK + 29,
	[EN7581_PCIC_PERSTOUT1_RST]	= 2 * RST_NR_PER_BANK + 26,
	[EN7581_PCIC_PERSTOUT2_RST]	= 2 * RST_NR_PER_BANK + 16,
};

static const u16 en751221_rst_map[] = {
	/* RST_CTRL2 */
	[EN751221_XPON_PHY_RST]		= 0,
	[EN751221_GFAST_RST]		= 1,
	[EN751221_CPU_TIMER2_RST]	= 2,
	[EN751221_UART3_RST]		= 3,
	[EN751221_UART4_RST]		= 4,
	[EN751221_UART5_RST]		= 5,
	[EN751221_I2C2_RST]		= 6,
	[EN751221_XSI_MAC_RST]		= 7,
	[EN751221_XSI_PHY_RST]		= 8,

	/* RST_CTRL1 */
	[EN751221_PCM1_ZSI_ISI_RST]	= RST_NR_PER_BANK + 0,
	[EN751221_FE_QDMA1_RST]		= RST_NR_PER_BANK + 1,
	[EN751221_FE_QDMA2_RST]		= RST_NR_PER_BANK + 2,
	[EN751221_FE_UNZIP_RST]		= RST_NR_PER_BANK + 3,
	[EN751221_PCM2_RST]		= RST_NR_PER_BANK + 4,
	[EN751221_PTM_MAC_RST]		= RST_NR_PER_BANK + 5,
	[EN751221_CRYPTO_RST]		= RST_NR_PER_BANK + 6,
	[EN751221_SAR_RST]		= RST_NR_PER_BANK + 7,
	[EN751221_TIMER_RST]		= RST_NR_PER_BANK + 8,
	[EN751221_INTC_RST]		= RST_NR_PER_BANK + 9,
	[EN751221_BONDING_RST]		= RST_NR_PER_BANK + 10,
	[EN751221_PCM1_RST]		= RST_NR_PER_BANK + 11,
	[EN751221_UART_RST]		= RST_NR_PER_BANK + 12,
	[EN751221_GPIO_RST]		= RST_NR_PER_BANK + 13,
	[EN751221_GDMA_RST]		= RST_NR_PER_BANK + 14,
	[EN751221_I2C_MASTER_RST]	= RST_NR_PER_BANK + 16,
	[EN751221_PCM2_ZSI_ISI_RST]	= RST_NR_PER_BANK + 17,
	[EN751221_SFC_RST]		= RST_NR_PER_BANK + 18,
	[EN751221_UART2_RST]		= RST_NR_PER_BANK + 19,
	[EN751221_GDMP_RST]		= RST_NR_PER_BANK + 20,
	[EN751221_FE_RST]		= RST_NR_PER_BANK + 21,
	[EN751221_USB_HOST_P0_RST]	= RST_NR_PER_BANK + 22,
	[EN751221_GSW_RST]		= RST_NR_PER_BANK + 23,
	[EN751221_SFC2_PCM_RST]		= RST_NR_PER_BANK + 25,
	[EN751221_PCIE0_RST]		= RST_NR_PER_BANK + 26,
	[EN751221_PCIE1_RST]		= RST_NR_PER_BANK + 27,
	[EN751221_CPU_TIMER_RST]	= RST_NR_PER_BANK + 28,
	[EN751221_PCIE_HB_RST]		= RST_NR_PER_BANK + 29,
	[EN751221_SIMIF_RST]		= RST_NR_PER_BANK + 30,
	[EN751221_XPON_MAC_RST]		= RST_NR_PER_BANK + 31,

	/* RST_DMT */
	[EN751221_DMT_RST]		= 2 * RST_NR_PER_BANK + 0,

	/* RST_USB */
	[EN751221_USB_PHY_P0_RST]	= 3 * RST_NR_PER_BANK + 6,
	[EN751221_USB_PHY_P1_RST]	= 3 * RST_NR_PER_BANK + 7,
};

static const u16 an7583_rst_map[] = {
	/* RST_CTRL2 */
	[AN7583_XPON_PHY_RST]		= 0,
	[AN7583_GPON_OLT_RST]		= 1,
	[AN7583_CPU_TIMER2_RST]		= 2,
	[AN7583_HSUART_RST]		= 3,
	[AN7583_UART4_RST]		= 4,
	[AN7583_UART5_RST]		= 5,
	[AN7583_I2C2_RST]		= 6,
	[AN7583_XSI_MAC_RST]		= 7,
	[AN7583_XSI_PHY_RST]		= 8,
	[AN7583_NPU_RST]		= 9,
	[AN7583_TRNG_MSTART_RST]	= 12,
	[AN7583_DUAL_HSI0_RST]		= 13,
	[AN7583_DUAL_HSI1_RST]		= 14,
	[AN7583_DUAL_HSI0_MAC_RST]	= 16,
	[AN7583_DUAL_HSI1_MAC_RST]	= 17,
	[AN7583_XPON_XFI_RST]		= 18,
	[AN7583_WDMA_RST]		= 19,
	[AN7583_WOE0_RST]		= 20,
	[AN7583_HSDMA_RST]		= 22,
	[AN7583_TDMA_RST]		= 24,
	[AN7583_EMMC_RST]		= 25,
	[AN7583_SOE_RST]		= 26,
	[AN7583_XFP_MAC_RST]		= 28,
	[AN7583_MDIO0_RST]		= 30,
	[AN7583_MDIO1_RST]		= 31,
	/* RST_CTRL1 */
	[AN7583_PCM1_ZSI_ISI_RST]	= RST_NR_PER_BANK + 0,
	[AN7583_FE_PDMA_RST]		= RST_NR_PER_BANK + 1,
	[AN7583_FE_QDMA_RST]		= RST_NR_PER_BANK + 2,
	[AN7583_PCM_SPIWP_RST]		= RST_NR_PER_BANK + 4,
	[AN7583_CRYPTO_RST]		= RST_NR_PER_BANK + 6,
	[AN7583_TIMER_RST]		= RST_NR_PER_BANK + 8,
	[AN7583_PCM1_RST]		= RST_NR_PER_BANK + 11,
	[AN7583_UART_RST]		= RST_NR_PER_BANK + 12,
	[AN7583_GPIO_RST]		= RST_NR_PER_BANK + 13,
	[AN7583_GDMA_RST]		= RST_NR_PER_BANK + 14,
	[AN7583_I2C_MASTER_RST]		= RST_NR_PER_BANK + 16,
	[AN7583_PCM2_ZSI_ISI_RST]	= RST_NR_PER_BANK + 17,
	[AN7583_SFC_RST]		= RST_NR_PER_BANK + 18,
	[AN7583_UART2_RST]		= RST_NR_PER_BANK + 19,
	[AN7583_GDMP_RST]		= RST_NR_PER_BANK + 20,
	[AN7583_FE_RST]			= RST_NR_PER_BANK + 21,
	[AN7583_USB_HOST_P0_RST]	= RST_NR_PER_BANK + 22,
	[AN7583_GSW_RST]		= RST_NR_PER_BANK + 23,
	[AN7583_SFC2_PCM_RST]		= RST_NR_PER_BANK + 25,
	[AN7583_PCIE0_RST]		= RST_NR_PER_BANK + 26,
	[AN7583_PCIE1_RST]		= RST_NR_PER_BANK + 27,
	[AN7583_CPU_TIMER_RST]		= RST_NR_PER_BANK + 28,
	[AN7583_PCIE_HB_RST]		= RST_NR_PER_BANK + 29,
	[AN7583_XPON_MAC_RST]		= RST_NR_PER_BANK + 31,

	/* RST_PCIC */
	[AN7583_PCIC_PERSTOUT0_RST]	= 2 * RST_NR_PER_BANK + 29,
	[AN7583_PCIC_PERSTOUT1_RST]	= 2 * RST_NR_PER_BANK + 26,
};

static const u16 an7589_rst_map[] = {
	/* RST_CTRL2 */
	[AN7589_XPON_PHY_RST]		= 0,
	[AN7589_GPON_OLT_RST]		= 1,
	[AN7589_CPU_TIMER2_RST]		= 2,
	[AN7589_UART3_RST]		= 3,
	[AN7589_HSUART_RST]		= 4,
	[AN7589_HSUART2_RST]		= 5,
	[AN7589_I2C2_RST]		= 6,
	[AN7589_XSI_MAC_RST]		= 7,
	[AN7589_XSI_PHY_RST]		= 8,
	[AN7589_NPU_RST]		= 9,
	[AN7589_I2S_RST]		= 10,
	[AN7589_TRNG_MSTART_RST]	= 12,
	[AN7589_USB1_QP_RST]		= 13,
	[AN7589_USB0_QP_RST]		= 14,
	[AN7589_HSDMA_RST]		= 22,
	[AN7589_EMMC_RST]		= 25,
	[AN7589_SOE_RST]		= 26,
	[AN7589_PCIE2_RST]		= 27,
	[AN7589_USB_HOST_P1_RST]	= 29,
	[AN7589_MDIO0_RST]		= 30,
	[AN7589_MDIO1_RST]		= 31,
	/* RST_CTRL1 */
	[AN7589_PCM1_ZSI_ISI_RST]	= RST_NR_PER_BANK + 0,
	[AN7589_FE_PDMA_RST]		= RST_NR_PER_BANK + 1,
	[AN7589_FE_QDMA_RST]		= RST_NR_PER_BANK + 2,
	[AN7589_PCM_SPIWP_RST]		= RST_NR_PER_BANK + 4,
	[AN7589_EIP_RST]		= RST_NR_PER_BANK + 6,
	[AN7589_TIMER_RST]		= RST_NR_PER_BANK + 8,
	[AN7589_PCM1_RST]		= RST_NR_PER_BANK + 11,
	[AN7589_UART_RST]		= RST_NR_PER_BANK + 12,
	[AN7589_GPIO_RST]		= RST_NR_PER_BANK + 13,
	[AN7589_GDMA_RST]		= RST_NR_PER_BANK + 14,
	[AN7589_I2C_MASTER_RST]		= RST_NR_PER_BANK + 16,
	[AN7589_PCM2_ZSI_ISI_RST]	= RST_NR_PER_BANK + 17,
	[AN7589_SFC_RST]		= RST_NR_PER_BANK + 18,
	[AN7589_UART2_RST]		= RST_NR_PER_BANK + 19,
	[AN7589_GDMP_RST]		= RST_NR_PER_BANK + 20,
	[AN7589_FE_RST]			= RST_NR_PER_BANK + 21,
	[AN7589_USB_HOST_P0_RST]	= RST_NR_PER_BANK + 22,
	[AN7589_GSW_RST]		= RST_NR_PER_BANK + 23,
	[AN7589_SFC2_PCM_RST]		= RST_NR_PER_BANK + 25,
	[AN7589_PCIE0_RST]		= RST_NR_PER_BANK + 26,
	[AN7589_PCIE1_RST]		= RST_NR_PER_BANK + 27,
	[AN7589_CPU_TIMER_RST]		= RST_NR_PER_BANK + 28,
	[AN7589_PCIE_HB_RST]		= RST_NR_PER_BANK + 29,
	[AN7589_XPON_MAC_RST]		= RST_NR_PER_BANK + 31,
	/* RST_CTRL3 */
	[AN7589_I2C3_RST]		= 2 * RST_NR_PER_BANK + 0,
	[AN7589_I2C4_RST]		= 2 * RST_NR_PER_BANK + 1,
	[AN7589_I2C5_RST]		= 2 * RST_NR_PER_BANK + 2,
	[AN7589_OPTL_SYS_RST]		= 2 * RST_NR_PER_BANK + 3,
	[AN7589_MCPP_DISPATCH1_RST]	= 2 * RST_NR_PER_BANK + 4,
	[AN7589_MCPP_DISPATCH2_RST]	= 2 * RST_NR_PER_BANK + 5,
	[AN7589_MCPP_DISPATCH3_RST]	= 2 * RST_NR_PER_BANK + 6,
	[AN7589_MCPP_REORDER1_RST]	= 2 * RST_NR_PER_BANK + 7,
	[AN7589_MCPP_REORDER2_RST]	= 2 * RST_NR_PER_BANK + 8,
	[AN7589_MCPP_REFILLER_RST]	= 2 * RST_NR_PER_BANK + 9,
	[AN7589_NPU_NIQ_RST]		= 2 * RST_NR_PER_BANK + 10,
	[AN7589_NPU_NEQ_RST]		= 2 * RST_NR_PER_BANK + 11,
	[AN7589_MDIO2_RST]		= 2 * RST_NR_PER_BANK + 12,
	[AN7589_XPON_BM_RST]		= 2 * RST_NR_PER_BANK + 13,
	[AN7589_ETH0_10G_MAC_PM_RST]	= 2 * RST_NR_PER_BANK + 14,
	[AN7589_ETH0_10G_MAC_TOD_RST]	= 2 * RST_NR_PER_BANK + 15,
	[AN7589_ETH0_10G_MAC_RST]	= 2 * RST_NR_PER_BANK + 16,
	[AN7589_ETH0_10G_PHY_RST]	= 2 * RST_NR_PER_BANK + 17,
	[AN7589_ETH0_10G_PHY_RG_RST]	= 2 * RST_NR_PER_BANK + 18,
	[AN7589_ETH1_10G_MAC_PM_RST]	= 2 * RST_NR_PER_BANK + 19,
	[AN7589_ETH1_10G_MAC_TOD_RST]	= 2 * RST_NR_PER_BANK + 20,
	[AN7589_ETH1_10G_MAC_RST]	= 2 * RST_NR_PER_BANK + 21,
	[AN7589_ETH1_10G_PHY_RST]	= 2 * RST_NR_PER_BANK + 22,
	[AN7589_ETH1_10G_PHY_RG_RST]	= 2 * RST_NR_PER_BANK + 23,
	[AN7589_AI_NPU_RST]		= 2 * RST_NR_PER_BANK + 24,
	[AN7589_TIMER2_RST]		= 2 * RST_NR_PER_BANK + 25,
	[AN7589_SPIM0_RST]		= 2 * RST_NR_PER_BANK + 26,
	[AN7589_SPIM1_RST]		= 2 * RST_NR_PER_BANK + 27,
	[AN7589_SPIM2_RST]		= 2 * RST_NR_PER_BANK + 28,
	[AN7589_SPIM3_RST]		= 2 * RST_NR_PER_BANK + 29,
};

static int en7581_reset_register(struct device *dev, void __iomem *base,
				 const u16 *rst_map, int nr_resets,
				 const u16 *rst_reg_ofs);

static u32 en7523_get_base_rate(const struct en_clk_desc *desc, u32 val)
{
	if (!desc->base_bits)
		return desc->base_value;

	val >>= desc->base_shift;
	val &= (1 << desc->base_bits) - 1;

	if (val >= desc->n_base_values)
		return 0;

	return desc->base_values[val];
}

static u32 en7523_get_div(const struct en_clk_desc *desc, u32 val)
{
	const struct clk_div_table *clkt;

	val >>= desc->div_shift;
	val &= (1 << desc->div_bits) - 1;

	if (desc->div_table) {
		for (clkt = desc->div_table; clkt->div; clkt++)
			if (clkt->val == val)
				return clkt->div;

		return 0;
	}

	return val + 1;
}

static int en7523_pci_is_enabled(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);

	return !!(readl(cg->base + REG_PCI_CONTROL) & REG_PCI_CONTROL_REFCLK_EN1);
}

static int en7523_pci_prepare(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);
	struct device *dev = clk_hw_get_dev(hw);
	void __iomem *np_base = cg->base;
	struct en_clk_priv *priv;
	u32 val, mask;

	priv = dev_get_drvdata(dev);

	/* Need to pull device low before reset */
	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_PCI_CONTROL);
		val &= ~(REG_PCI_CONTROL_PERSTOUT1 | REG_PCI_CONTROL_PERSTOUT);
		writel(val, np_base + REG_PCI_CONTROL);
	}

	usleep_range(1000, 2000);

	/* Enable PCIe port 1 */
	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_PCI_CONTROL);
		val |= REG_PCI_CONTROL_REFCLK_EN1;
		writel(val, np_base + REG_PCI_CONTROL);
	}

	usleep_range(1000, 2000);

	/* Reset to default */
	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_RESET_CONTROL1);
		mask = REG_RESET_CONTROL_PCIE1 | REG_RESET_CONTROL_PCIE2 |
		       REG_RESET_CONTROL_PCIEHB;
		writel(val & ~mask, np_base + REG_RESET_CONTROL1);
	}

	usleep_range(1000, 2000);

	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_RESET_CONTROL1);
		writel(val | mask, np_base + REG_RESET_CONTROL1);
	}

	msleep(100);

	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_RESET_CONTROL1);
		writel(val & ~mask, np_base + REG_RESET_CONTROL1);
	}

	usleep_range(5000, 10000);

	/* Release device */
	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_PCI_CONTROL);
		mask = REG_PCI_CONTROL_PERSTOUT1 | REG_PCI_CONTROL_PERSTOUT;
		writel(val & ~mask, np_base + REG_PCI_CONTROL);
	}

	usleep_range(1000, 2000);

	scoped_guard(spinlock_irqsave, &priv->lock) {
		val = readl(np_base + REG_PCI_CONTROL);
		writel(val | mask, np_base + REG_PCI_CONTROL);
	}

	msleep(250);

	return 0;
}

static void __en7523_pci_unprepare(struct device *dev, struct en_clk_gate *cg)
{
	struct en_clk_priv *priv = dev_get_drvdata(dev);
	void __iomem *np_base = cg->base;
	u32 val;

	guard(spinlock_irqsave)(&priv->lock);

	val = readl(np_base + REG_PCI_CONTROL);
	val &= ~REG_PCI_CONTROL_REFCLK_EN1;
	writel(val, np_base + REG_PCI_CONTROL);
}

static void en7523_pci_unprepare(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);
	struct device *dev = clk_hw_get_dev(hw);

	__en7523_pci_unprepare(dev, cg);
}

static struct clk_hw *en7523_register_pcie_clk(struct device *dev,
					       void __iomem *np_base)
{
	const struct en_clk_soc_data *soc_data = device_get_match_data(dev);
	struct clk_init_data init = {
		.name = "pcie",
		.ops = &soc_data->pcie_ops,
	};
	struct en_clk_gate *cg;
	int ret;

	cg = devm_kzalloc_obj(dev, *cg);
	if (!cg)
		return ERR_PTR(-ENOMEM);

	cg->base = np_base;
	cg->hw.init = &init;

	if (soc_data->pci_unprepare)
		soc_data->pci_unprepare(dev, cg);

	ret = devm_clk_hw_register(dev, &cg->hw);
	if (ret)
		return ERR_PTR(ret);

	return &cg->hw;
}

static int en7581_pci_is_enabled(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);
	u32 val, mask;

	mask = REG_PCI_CONTROL_REFCLK_EN0 | REG_PCI_CONTROL_REFCLK_EN1;
	val = readl(cg->base + REG_PCI_CONTROL);
	return (val & mask) == mask;
}

static int en7581_pci_enable(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);
	struct device *dev = clk_hw_get_dev(hw);
	void __iomem *np_base = cg->base;
	struct en_clk_priv *priv;
	u32 val, mask;

	priv = dev_get_drvdata(dev);
	mask = REG_PCI_CONTROL_REFCLK_EN0 | REG_PCI_CONTROL_REFCLK_EN1;

	guard(spinlock_irqsave)(&priv->lock);

	val = readl(np_base + REG_PCI_CONTROL);
	writel(val | mask, np_base + REG_PCI_CONTROL);

	return 0;
}

static void en7581_pci_disable(struct clk_hw *hw)
{
	struct en_clk_gate *cg = container_of(hw, struct en_clk_gate, hw);
	struct device *dev = clk_hw_get_dev(hw);
	void __iomem *np_base = cg->base;
	struct en_clk_priv *priv;
	u32 val, mask;

	priv = dev_get_drvdata(dev);
	mask = REG_PCI_CONTROL_REFCLK_EN0 | REG_PCI_CONTROL_REFCLK_EN1;

	guard(spinlock_irqsave)(&priv->lock);

	val = readl(np_base + REG_PCI_CONTROL);
	writel(val & ~mask, np_base + REG_PCI_CONTROL);
}

static void en7523_register_clocks(struct device *dev, struct clk_hw_onecell_data *clk_data,
				   void __iomem *base, void __iomem *np_base)
{
	struct clk_hw *hw;
	u32 rate;
	int i;

	for (i = 0; i < ARRAY_SIZE(en7523_base_clks); i++) {
		const struct en_clk_desc *desc = &en7523_base_clks[i];
		u32 reg = desc->div_reg ? desc->div_reg : desc->base_reg;
		u32 val = readl(base + desc->base_reg);
		u32 div;

		rate = en7523_get_base_rate(desc, val);

		val = readl(base + reg);
		if (desc->div_bits) {
			div = en7523_get_div(desc, val);
			if (!div) {
				dev_err(dev, "Invalid div val for clk %s: %x\n",
					desc->name, val);
				continue;
			}

			rate /= div;
		}

		hw = devm_clk_hw_register_fixed_rate(dev, desc->name, NULL, 0, rate);
		if (IS_ERR(hw)) {
			dev_err(dev, "Failed to register clk %s: %ld\n",
				desc->name, PTR_ERR(hw));
			continue;
		}

		clk_data->hws[desc->id] = hw;
	}

	hw = en7523_register_pcie_clk(dev, np_base);
	if (!IS_ERR(hw))
		clk_data->hws[EN7523_CLK_PCIE] = hw;
}

static int en7523_clk_hw_init(struct platform_device *pdev,
			      struct clk_hw_onecell_data *clk_data)
{
	void __iomem *base, *np_base;

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	np_base = devm_platform_ioremap_resource(pdev, 1);
	if (IS_ERR(np_base))
		return PTR_ERR(np_base);

	en7523_register_clocks(&pdev->dev, clk_data, base, np_base);

	return en7581_reset_register(&pdev->dev, np_base, en7523_rst_map,
				     ARRAY_SIZE(en7523_rst_map),
				     en7581_rst_ofs);
}

static unsigned long en7581_recalc_rate(struct clk_hw *hw,
					unsigned long parent_rate)
{
	struct en_clk *c = container_of(hw, struct en_clk, hw);
	const struct en_clk_desc *desc = c->desc;
	struct device *dev = clk_hw_get_dev(hw);
	struct regmap *map = c->map;
	u32 val, reg, rate;
	int err;

	err = regmap_read(map, desc->base_reg, &val);
	if (err) {
		dev_dbg(dev, "Failed reading fixed clk rate %s: %d\n",
			desc->name, err);
		return 0;
	}
	rate = en7523_get_base_rate(desc, val);

	reg = desc->div_reg ? desc->div_reg : desc->base_reg;
	err = regmap_read(map, reg, &val);
	if (err) {
		dev_dbg(dev, "Failed reading fixed clk div %s: %d\n",
			desc->name, err);
		return 0;
	}

	if (desc->div_bits) {
		val >>= desc->div_shift;
		val &= (1 << desc->div_bits) - 1;

		rate = divider_recalc_rate(hw, rate, val, desc->div_table,
					   0, desc->div_bits);
	}

	return rate;
}

/*
 * Simulate rate with every divisor supported
 * 1. Search the divisor for the requested rate
 * 2. Simulate the final rate with the new divisor
 */
static unsigned long en7581_get_div_for_rate(struct clk_hw *hw,
					     unsigned long rate,
					     unsigned long parent_rate,
					     const struct en_clk_desc *desc,
					     int *div_val)
{
	*div_val = divider_get_val(rate, parent_rate, desc->div_table,
				   desc->div_bits, 0);
	if (*div_val < 0)
		return 0;

	return divider_recalc_rate(hw, parent_rate, *div_val,
				   desc->div_table, 0,
				   desc->div_bits);
}

static int en7581_get_vals_for_rate(struct clk_hw *hw,
				    const struct en_clk_desc *desc,
				    unsigned long rate,
				    u32 *base_val, u32 *div_val)
{
	struct device *dev = clk_hw_get_dev(hw);
	int tmp_base_val = 0, tmp_div_val = 0;
	unsigned long parent_rate, tmp_rate;

	if (!rate || (!desc->base_bits && !desc->div_bits))
		return -EINVAL;

	if (!desc->base_bits) {
		parent_rate = desc->base_value;

		tmp_rate = en7581_get_div_for_rate(hw, rate, parent_rate,
						   desc, &tmp_div_val);

		/* Matching clock found */
		if (tmp_rate == rate)
			goto exit;
	}

	/* Search requested rate with every matching base rate + divisor */
	for (; tmp_base_val < desc->n_base_values; tmp_base_val++) {
		parent_rate = desc->base_values[tmp_base_val];
		tmp_rate = parent_rate;

		if (desc->div_bits)
			tmp_rate = en7581_get_div_for_rate(hw, rate, parent_rate,
							   desc, &tmp_div_val);

		/* Matching clock found */
		if (tmp_rate == rate)
			break;
	}

	/* Impossible, should be validated by determine rate */
	if (tmp_base_val >= desc->n_base_values) {
		dev_dbg(dev, "Invalid rate for clock %s\n",
			desc->name);
		return -EINVAL;
	}

exit:
	*base_val = tmp_base_val;
	*div_val = tmp_div_val;

	return 0;
}

static void en7581_update_best_rate(struct clk_rate_request *req,
				    unsigned long requested_rate,
				    unsigned long tmp_rate,
				    unsigned long *best_diff)
{
	unsigned long diff;

	if (!tmp_rate || tmp_rate < req->min_rate ||
	    tmp_rate > req->max_rate)
		return;

	diff = abs_diff(requested_rate, tmp_rate);
	if (diff < *best_diff) {
		*best_diff = diff;
		req->rate = tmp_rate;
	}
}

static void en7581_find_best_rate(struct clk_hw *hw,
				  struct clk_rate_request *req,
				  const struct en_clk_desc *desc,
				  unsigned long parent_rate,
				  unsigned long requested_rate,
				  unsigned long *best_diff)
{
	struct clk_rate_request div_req = *req;
	int ret;

	if (!desc->div_bits) {
		en7581_update_best_rate(req, requested_rate, parent_rate,
					best_diff);
		return;
	}

	/* Treat each internal base rate as a fixed parent for the divider. */
	div_req.rate = clamp(requested_rate, req->min_rate, req->max_rate);
	div_req.rate = min(div_req.rate, parent_rate);
	div_req.best_parent_rate = parent_rate;
	ret = divider_determine_rate(hw, &div_req, desc->div_table,
				     desc->div_bits,
				     CLK_DIVIDER_ROUND_CLOSEST);
	if (ret)
		return;

	en7581_update_best_rate(req, requested_rate, div_req.rate, best_diff);
}

static int en7581_determine_rate(struct clk_hw *hw,
				 struct clk_rate_request *req)
{
	struct en_clk *en_clk = container_of(hw, struct en_clk, hw);
	const struct en_clk_desc *desc = en_clk->desc;
	unsigned long best_diff = ULONG_MAX;
	unsigned long rate = req->rate;
	int tmp_base_val = 0;

	if (!rate || (!desc->base_bits && !desc->div_bits))
		return -EINVAL;

	if (!desc->base_bits) {
		en7581_find_best_rate(hw, req, desc, desc->base_value,
				      rate, &best_diff);
		goto exit;
	}

	for (; tmp_base_val < desc->n_base_values; tmp_base_val++)
		en7581_find_best_rate(hw, req, desc,
				      desc->base_values[tmp_base_val],
				      rate, &best_diff);

exit:
	return best_diff == ULONG_MAX ? -EINVAL : 0;
}

static int en7581_set_rate(struct clk_hw *hw, unsigned long rate,
			   unsigned long parent_rate)
{
	struct en_clk *en_clk = container_of(hw, struct en_clk, hw);
	const struct en_clk_desc *desc = en_clk->desc;
	struct device *dev = clk_hw_get_dev(hw);
	u32 base_val, div_val, reg, val, mask;
	struct regmap *map = en_clk->map;
	int err;

	err = en7581_get_vals_for_rate(hw, en_clk->desc, rate,
				       &base_val, &div_val);
	if (err)
		return err;

	if (desc->div_bits) {
		reg = desc->div_reg ? desc->div_reg : desc->base_reg;

		mask = (BIT(desc->div_bits) - 1) << desc->div_shift;
		val = div_val << desc->div_shift;

		err = regmap_update_bits(map, reg, mask, val);
		if (err) {
			dev_dbg(dev, "Failed to update div reg for clock %s\n",
				desc->name);
			return err;
		}
	}

	if (desc->base_bits) {
		mask = (BIT(desc->base_bits) - 1) << desc->base_shift;
		val = base_val << desc->base_shift;

		err = regmap_update_bits(map, desc->base_reg, mask, val);
		if (err) {
			dev_dbg(dev, "Failed to update reg for clock %s\n",
				desc->name);
			return err;
		}
	}

	return 0;
}

static const struct clk_ops en7581_clk_ops = {
	.recalc_rate = en7581_recalc_rate,
	.determine_rate = en7581_determine_rate,
	.set_rate = en7581_set_rate,
};

static int en7581_register_clocks(struct device *dev, struct clk_hw_onecell_data *clk_data,
				  struct regmap *map, void __iomem *base)
{
	const struct en_clk_soc_data *soc_data;
	struct clk_hw *hw;
	int i;

	soc_data = device_get_match_data(dev);

	for (i = 0; i < soc_data->num_base_clocks; i++) {
		const struct en_clk_desc *desc = &soc_data->base_clks[i];
		struct clk_init_data init = {
			.ops = &en7581_clk_ops,
		};
		struct en_clk *en_clk;
		int err;

		en_clk = devm_kzalloc_obj(dev, *en_clk);
		if (!en_clk)
			return -ENOMEM;

		init.name = desc->name;
		en_clk->map = map;
		en_clk->desc = desc;
		en_clk->hw.init = &init;

		err = devm_clk_hw_register(dev, &en_clk->hw);
		if (err)
			return dev_err_probe(dev, err, "Failed to register clk %s\n",
					     desc->name);

		clk_data->hws[desc->id] = &en_clk->hw;
	}

	hw = en7523_register_pcie_clk(dev, base);
	if (IS_ERR(hw))
		return PTR_ERR(hw);

	clk_data->hws[EN7523_CLK_PCIE] = hw;

	return 0;
}

static int en7523_reset_update(struct reset_controller_dev *rcdev,
			       unsigned long id, bool assert)
{
	struct en_rst_data *rst_data = container_of(rcdev, struct en_rst_data, rcdev);
	struct en_clk_priv *priv = dev_get_drvdata(rcdev->dev);
	u32 offset = rst_data->bank_ofs[id / RST_NR_PER_BANK];
	void __iomem *addr = rst_data->base + offset;
	bool inverted = false;
	u32 val;

	guard(spinlock_irqsave)(&priv->lock);

	/* For PCIC reset logic is inverted, 0:assert 1:deassert */
	if (offset == REG_NP_SCU_PCIC)
		inverted = true;

	val = readl(addr);
	if (assert ^ inverted)
		val |= BIT(id % RST_NR_PER_BANK);
	else
		val &= ~BIT(id % RST_NR_PER_BANK);
	writel(val, addr);

	return 0;
}

static int en7523_reset_assert(struct reset_controller_dev *rcdev,
			       unsigned long id)
{
	return en7523_reset_update(rcdev, id, true);
}

static int en7523_reset_deassert(struct reset_controller_dev *rcdev,
				 unsigned long id)
{
	return en7523_reset_update(rcdev, id, false);
}

static int en7523_reset_status(struct reset_controller_dev *rcdev,
			       unsigned long id)
{
	struct en_rst_data *rst_data = container_of(rcdev, struct en_rst_data, rcdev);
	u32 offset = rst_data->bank_ofs[id / RST_NR_PER_BANK];
	void __iomem *addr = rst_data->base + offset;
	bool inverted = false;
	u32 val;

	/* For PCIC reset logic is inverted, 0:assert 1:deassert */
	if (offset == REG_NP_SCU_PCIC)
		inverted = true;

	val = readl(addr) & BIT(id % RST_NR_PER_BANK);
	return inverted ? !val : !!val;
}

static int en7523_reset_xlate(struct reset_controller_dev *rcdev,
			      const struct of_phandle_args *reset_spec)
{
	struct en_rst_data *rst_data = container_of(rcdev, struct en_rst_data, rcdev);

	if (reset_spec->args[0] >= rcdev->nr_resets)
		return -EINVAL;

	return rst_data->idx_map[reset_spec->args[0]];
}

static const struct reset_control_ops en7581_reset_ops = {
	.assert = en7523_reset_assert,
	.deassert = en7523_reset_deassert,
	.status = en7523_reset_status,
};

static int en7581_reset_register(struct device *dev, void __iomem *base,
				 const u16 *rst_map, int nr_resets,
				 const u16 *rst_reg_ofs)
{
	struct en_rst_data *rst_data;

	rst_data = devm_kzalloc_obj(dev, *rst_data);
	if (!rst_data)
		return -ENOMEM;

	rst_data->bank_ofs = rst_reg_ofs;
	rst_data->idx_map = rst_map;
	rst_data->base = base;

	rst_data->rcdev.nr_resets = nr_resets;
	rst_data->rcdev.of_xlate = en7523_reset_xlate;
	rst_data->rcdev.ops = &en7581_reset_ops;
	rst_data->rcdev.of_node = dev->of_node;
	rst_data->rcdev.of_reset_n_cells = 1;
	rst_data->rcdev.owner = THIS_MODULE;
	rst_data->rcdev.dev = dev;

	return devm_reset_controller_register(dev, &rst_data->rcdev);
}

static int en7581_serdes_phy_set_mode(struct phy *phy, enum phy_mode mode,
				      int submode)
{
	struct en_serdes_phy_instance *instance = phy_get_drvdata(phy);
	struct en_clk_priv *priv = dev_get_drvdata(phy->dev.parent);
	u32 reg, mask, sel, val;

	switch (instance->serdes_port) {
	case AIROHA_SCU_SERDES_PCIE1:
		reg = REG_NP_SCU_SSTR;
		mask = REG_PCIE_XSI0_SEL_MASK;

		if (mode != PHY_MODE_ETHERNET && mode != PHY_MODE_PCIE)
			return -EINVAL;

		if (mode == PHY_MODE_ETHERNET) {
			switch (submode) {
			case PHY_INTERFACE_MODE_USXGMII:
			case PHY_INTERFACE_MODE_10GBASER:
				sel = REG_PCIE_XSI0_SEL_XFI;
				break;
			case PHY_INTERFACE_MODE_SGMII:
			case PHY_INTERFACE_MODE_1000BASEX:
			case PHY_INTERFACE_MODE_2500BASEX:
				sel = REG_PCIE_XSI0_SEL_HSGMII;
				break;
			default:
				return -EINVAL;
			}
		} else {
			sel = REG_PCIE_XSI0_SEL_PCIE;
		}

		break;
	case AIROHA_SCU_SERDES_PCIE2:
		reg = REG_NP_SCU_SSTR;
		mask = REG_PCIE_XSI1_SEL_MASK;

		if (mode != PHY_MODE_ETHERNET && mode != PHY_MODE_PCIE)
			return -EINVAL;

		if (mode == PHY_MODE_ETHERNET) {
			switch (submode) {
			case PHY_INTERFACE_MODE_USXGMII:
			case PHY_INTERFACE_MODE_10GBASER:
				sel = REG_PCIE_XSI1_SEL_XFI;
				break;
			case PHY_INTERFACE_MODE_SGMII:
			case PHY_INTERFACE_MODE_1000BASEX:
			case PHY_INTERFACE_MODE_2500BASEX:
				sel = REG_PCIE_XSI1_SEL_HSGMII;
				break;
			default:
				return -EINVAL;
			}
		} else {
			sel = REG_PCIE_XSI1_SEL_PCIE;
		}

		break;
	case AIROHA_SCU_SERDES_USB1:
		reg = REG_NP_SCU_SSR3;
		mask = REG_SSUSB_HSGMII_SEL_MASK;

		if (mode != PHY_MODE_ETHERNET && mode != PHY_MODE_USB_DEVICE)
			return -EINVAL;

		if (mode == PHY_MODE_ETHERNET)
			sel = REG_SSUSB_HSGMII_SEL_HSGMII;
		else
			sel = REG_SSUSB_HSGMII_SEL_USB;

		break;
	case AIROHA_SCU_SERDES_USB2:
		reg = REG_NP_SCU_SSTR;
		mask = REG_USB_PCIE_SEL_MASK;

		if (mode != PHY_MODE_PCIE && mode != PHY_MODE_USB_DEVICE)
			return -EINVAL;

		if (mode == PHY_MODE_PCIE)
			sel = REG_USB_PCIE_SEL_PCIE;
		else
			sel = REG_USB_PCIE_SEL_USB;

		break;
	default:
		return -EINVAL;
	}

	guard(spinlock_irqsave)(&priv->lock);

	val = readl(priv->base + reg);
	val &= ~mask;
	val |= sel;
	writel(val, priv->base + reg);

	return 0;
}

static const struct phy_ops en7581_serdes_phy_ops = {
	.set_mode	= en7581_serdes_phy_set_mode,
	.owner		= THIS_MODULE,
};

static struct phy *en7581_serdes_phy_xlate(struct device *dev,
					   const struct of_phandle_args *args)
{
	struct en_clk_priv *priv = dev_get_drvdata(dev);
	struct en_serdes_phy_instance *instance;
	unsigned int serdes_port;

	if (args->args_count != 1) {
		dev_err(dev, "invalid number of cells in 'phy' property\n");
		return ERR_PTR(-EINVAL);
	}

	serdes_port = args->args[0];
	if (serdes_port >= EN_SERDES_PHY_NUM) {
		dev_err(dev, "invalid serdes port: %d\n", serdes_port);
		return ERR_PTR(-EINVAL);
	}

	instance = priv->serdes_phys[serdes_port];
	if (!instance) {
		dev_err(dev, "failed to find appropriate serdes phy\n");
		return ERR_PTR(-EINVAL);
	}

	return instance->phy;
}

static int en7581_serdes_phy_register(struct device *dev)
{
	struct en_clk_priv *priv = dev_get_drvdata(dev);
	struct phy_provider *phy_provider;
	int i;

	for (i = 0; i < EN_SERDES_PHY_NUM; i++) {
		struct en_serdes_phy_instance *instance;

		instance = devm_kzalloc_obj(dev, *instance);
		if (!instance)
			return -ENOMEM;

		instance->phy = devm_phy_create(dev, NULL,
						&en7581_serdes_phy_ops);
		if (IS_ERR(instance->phy))
			return dev_err_probe(dev, PTR_ERR(instance->phy), "failed to create phy\n");

		instance->serdes_port = i;
		priv->serdes_phys[i] = instance;

		phy_set_drvdata(instance->phy, instance);
	}

	phy_provider = devm_of_phy_provider_register(dev, en7581_serdes_phy_xlate);

	return PTR_ERR_OR_ZERO(phy_provider);
}

static int en7581_clk_hw_init(struct platform_device *pdev,
			      struct clk_hw_onecell_data *clk_data)
{
	struct en_clk_priv *priv = platform_get_drvdata(pdev);
	struct regmap *map;
	void __iomem *base;
	u32 val;
	int ret;

	map = syscon_regmap_lookup_by_compatible("airoha,en7581-chip-scu");
	if (IS_ERR(map))
		return PTR_ERR(map);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	priv->base = base;

	ret = en7581_register_clocks(&pdev->dev, clk_data, map, base);
	if (ret)
		return ret;

	val = readl(base + REG_NP_SCU_SSTR);
	val &= ~(REG_PCIE_XSI0_SEL_MASK | REG_PCIE_XSI1_SEL_MASK);
	writel(val, base + REG_NP_SCU_SSTR);
	val = readl(base + REG_NP_SCU_PCIC);
	writel(val | 3, base + REG_NP_SCU_PCIC);

	val = readl(base + REG_RST_CTRL1);
	val |= REG_PCIE_HB_RST;
	writel(val, base + REG_RST_CTRL1);
	val &= ~REG_PCIE_HB_RST;
	writel(val, base + REG_RST_CTRL1);

	ret = en7581_reset_register(&pdev->dev, base, en7581_rst_map,
				    ARRAY_SIZE(en7581_rst_map), en7581_rst_ofs);
	if (ret)
		return ret;

	return en7581_serdes_phy_register(&pdev->dev);
}

static int an7583_register_clocks(struct platform_device *pdev,
				  struct clk_hw_onecell_data *clk_data)
{
	struct en_clk_priv *priv = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	struct regmap *map;

	map = syscon_regmap_lookup_by_phandle(dev->of_node, "airoha,chip-scu");
	if (IS_ERR(map))
		return PTR_ERR(map);

	priv->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);

	return en7581_register_clocks(dev, clk_data, map, priv->base);
}

static int an7583_clk_hw_init(struct platform_device *pdev,
			      struct clk_hw_onecell_data *clk_data)
{
	struct en_clk_priv *priv = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	u32 val;
	int ret;

	ret = an7583_register_clocks(pdev, clk_data);
	if (ret)
		return ret;

	val = readl(priv->base + REG_RST_CTRL1);
	val |= REG_PCIE_HB_RST;
	writel(val, priv->base + REG_RST_CTRL1);
	val &= ~REG_PCIE_HB_RST;
	writel(val, priv->base + REG_RST_CTRL1);

	ret = en7581_reset_register(dev, priv->base, an7583_rst_map,
				    ARRAY_SIZE(an7583_rst_map),
				    en7581_rst_ofs);
	if (ret)
		return ret;

	return en7581_serdes_phy_register(dev);
}

static int an7589_clk_hw_init(struct platform_device *pdev,
			      struct clk_hw_onecell_data *clk_data)
{
	struct en_clk_priv *priv = platform_get_drvdata(pdev);
	struct device *dev = &pdev->dev;
	int ret;

	ret = an7583_register_clocks(pdev, clk_data);
	if (ret)
		return ret;

	clk_data->hws[EN7523_CLK_GSW] = ERR_PTR(-ENOENT);

	return en7581_reset_register(dev, priv->base, an7589_rst_map,
				     ARRAY_SIZE(an7589_rst_map),
				     an7589_rst_ofs);
}

static enum en_hir get_hw_id(void __iomem *np_base)
{
	u32 val = FIELD_GET(REG_HIR_MASK, readl(np_base + REG_HIR));

	if (val < HIR_MAX)
		return (enum en_hir)val;

	pr_warn("Unable to determine EcoNet SoC\n");

	return HIR_UNKNOWN;
}

static void en751221_try_register_clk(struct device *dev, int key,
				      struct clk_hw_onecell_data *clk_data,
				      const char *name, u32 rate)
{
	struct clk_hw *hw;

	if (WARN_ON_ONCE(key >= EN751221_MAX_CLKS))
		return;

	hw = devm_clk_hw_register_fixed_rate(dev, name, NULL, 0, rate);
	if (IS_ERR(hw))
		dev_err(dev, "Failed to register clk %s: %pe\n", name, hw);
	else
		clk_data->hws[key] = hw;
}

static void en751221_register_clocks(struct device *dev,
				     struct clk_hw_onecell_data *clk_data,
				     struct regmap *map, void __iomem *np_base)
{
	enum en_hir hid = get_hw_id(np_base);
	struct clk_hw *hw;
	u32 rate;
	u32 div;
	int err;

	/* PCI */
	hw = en7523_register_pcie_clk(dev, np_base);
	if (!IS_ERR(hw))
		clk_data->hws[EN751221_CLK_PCIE] = hw;

	/* SPI */
	rate = EN751221_SPI_BASE;
	if (hid == HIR_EN7526C)
		rate = EN751221_SPI_BASE_EN7526C;

	err = regmap_read(map, EN751221_REG_SPI_DIV, &div);
	if (err) {
		pr_err("Failed reading fixed clk div %s: %d\n",
		       "spi", err);
	} else {
		div = FIELD_GET(EN751221_REG_SPI_DIV_MASK, div) * 2;
		if (!div)
			div = EN751221_SPI_DIV_DEFAULT;

		en751221_try_register_clk(dev, EN751221_CLK_SPI, clk_data,
					  "spi", rate / div);
	}

	/* BUS */
	rate = FIELD_GET(EN751221_REG_BUS_MASK,
			 readl(np_base + EN751221_REG_BUS));
	rate *= 1000000;
	en751221_try_register_clk(dev, EN751221_CLK_BUS, clk_data, "bus",
				  rate);

	/* CPU */
	en751221_try_register_clk(dev, EN751221_CLK_CPU, clk_data, "cpu",
				  rate * 4);

	/* GSW */
	rate = FIELD_GET(EN751221_REG_SSR3_GSW_MASK,
			 readl(np_base + EN751221_REG_SSR3));
	en751221_try_register_clk(dev, EN751221_CLK_GSW, clk_data, "gsw",
				  gsw751221_base[rate]);
}

static int en751221_clk_hw_init(struct platform_device *pdev,
				struct clk_hw_onecell_data *clk_data)
{
	struct regmap *map;
	void __iomem *base;

	map = syscon_regmap_lookup_by_compatible("econet,en751221-chip-scu");
	if (IS_ERR(map))
		return PTR_ERR(map);

	base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(base))
		return PTR_ERR(base);

	en751221_register_clocks(&pdev->dev, clk_data, map, base);

	return en7581_reset_register(&pdev->dev, base, en751221_rst_map,
				     ARRAY_SIZE(en751221_rst_map),
				     en751221_rst_ofs);
}

static int en7523_clk_probe(struct platform_device *pdev)
{
	const struct en_clk_soc_data *soc_data;
	struct clk_hw_onecell_data *clk_data;
	struct en_clk_priv *priv;
	int r;

	soc_data = device_get_match_data(&pdev->dev);

	priv = devm_kzalloc_obj(&pdev->dev, *priv);
	if (!priv)
		return -ENOMEM;

	spin_lock_init(&priv->lock);

	clk_data = devm_kzalloc_flex(&pdev->dev, *clk_data, hws,
				     soc_data->num_clocks);
	if (!clk_data)
		return -ENOMEM;

	platform_set_drvdata(pdev, priv);

	clk_data->num = soc_data->num_clocks;
	r = soc_data->hw_init(pdev, clk_data);
	if (r)
		return r;

	r = devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_onecell_get,
					clk_data);
	if (r)
		return r;

	return devm_of_platform_populate(&pdev->dev);
}

static const struct en_clk_soc_data en7523_data = {
	.num_clocks = ARRAY_SIZE(en7523_base_clks) + 1,
	.pcie_ops = {
		.is_enabled = en7523_pci_is_enabled,
		.prepare = en7523_pci_prepare,
		.unprepare = en7523_pci_unprepare,
	},
	.hw_init = en7523_clk_hw_init,
	.pci_unprepare = __en7523_pci_unprepare,
};

static const struct en_clk_soc_data en7581_data = {
	/* We increment num_clocks by 1 to account for additional PCIe clock */
	.num_clocks = ARRAY_SIZE(en7581_base_clks) + 1,
	.base_clks = en7581_base_clks,
	.num_base_clocks = ARRAY_SIZE(en7581_base_clks),
	.pcie_ops = {
		.is_enabled = en7581_pci_is_enabled,
		.enable = en7581_pci_enable,
		.disable = en7581_pci_disable,
	},
	.hw_init = en7581_clk_hw_init,
};

static const struct en_clk_soc_data an7583_data = {
	/* We increment num_clocks by 1 to account for additional PCIe clock */
	.num_clocks = ARRAY_SIZE(an7583_base_clks) + 1,
	.base_clks = an7583_base_clks,
	.num_base_clocks = ARRAY_SIZE(an7583_base_clks),
	.pcie_ops = {
		.is_enabled = en7581_pci_is_enabled,
		.enable = en7581_pci_enable,
		.disable = en7581_pci_disable,
	},
	.hw_init = an7583_clk_hw_init,
};

static const struct en_clk_soc_data an7589_data = {
	.base_clks = an7589_base_clks,
	.num_base_clocks = ARRAY_SIZE(an7589_base_clks),
	/*
	 * The clock IDs index the array. The GSW ID has no descriptor, so
	 * the array size follows from the highest ID.
	 */
	.num_clocks = AN7589_CLK_MDIO2 + 1,
	.pcie_ops = {
		.is_enabled = en7581_pci_is_enabled,
		.enable = en7581_pci_enable,
		.disable = en7581_pci_disable,
	},
	.hw_init = an7589_clk_hw_init,
};

static const struct en_clk_soc_data en751221_data = {
	.num_clocks = EN751221_MAX_CLKS,
	.pcie_ops = {
		.is_enabled = en7523_pci_is_enabled,
		.prepare = en7523_pci_prepare,
		.unprepare = en7523_pci_unprepare,
	},
	.hw_init = en751221_clk_hw_init,
	.pci_unprepare = __en7523_pci_unprepare,
};

static const struct of_device_id of_match_clk_en7523[] = {
	{ .compatible = "airoha,en7523-scu", .data = &en7523_data },
	{ .compatible = "airoha,en7581-scu", .data = &en7581_data },
	{ .compatible = "airoha,an7583-scu", .data = &an7583_data },
	{ .compatible = "airoha,an7589-scu", .data = &an7589_data },
	{ .compatible = "econet,en751221-scu", .data = &en751221_data },
	{ /* sentinel */ }
};

static struct platform_driver clk_en7523_drv = {
	.probe = en7523_clk_probe,
	.driver = {
		.name = "clk-en7523",
		.of_match_table = of_match_clk_en7523,
		.suppress_bind_attrs = true,
	},
};

static int __init clk_en7523_init(void)
{
	return platform_driver_register(&clk_en7523_drv);
}

arch_initcall(clk_en7523_init);
