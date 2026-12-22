// SPDX-License-Identifier: GPL-2.0
//
// Copyright (c) 2024 MediaTek Inc.
// Copyright (c) 2025 Collabora Ltd
//                    AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/devm-helpers.h>
#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/spmi.h>

#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/regulator/mt6373-regulator.h>
#include <linux/regulator/of_regulator.h>

#define MT6373_REGULATOR_MODE_NORMAL	0
#define MT6373_REGULATOR_MODE_FCCM	1
#define MT6373_REGULATOR_MODE_LP	2

#define EN_SET_OFFSET			0x1
#define EN_CLR_OFFSET			0x2

#define OC_IRQ_ENABLE_DELAY_MS		10

/* Unlock key for mode setting */
#define MT6373_BUCK_TOP_UNLOCK_KEY	0x5543

enum {
	MT6373_ID_VBUCK0,
	MT6373_ID_VBUCK1,
	MT6373_ID_VBUCK2,
	MT6373_ID_VBUCK3,
	MT6373_ID_VBUCK4,
	MT6373_ID_VBUCK5,
	MT6373_ID_VBUCK6,
	MT6373_ID_VBUCK7,
	MT6373_ID_VBUCK8,
	MT6373_ID_VBUCK9,
	MT6373_ID_VANT18,
	MT6373_ID_VAUD18,
	MT6373_ID_VAUX18,
	MT6373_ID_VCN18IO,
	MT6373_ID_VCN33_1,
	MT6373_ID_VCN33_2,
	MT6373_ID_VCN33_3,
	MT6373_ID_VEFUSE,
	MT6373_ID_VFP,
	MT6373_ID_VIBR,
	MT6373_ID_VIO28,
	MT6373_ID_VMC,
	MT6373_ID_VMCH,
	MT6373_ID_VRF09_AIF,
	MT6373_ID_VRF12_AIF,
	MT6373_ID_VRF13_AIF,
	MT6373_ID_VRF18_AIF,
	MT6373_ID_VRFIO18_AIF,
	MT6373_ID_VSRAM_DIGRF_AIF,
	MT6373_ID_VTP,
	MT6373_ID_VUSB,
};

/**
 * struct mt6373_regulator_info - MT6373 regulators information
 * @desc: Regulator description structure
 * @irq_desc: Regulator irq helper description structure
 * @lp_mode_reg: Low Power mode register (normal/idle)
 * @lp_mode_mask: Low Power mode regulator mask
 * @modeset_reg: AUTO/PWM mode register
 * @modeset_mask: AUTO/PWM regulator mask
 * @hwirq: PMIC-Internal HW Interrupt for overcurrent event
 * @virq: Mapped Interrupt for overcurrent event
 */
struct mt6373_regulator_info {
	struct regulator_desc desc;
	struct regulator_irq_desc irq_desc;
	u16 lp_mode_reg;
	u16 lp_mode_mask;
	u16 modeset_reg;
	u16 modeset_mask;
	u8 hwirq;
	int virq;
};

#define MT6373_BUCK(match, vreg, min, max, step, en_reg, lp_reg,	\
		    mset_reg, ocp_intn)					\
