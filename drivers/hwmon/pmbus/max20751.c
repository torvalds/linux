// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Hardware monitoring driver for Maxim MAX20751, MAX20754
 *
 * Copyright (c) 2015 Guenter Roeck
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/init.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include "pmbus.h"

enum chips { max20751, max20754 };

static struct pmbus_driver_info max20751_info[] = {
	[max20751] = {
		.pages = 1,
		.format[PSC_VOLTAGE_IN] = linear,
		.format[PSC_VOLTAGE_OUT] = vid,
		.vrm_version[0] = vr12,
		.format[PSC_TEMPERATURE] = linear,
		.format[PSC_CURRENT_OUT] = linear,
		.format[PSC_POWER] = linear,
		.func[0] = PMBUS_HAVE_VIN | PMBUS_HAVE_VOUT |
			PMBUS_HAVE_STATUS_VOUT |
			PMBUS_HAVE_IOUT | PMBUS_HAVE_STATUS_IOUT |
			PMBUS_HAVE_TEMP | PMBUS_HAVE_STATUS_TEMP |
			PMBUS_HAVE_POUT,
	},
	[max20754] = {
		.pages = 1,
		.format[PSC_VOLTAGE_IN] = linear,
		.format[PSC_VOLTAGE_OUT] = linear,
		.format[PSC_TEMPERATURE] = linear,
		.format[PSC_CURRENT_OUT] = linear,
		.func[0] = PMBUS_HAVE_VIN | PMBUS_HAVE_STATUS_INPUT |
			PMBUS_HAVE_VOUT | PMBUS_HAVE_STATUS_VOUT |
			PMBUS_HAVE_IOUT | PMBUS_HAVE_STATUS_IOUT |
			PMBUS_HAVE_TEMP | PMBUS_HAVE_STATUS_TEMP |
			PMBUS_HAVE_TEMP2,
	},
};

static int max20751_probe(struct i2c_client *client)
{
	enum chips chip_id = (uintptr_t)i2c_get_match_data(client);

	return pmbus_do_probe(client, &max20751_info[chip_id]);
}

static const struct i2c_device_id max20751_id[] = {
	{ .name = "max20751", .driver_data = max20751 },
	{ .name = "max20754", .driver_data = max20754 },
	{ }
};

MODULE_DEVICE_TABLE(i2c, max20751_id);

static const struct of_device_id max20751_of_match[] = {
	{ .compatible = "maxim,max20751", .data = (void *)max20751 },
	{ .compatible = "maxim,max20754", .data = (void *)max20754 },
	{ },
};

MODULE_DEVICE_TABLE(of, max20751_of_match);

static struct i2c_driver max20751_driver = {
	.driver = {
		   .name = "max20751",
		   .of_match_table = of_match_ptr(max20751_of_match),
		   },
	.probe = max20751_probe,
	.id_table = max20751_id,
};

module_i2c_driver(max20751_driver);

MODULE_AUTHOR("Guenter Roeck <linux@roeck-us.net>");
MODULE_DESCRIPTION("PMBus driver for Maxim MAX20751");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("PMBUS");
