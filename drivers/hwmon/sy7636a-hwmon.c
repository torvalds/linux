// SPDX-License-Identifier: GPL-2.0+
/*
 * Functions to access SY3686A power management chip temperature
 *
 * Copyright (C) 2021 reMarkable AS - http://www.remarkable.com/
 *
 * Authors: Lars Ivar Miljeteig <lars.ivar.miljeteig@remarkable.com>
 *          Alistair Francis <alistair@alistair23.me>
 */

#include <linux/auxiliary_bus.h>
#include <linux/bits.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/module.h>
#include <linux/regmap.h>

#define SY7636A_REG_FAULT_FLAG		0x07
#define SY7636A_FAULT_FLAG_PG		BIT(0)

static int sy7636a_read(struct device *dev, enum hwmon_sensor_types type,
			u32 attr, int channel, long *temp)
{
	struct regmap *regmap = dev_get_drvdata(dev);
	u8 buf[2];
	int ret;

	/*
	 * The thermistor is sampled while ON_OFF is set, but the first sample
	 * is only ready after the ADC sampling and conversion time (ADC_SPL +
	 * ADC_DEL in the datasheet); until then it holds its reset value, 0.
	 * PG is only set once all rails are up, after the first sample, so
	 * read it in the same transfer and report the temperature only while
	 * it is set.
	 *
	 * With ON_OFF set but PG low (rails still ramping up, or a fault), no
	 * temperature is reported even if one may be available. That is
	 * accepted: the display driver reads the temperature only while it
	 * holds the rails on, after power good.
	 */
	ret = regmap_bulk_read(regmap, SY7636A_REG_FAULT_FLAG, buf, sizeof(buf));
	if (ret)
		return ret;

	if (!(buf[0] & SY7636A_FAULT_FLAG_PG))
		return -ENODATA;

	*temp = (s8)buf[1] * 1000;

	return 0;
}

static umode_t sy7636a_is_visible(const void *data,
				  enum hwmon_sensor_types type,
				  u32 attr, int channel)
{
	if (type != hwmon_temp)
		return 0;

	if (attr != hwmon_temp_input)
		return 0;

	return 0444;
}

static const struct hwmon_ops sy7636a_hwmon_ops = {
	.is_visible = sy7636a_is_visible,
	.read = sy7636a_read,
};

static const struct hwmon_channel_info * const sy7636a_info[] = {
	HWMON_CHANNEL_INFO(chip, HWMON_C_REGISTER_TZ),
	HWMON_CHANNEL_INFO(temp, HWMON_T_INPUT),
	NULL
};

static const struct hwmon_chip_info sy7636a_chip_info = {
	.ops = &sy7636a_hwmon_ops,
	.info = sy7636a_info,
};

static int sy7636a_sensor_probe(struct auxiliary_device *adev,
				const struct auxiliary_device_id *id)
{
	struct regmap *regmap = dev_get_regmap(adev->dev.parent, NULL);
	struct device *hwmon_dev;
	int err;

	if (!regmap)
		return -ENODEV;

	hwmon_dev = devm_hwmon_device_register_with_info(&adev->dev,
							 "sy7636a_temperature", regmap,
							 &sy7636a_chip_info, NULL);

	if (IS_ERR(hwmon_dev)) {
		err = PTR_ERR(hwmon_dev);
		dev_err(&adev->dev, "Unable to register hwmon device, returned %d\n", err);
		return err;
	}

	return 0;
}

static const struct auxiliary_device_id sy7636a_sensor_ids[] = {
	{ .name = "sy7636a_regulator.hwmon" },
	{ }
};
MODULE_DEVICE_TABLE(auxiliary, sy7636a_sensor_ids);

static struct auxiliary_driver sy7636a_sensor_driver = {
	.probe = sy7636a_sensor_probe,
	.id_table = sy7636a_sensor_ids,
};
module_auxiliary_driver(sy7636a_sensor_driver);

MODULE_DESCRIPTION("SY7636A sensor driver");
MODULE_LICENSE("GPL");