[MT6373_ID_##vreg] = {							\
	.desc = {							\
		.name = match,						\
		.supply_name = "vsys-"match,				\
		.of_match = of_match_ptr(match),			\
		.ops = &mt6373_vreg_setclr_ops,				\
		.type = REGULATOR_VOLTAGE,				\
		.id = MT6373_ID_##vreg,					\
		.owner = THIS_MODULE,					\
		.n_voltages = (max - min) / step + 1,			\
		.min_uV = min,						\
		.uV_step = step,					\
		.enable_reg = en_reg,					\
		.enable_mask = BIT(MT6373_PMIC_RG_BUCK_##vreg##_EN_BIT),\
		.vsel_reg = MT6373_PMIC_RG_BUCK_##vreg##_VOSEL_ADDR,	\
		.vsel_mask = MT6373_PMIC_RG_BUCK_VOSEL_MASK,		\
		.of_map_mode = mt6373_map_mode,				\
	},								\
	.irq_desc = {							\
		.name = "mt6373-overcurr-"match,			\
		.map_event = regulator_irq_map_event_simple,		\
		.irq_off_ms = OC_IRQ_ENABLE_DELAY_MS,			\
		.skip_off = true,					\
	},								\
	.lp_mode_reg = lp_reg,						\
	.lp_mode_mask = BIT(MT6373_PMIC_RG_BUCK_##vreg##_LP_BIT),	\
	.modeset_reg = mset_reg,					\
	.modeset_mask = BIT(MT6373_PMIC_RG_##vreg##_FCCM_BIT),		\
	.hwirq = ocp_intn,						\
}


#define MT6373_LDO_L(match, vreg, in_sup, min, max, step, ocp_intn)	\
[MT6373_ID_##vreg] = {							\
	.desc = {							\
		.name = match,						\
		.supply_name = in_sup,					\
		.of_match = of_match_ptr(match),			\
		.ops = &mt6373_ldo_linear_ops,				\
		.type = REGULATOR_VOLTAGE,				\
		.id = MT6373_ID_##vreg,					\
		.owner = THIS_MODULE,					\
		.n_voltages = (max - min) / step + 1,			\
		.min_uV = min,						\
		.uV_step = step,					\
		.enable_reg = MT6373_PMIC_RG_LDO_##vreg##_ADDR,		\
		.enable_mask = BIT(0),					\
		.vsel_reg = MT6373_PMIC_RG_##vreg##_VOSEL_ADDR,		\
		.vsel_mask = MT6373_PMIC_RG_##vreg##_VOSEL_MASK,	\
		.of_map_mode = mt6373_map_mode,				\
	},								\
	.irq_desc = {							\
		.name = "mt6373-"match,					\
		.map_event = regulator_irq_map_event_simple,		\
		.irq_off_ms = OC_IRQ_ENABLE_DELAY_MS,			\
		.skip_off = true,					\
	},								\
	.lp_mode_reg = MT6373_PMIC_RG_LDO_##vreg##_ADDR,		\
	.lp_mode_mask = BIT(1),						\
	.hwirq = ocp_intn,						\
}

#define MT6373_LDO_VT_OPS(match, vreg, in_sup, vops, vrnum, ocp_intn)	\
[MT6373_ID_##vreg] = {							\
	.desc = {							\
		.name = match,						\
		.supply_name = in_sup,					\
		.of_match = of_match_ptr(match),			\
		.ops = &vops,						\
		.type = REGULATOR_VOLTAGE,				\
		.id = MT6373_ID_##vreg,					\
		.owner = THIS_MODULE,					\
		.n_voltages = ARRAY_SIZE(ldo_volt_ranges##vrnum) * 11,	\
		.linear_ranges = ldo_volt_ranges##vrnum,		\
		.n_linear_ranges = ARRAY_SIZE(ldo_volt_ranges##vrnum),	\
		.linear_range_selectors_bitfield = ldos_cal_selectors,	\
		.enable_reg = MT6373_PMIC_RG_LDO_##vreg##_ADDR,		\
		.enable_mask = BIT(0),					\
		.vsel_reg = MT6373_PMIC_RG_##vreg##_VOCAL_ADDR,		\
		.vsel_mask = MT6373_PMIC_RG_LDO_VT_VOCALSEL_MASK,	\
		.vsel_range_reg = MT6373_PMIC_RG_##vreg##_VOSEL_ADDR,	\
		.vsel_range_mask = MT6373_PMIC_RG_LDO_VT_VOCALSEL_MASK,	\
		.of_map_mode = mt6373_map_mode,				\
	},								\
	.irq_desc = {							\
		.name = "mt6373-"match,					\
		.map_event = regulator_irq_map_event_simple,		\
		.irq_off_ms = OC_IRQ_ENABLE_DELAY_MS,			\
		.skip_off = true,					\
	},								\
	.lp_mode_reg = MT6373_PMIC_RG_LDO_##vreg##_ADDR,		\
	.lp_mode_mask = BIT(1),						\
	.hwirq = ocp_intn,						\
}

#define MT6373_LDO_VT(match, vreg, inp, vrnum, ocp_intn)		\
	MT6373_LDO_VT_OPS(match, vreg, inp, mt6373_ldo_vtable_ops,	\
			  vrnum, ocp_intn)

#define MT6373_LDO_EI(match, vreg, inp, vrnum, ocp_intn)		\
	MT6373_LDO_VT_OPS(match, vreg, inp, mt6373_vmch_eint_ops,	\
			  vrnum, ocp_intn)

static DEFINE_MUTEX(mt6373_buck_top_lock);

static const unsigned int ldos_cal_selectors[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
};

static const struct linear_range ldo_volt_ranges1[] = {
	REGULATOR_LINEAR_RANGE(1200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1500000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3400000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3500000, 0, 10, 10000)
};

static const struct linear_range ldo_volt_ranges2[] = {
	REGULATOR_LINEAR_RANGE(1800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2400000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2500000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2600000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3300000, 0, 10, 10000)
};

static const struct linear_range ldo_volt_ranges3[] = {
	REGULATOR_LINEAR_RANGE(600000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1400000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1500000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1600000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2100000, 0, 10, 10000)
};

static const struct linear_range ldo_volt_ranges4[] = {
	REGULATOR_LINEAR_RANGE(1200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1500000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2500000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2600000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2700000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2800000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(2900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3300000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3400000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(3500000, 0, 10, 10000)
};

static const struct linear_range ldo_volt_ranges5[] = {
	REGULATOR_LINEAR_RANGE(900000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1000000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1100000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1200000, 0, 10, 10000),
	REGULATOR_LINEAR_RANGE(1300000, 0, 10, 10000),
};

static int mt6373_vreg_enable_setclr(struct regulator_dev *rdev)
{
	return regmap_write(rdev->regmap, rdev->desc->enable_reg + EN_SET_OFFSET,
			    rdev->desc->enable_mask);
}

static int mt6373_vreg_disable_setclr(struct regulator_dev *rdev)
{
	return regmap_write(rdev->regmap, rdev->desc->enable_reg + EN_CLR_OFFSET,
			    rdev->desc->enable_mask);
}

static inline unsigned int mt6373_map_mode(unsigned int mode)
{
	switch (mode) {
	case MT6373_REGULATOR_MODE_NORMAL:
		return REGULATOR_MODE_NORMAL;
	case MT6373_REGULATOR_MODE_FCCM:
		return REGULATOR_MODE_FAST;
	case MT6373_REGULATOR_MODE_LP:
		return REGULATOR_MODE_IDLE;
	default:
		return REGULATOR_MODE_INVALID;
	}
}

static int mt6373_vmch_eint_enable(struct regulator_dev *rdev)
{
	const struct regulator_desc *rdesc = rdev->desc;
	int ret;

	/*
	 * Some early MT6373 PMIC revisions set the VMCH EINT polarity bit to
	 * zero (low) as register defaults and this is inconsistent with the
	 * default polarity of all of the other regulators supporting eint,
	 * which always set as one (high): since this is used internally for
	 * both detection and auto low power mode, and since this is always
	 * used for a (micro)SD slot as per datasheet recommendation, it is
	 * safe to force the EINT polarity high here for VMCH.
	 */
	ret = regmap_set_bits(rdev->regmap,
			      MT6373_PMIC_RG_LDO_VMCH_EINT_ADDR,
			      MT6373_PMIC_RG_LDO_VMCH_EINT_POL_BIT);
	if (ret)
		return ret;

	ret = regmap_set_bits(rdev->regmap,
			      MT6373_PMIC_RG_LDO_VMCH_ADDR,
			      rdesc->enable_mask);
	if (ret)
		return ret;

	return regmap_set_bits(rdev->regmap, rdesc->enable_reg, rdesc->enable_mask);
}

static int mt6373_vmch_eint_disable(struct regulator_dev *rdev)
{
	const struct regulator_desc *rdesc = rdev->desc;
	int ret;

	ret = regmap_clear_bits(rdev->regmap,
				MT6373_PMIC_RG_LDO_VMCH_ADDR,
				rdesc->enable_mask);
	if (ret)
		return ret;

	/* Wait for VMCH discharging */
	usleep_range(1500, 1600);

	return regmap_clear_bits(rdev->regmap, rdesc->enable_reg, rdesc->enable_mask);
}

static unsigned int mt6373_regulator_get_mode(struct regulator_dev *rdev)
{
	struct mt6373_regulator_info *info = rdev_get_drvdata(rdev);
	unsigned int val;
	int ret;

	if (info->modeset_reg) {
		ret = regmap_read(rdev->regmap, info->modeset_reg, &val);
		if (ret) {
			dev_err(&rdev->dev, "Failed to get mt6373 mode: %d\n", ret);
			return ret;
		}

		if (val & info->modeset_mask)
			return REGULATOR_MODE_FAST;
	} else {
		val = 0;
	};

	ret = regmap_read(rdev->regmap, info->lp_mode_reg, &val);
	val &= info->lp_mode_mask;
	if (ret) {
		dev_err(&rdev->dev, "Failed to get lp mode: %d\n", ret);
		return ret;
	}

	if (val)
		return REGULATOR_MODE_IDLE;
	else
		return REGULATOR_MODE_NORMAL;
}

static int mt6373_buck_unlock(struct regmap *map, bool unlock)
{
	u16 buf = unlock ? MT6373_BUCK_TOP_UNLOCK_KEY : 0;

	return regmap_bulk_write(map, MT6373_BUCK_TOP_KEY_PROT_LO, &buf, 2);
}

static int mt6373_buck_write_secure(struct regmap *map, u16 reg, u16 mask, u16 val)
{
	int ret;

	guard(mutex)(&mt6373_buck_top_lock);

	ret = mt6373_buck_unlock(map, true);
	if (ret)
		return ret;

	ret = regmap_update_bits(map, reg, mask, val);

	mt6373_buck_unlock(map, false);
	return ret;
}

static int mt6373_regulator_set_mode(struct regulator_dev *rdev,
				     unsigned int mode)
{
	struct mt6373_regulator_info *info = rdev_get_drvdata(rdev);
	struct regmap *regmap = rdev->regmap;
	int prev_mode, ret;

	if (!info->modeset_reg && mode == REGULATOR_MODE_FAST)
		return -EOPNOTSUPP;

	prev_mode = mt6373_regulator_get_mode(rdev);
	if (prev_mode < 0)
		return prev_mode;

	switch (mode) {
	case REGULATOR_MODE_FAST:
		ret = mt6373_buck_write_secure(regmap, info->modeset_reg,
					       info->modeset_mask, info->modeset_mask);
		break;
	case REGULATOR_MODE_NORMAL:
		/*
		 * Switching to normal means clearing FAST and/or IDLE, which is
		 * always done at the end of this function.
		 */
		ret = 0;
		break;
	case REGULATOR_MODE_IDLE:
		ret = regmap_set_bits(regmap, info->lp_mode_reg, info->lp_mode_mask);
		break;
	default:
		ret = -EINVAL;
	}

	if (ret) {
		dev_err(&rdev->dev, "Failed to set mode %u: %d\n", mode, ret);
		return ret;
	}

	switch (prev_mode) {
	case REGULATOR_MODE_IDLE:
		/* This can happen for IDLE->FAST and IDLE->NORMAL */
		ret = regmap_clear_bits(regmap, info->lp_mode_reg, info->lp_mode_mask);
		if (ret == 0)
			usleep_range(100, 200);
		break;
	case REGULATOR_MODE_FAST:
		/* ...and this can happen for FAST->IDLE and FAST->NORMAL */
		ret = mt6373_buck_write_secure(regmap, info->modeset_reg, info->modeset_mask, 0);
		break;
	default:
		break;
	}

	return 0;
}

static int mt6373_set_ocp(struct regulator_dev *rdev, int lim, int severity, bool enable)
{
	struct mt6373_regulator_info *info = rdev_get_drvdata(rdev);

	/* MT6373 supports only enabling protection and does not support limits */
	if (lim || severity != REGULATOR_SEVERITY_PROT || !enable)
		return -EOPNOTSUPP;

	/* If there is no OCP interrupt, there's nothing to set */
	if (info->virq <= 0)
		return -EINVAL;

	/* Enable IRQ so that the OCP event can be propagated */
	enable_irq(info->virq);

	return 0;
}

static const struct regulator_ops mt6373_vreg_setclr_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.enable = mt6373_vreg_enable_setclr,
	.disable = mt6373_vreg_disable_setclr,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = mt6373_regulator_set_mode,
	.get_mode = mt6373_regulator_get_mode,
	.set_over_current_protection = mt6373_set_ocp,
};

static const struct regulator_ops mt6373_ldo_linear_ops = {
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = mt6373_regulator_set_mode,
	.get_mode = mt6373_regulator_get_mode,
	.set_over_current_protection = mt6373_set_ocp,
};

static const struct regulator_ops mt6373_ldo_vtable_ops = {
	.list_voltage = regulator_list_voltage_pickable_linear_range,
	.map_voltage = regulator_map_voltage_pickable_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_pickable_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_pickable_regmap,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = mt6373_regulator_set_mode,
	.get_mode = mt6373_regulator_get_mode,
	.set_over_current_protection = mt6373_set_ocp,
};

static const struct regulator_ops mt6373_vmch_eint_ops = {
	.list_voltage = regulator_list_voltage_pickable_linear_range,
	.map_voltage = regulator_map_voltage_pickable_linear_range,
	.set_voltage_sel = regulator_set_voltage_sel_pickable_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_pickable_regmap,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
	.enable = mt6373_vmch_eint_enable,
	.disable = mt6373_vmch_eint_disable,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = mt6373_regulator_set_mode,
	.get_mode = mt6373_regulator_get_mode,
	.set_over_current_protection = mt6373_set_ocp,
};

/* The array is indexed by id(MT6373_ID_XXX) */
static struct mt6373_regulator_info mt6373_regulators[] = {
	MT6373_BUCK("vbuck0", VBUCK0, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_FCCM_ADDR, 0),
	MT6373_BUCK("vbuck1", VBUCK1, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_FCCM_ADDR, 1),
	MT6373_BUCK("vbuck2", VBUCK2, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_FCCM_ADDR, 2),
	MT6373_BUCK("vbuck3", VBUCK3, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_FCCM_ADDR, 3),
	MT6373_BUCK("vbuck4", VBUCK4, 0, 0, 1, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_1_FCCM_ADDR, 4),
	MT6373_BUCK("vbuck5", VBUCK5, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_1_FCCM_ADDR, 5),
	MT6373_BUCK("vbuck6", VBUCK6, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_1_FCCM_ADDR, 6),
	MT6373_BUCK("vbuck7", VBUCK7, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK0_EN_ADDR,
		    MT6373_PMIC_RG_BUCK0_LP_ADDR, MT6373_PMIC_RG_BUCK0_1_FCCM_ADDR, 7),
	MT6373_BUCK("vbuck8", VBUCK8, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK1_EN_ADDR,
		    MT6373_PMIC_RG_BUCK1_LP_ADDR, MT6373_PMIC_RG_BUCK1_FCCM_ADDR, 8),
	MT6373_BUCK("vbuck9", VBUCK9, 0, 1193750, 6250, MT6373_PMIC_RG_BUCK1_EN_ADDR,
		    MT6373_PMIC_RG_BUCK1_LP_ADDR, MT6373_PMIC_RG_BUCK1_FCCM_ADDR, 9),
	MT6373_LDO_VT("vant18", VANT18, "vs1-ldo1", 3, 28),
	MT6373_LDO_VT("vaud18", VAUD18, "vs1-ldo1", 3, 16),
	MT6373_LDO_VT("vaux18", VAUX18, "vsys-ldo2", 2, 18),
	MT6373_LDO_VT("vcn18io", VCN18IO, "vs1-ldo1", 3, 25),
	MT6373_LDO_VT("vcn33-1", VCN33_1, "vsys-ldo1", 4, 22),
	MT6373_LDO_VT("vcn33-2", VCN33_2, "vsys-ldo1", 4, 23),
	MT6373_LDO_VT("vcn33-3", VCN33_3, "vsys-ldo2", 4, 24),
	MT6373_LDO_VT("vefuse", VEFUSE, "vsys-ldo2", 1, 31),
	MT6373_LDO_VT("vfp", VFP, "vsys-ldo2", 1, 36),
	MT6373_LDO_VT("vibr", VIBR, "vsys-ldo2", 1, 34),
	MT6373_LDO_VT("vio28", VIO28, "vsys-ldo2", 1, 35),
	MT6373_LDO_VT("vmc", VMC, "vsys-ldo1", 1, 33),
	MT6373_LDO_EI("vmch", VMCH, "vsys-ldo3", 4, 32),
	MT6373_LDO_VT("vrf09-aif", VRF09_AIF, "vs3-ldo1", 3, 26),
	MT6373_LDO_VT("vrf12-aif", VRF12_AIF, "vs2-ldo1", 5, 27),
	MT6373_LDO_VT("vrf13-aif", VRF13_AIF, "vs2-ldo1", 3, 19),
	MT6373_LDO_VT("vrf18-aif", VRF18_AIF, "vs1-ldo1", 3, 20),
	MT6373_LDO_VT("vrfio18-aif", VRFIO18_AIF, "vs1-ldo1", 3, 21),
	MT6373_LDO_L("vsram-digrf-aif", VSRAM_DIGRF_AIF, "vs3-ldo1", 400000, 1193750, 6250, 29),
	MT6373_LDO_VT("vtp", VTP, "vsys-ldo2", 1, 37),
	MT6373_LDO_VT("vusb", VUSB, "vsys-ldo2", 1, 17)
};

static void mt6373_irq_remove(void *data)
{
	int *virq = data;

	irq_dispose_mapping(*virq);
}

static int mt6373_regulator_probe(struct platform_device *pdev)
{
	struct regmap_config mt6373_regmap_config = {
		.reg_bits = 16,
		.val_bits = 16,
		.max_register = 0x1f90,
		.fast_io = true,
	};
	struct device_node *interrupt_parent;
	struct regulator_config config = {};
	struct mt6373_regulator_info *info;
	struct device *dev = &pdev->dev;
	struct spmi_subdevice *sub_sdev;
	struct spmi_device *sparent;
	struct regulator_dev *rdev;
	struct irq_domain *domain;
	struct irq_fwspec fwspec;
	bool is_vbuck4_hw_ctrl;
	bool is_cw_variant;
	int i, ret;
	u32 val;

	ret = device_property_read_u32(dev, "reg", &mt6373_regmap_config.reg_base);
	if (ret)
		return ret;

	sparent = spmi_get_parent_spmi_device(dev);
	if (!sparent)
		return -ENODEV;

	sub_sdev = devm_spmi_subdevice_alloc_and_add(dev, sparent);
	if (IS_ERR(sub_sdev))
		return PTR_ERR(sub_sdev);

	config.regmap = devm_regmap_init_spmi_ext(&sub_sdev->sdev, &mt6373_regmap_config);
	if (IS_ERR(config.regmap))
		return dev_err_probe(dev, PTR_ERR(config.regmap),
				     "Cannot get regmap\n");
	config.dev = dev;
	dev_set_drvdata(dev, config.regmap);

	interrupt_parent = of_irq_find_parent(dev->of_node);
	if (!interrupt_parent)
		return -EINVAL;

	domain = irq_find_host(interrupt_parent);
	of_node_put(interrupt_parent);
	if (IS_ERR(domain))
		return PTR_ERR(domain);

	fwspec.fwnode = domain->fwnode;

	fwspec.param_count = 3;
	fwspec.param[0] = sparent->usid;
	fwspec.param[2] = IRQ_TYPE_LEVEL_HIGH;

	/*
	 * The first read may fail if the bootloader sets sleep mode: wake up
	 * this PMIC with W/R on the SPMI bus and ignore the first result.
	 */
	regmap_read(config.regmap, MT6373_PLG_CFG_ELR1, &val);

	/* Read PMIC variant information */
	ret = regmap_read(config.regmap, MT6373_PLG_CFG_ELR1, &val);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot read ID register\n");

	val = FIELD_GET(MT6373_ELR_VARIANT_MASK, val);
	is_cw_variant = (val == MT6373_ELR_VARIANT_MT6373CW);

	/* Read Reserved-SW information */
	ret = regmap_read(config.regmap, MT6373_RG_RSV_SWREG_H, &val);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot read RSV_SW register\n");

	is_vbuck4_hw_ctrl = val & MT6373_RG_RSV_SWREG_VBUCK4_HW_CTRL;

	for (i = 0; i < ARRAY_SIZE(mt6373_regulators); i++) {
		struct regulator_dev *rdev_arr[1];
		void *hrc;

		info = &mt6373_regulators[i];

		/* MT6373CW VBUCK4 constraints are different */
		if (info->desc.id == MT6373_ID_VBUCK4) {
			unsigned int vbuck4_max_uV;

			/* VBUCK4 vreg software control not allowed in hw_ctrl mode */
			if (is_vbuck4_hw_ctrl)
				continue;

			if (is_cw_variant) {
				info->desc.uV_step = 6250;
				vbuck4_max_uV = 1193750;
			} else {
				info->desc.uV_step = 13875;
				vbuck4_max_uV = 2650125;
			}
			info->desc.n_voltages = vbuck4_max_uV / info->desc.uV_step + 1;
		}

		fwspec.param[1] = info->hwirq;
		info->virq = irq_create_fwspec_mapping(&fwspec);
		if (!info->virq)
			return dev_err_probe(dev, -EINVAL,
					     "Failed to map IRQ%d\n", info->hwirq);

		ret = devm_add_action_or_reset(dev, mt6373_irq_remove, &info->virq);
		if (ret)
			return ret;

		config.driver_data = info;

		rdev = devm_regulator_register(dev, &info->desc, &config);
		if (IS_ERR(rdev))
			return dev_err_probe(dev, PTR_ERR(rdev),
					     "failed to register %s\n", info->desc.name);

		info->irq_desc.data = info;
		rdev_arr[0] = rdev;
		hrc = devm_regulator_irq_helper(&pdev->dev, &info->irq_desc,
						info->virq, IRQF_NO_AUTOEN,
						REGULATOR_ERROR_OVER_CURRENT,
						NULL, rdev_arr, 1);
		if (IS_ERR(hrc))
			return dev_err_probe(dev, PTR_ERR(hrc),
					     "Failed to register OC ISR for %s\n",
					     info->desc.name);
	}

	return 0;
}

static void mt6373_regulator_shutdown(struct platform_device *pdev)
{
	struct regmap *regmap = dev_get_drvdata(&pdev->dev);

	regmap_write(regmap, MT6373_TOP_CFG_ELR5, MT6373_TOP_CFG_ELR5_SHUTDOWN);
}

static const struct of_device_id mt6373_regulator_match[] = {
	{ .compatible = "mediatek,mt6373-regulator" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mt6373_regulator_match);

static struct platform_driver mt6373_regulator_driver = {
	.driver = {
		.name = "mt6373-regulator",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.of_match_table = mt6373_regulator_match,
	},
	.probe = mt6373_regulator_probe,
	.shutdown = mt6373_regulator_shutdown
};
module_platform_driver(mt6373_regulator_driver);

MODULE_AUTHOR("AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>");
MODULE_DESCRIPTION("MediaTek MT6373 PMIC Regulator Driver");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("SPMI");
