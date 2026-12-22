// SPDX-License-Identifier: GPL-2.0
/*
 * Hardware monitoring driver for Richtek RTQ2886B
 *
 * Copyright (C) 2026 Richtek Technology Corp.
 */

#include <linux/errno.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include "pmbus.h"

#define RTQ2886B_PMBUS_VOUT_MIN	0x2B
#define RTQ2886B_ONOFF_DEFAULT	0x1E
#define RTQ2886B_N_VOLTS	65535
#define RTQ2886B_STEP_UV	(1000000 / 1024)

#if IS_ENABLED(CONFIG_SENSORS_RTQ2886B_REGULATOR)
static const struct regulator_desc rtq2886b_reg_desc[] = {
	PMBUS_REGULATOR_STEP_ONE("regulator", RTQ2886B_N_VOLTS, RTQ2886B_STEP_UV, 0),
};
#endif

static int rtq2886b_read_word_data(struct i2c_client *i2c, int page, int phase, int reg)
{
	switch (reg) {
	case PMBUS_MFR_VOUT_MIN:
		/*
		 * RTQ2886B does not implement PMBUS_MFR_VOUT_MIN.
		 * Vendor command 0x2b reports the minimum supported
		 * output voltage capability of the device.
		 */
		return pmbus_read_word_data(i2c, page, phase, RTQ2886B_PMBUS_VOUT_MIN);
	case PMBUS_MFR_VOUT_MAX:
		/*
		 * RTQ2886B does not implement PMBUS_MFR_VOUT_MAX.
		 * PMBUS_VOUT_MAX reports the maximum supported
		 * output voltage capability of the device.
		 */
		return pmbus_read_word_data(i2c, page, phase, PMBUS_VOUT_MAX);
	default:
		return -ENODATA;
	}
}

static struct pmbus_driver_info rtq2886b_info = {
	.pages = 1,
	.format[PSC_VOLTAGE_IN] = linear,
	.format[PSC_VOLTAGE_OUT] = linear,
	.format[PSC_CURRENT_OUT] = linear,
	.format[PSC_POWER] = linear,
	.format[PSC_TEMPERATURE] = linear,
	.func[0] = PMBUS_HAVE_VIN | PMBUS_HAVE_VOUT | PMBUS_HAVE_IOUT | PMBUS_HAVE_POUT |
		   PMBUS_HAVE_TEMP | PMBUS_HAVE_STATUS_VOUT | PMBUS_HAVE_STATUS_IOUT |
		   PMBUS_HAVE_STATUS_INPUT | PMBUS_HAVE_STATUS_TEMP,
	.read_word_data = rtq2886b_read_word_data,
#if IS_ENABLED(CONFIG_SENSORS_RTQ2886B_REGULATOR)
	.num_regulators = ARRAY_SIZE(rtq2886b_reg_desc),
	.reg_desc = rtq2886b_reg_desc,
#endif
	.have_pmbus_revision = true,
	.pmbus_revision = PMBUS_REV_14,
};

static int rtq2886b_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	int ret;

	if (!i2c_check_functionality(i2c->adapter, I2C_FUNC_SMBUS_PEC))
		return dev_err_probe(dev, -ENODEV, "SMBus PEC support is required\n");

	/*
	 * RTQ2886B enables PEC by default after power-up. Enable PEC on the
	 * host side before programming PMBUS_ON_OFF_CONFIG, otherwise the
	 * write transaction will be rejected by the device.
	 */
	i2c->flags |= I2C_CLIENT_PEC;

	/*
	 * The device powers up with PMBUS_ON_OFF_CONFIG configured for
	 * hardware control. Configure it for PMBus-controlled operation
	 * to allow regulator output enable/disable management.
	 */
	ret = i2c_smbus_write_byte_data(i2c, PMBUS_ON_OFF_CONFIG, RTQ2886B_ONOFF_DEFAULT);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to configure device\n");

	return pmbus_do_probe(i2c, &rtq2886b_info);
}

static const struct i2c_device_id rtq2886b_id[] = {
	{ .name = "rtq2886b" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, rtq2886b_id);

static const struct of_device_id rtq2886b_of_match[] = {
	{ .compatible = "richtek,rtq2886b" },
	{ }
};
MODULE_DEVICE_TABLE(of, rtq2886b_of_match);

static struct i2c_driver rtq2886b_driver = {
	.driver = {
		.name = "rtq2886b",
		.of_match_table = rtq2886b_of_match,
	},
	.probe = rtq2886b_probe,
	.id_table = rtq2886b_id,
};
module_i2c_driver(rtq2886b_driver);

MODULE_AUTHOR("ChiYuan Huang <cy_huang@richtek.com>");
MODULE_DESCRIPTION("PMBus driver for Richtek RTQ2886B");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("PMBUS");
