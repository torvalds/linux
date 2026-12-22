// SPDX-License-Identifier: GPL-2.0+
/*
 * Surface Fan driver for Surface System Aggregator Module. It provides access
 * to the fan's rpm through the hwmon system.
 *
 * Copyright (C) 2023 Ivor Wanders <ivor@iwanders.net>
 */

#include <linux/hwmon.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/surface_aggregator/device.h>
#include <linux/types.h>

// SSAM
SSAM_DEFINE_SYNC_REQUEST_CL_R(__ssam_fan_rpm_get, __le16, {
	.target_category = SSAM_SSH_TC_FAN,
	.command_id      = 0x01,
});

SSAM_DEFINE_SYNC_REQUEST_CL_W(__ssam_fan_min_rpm_set, __le16, {
	.target_category = SSAM_SSH_TC_FAN,
	.command_id      = 0x0b,
});

struct surface_fan {
	struct ssam_device *sdev;
	struct device *hdev;
	/*
	 * Last value successfully written through fan1_min.  The EC has no way
	 * to read the floor back; zero means no floor was requested through
	 * this attribute.
	 */
	u16 min_rpm;
	bool has_fan_min;
};

static int surface_fan_hwmon_read(struct device *dev,
				  enum hwmon_sensor_types type, u32 attr,
				  int channel, long *val)
{
	struct surface_fan *fan = dev_get_drvdata(dev);
	int ret;
	__le16 value;

	if (attr == hwmon_fan_min) {
		*val = fan->min_rpm;
		return 0;
	}

	ret = __ssam_fan_rpm_get(fan->sdev, &value);
	if (ret)
		return ret;

	*val = le16_to_cpu(value);

	return 0;
}

static int surface_fan_hwmon_write(struct device *dev,
				   enum hwmon_sensor_types type, u32 attr,
				   int channel, long val)
{
	struct surface_fan *fan = dev_get_drvdata(dev);
	__le16 value;
	int ret;

	val = clamp_val(val, 0, U16_MAX);
	value = cpu_to_le16((u16)val);
	ret = __ssam_fan_min_rpm_set(fan->sdev, &value);
	if (!ret)
		fan->min_rpm = (u16)val;
	return ret;
}

static umode_t surface_fan_hwmon_is_visible(const void *drvdata,
					    enum hwmon_sensor_types type,
					    u32 attr, int channel)
{
	const struct surface_fan *fan = drvdata;

	if (type != hwmon_fan || channel != 0)
		return 0;

	if (attr == hwmon_fan_min)
		return fan->has_fan_min ? 0644 : 0;

	return attr == hwmon_fan_input ? 0444 : 0;
}

static const struct hwmon_channel_info *const surface_fan_info[] = {
	HWMON_CHANNEL_INFO(fan, HWMON_F_INPUT | HWMON_F_MIN),
	NULL
};

static const struct hwmon_ops surface_fan_hwmon_ops = {
	.is_visible = surface_fan_hwmon_is_visible,
	.read = surface_fan_hwmon_read,
	.write = surface_fan_hwmon_write,
};

static const struct hwmon_chip_info surface_fan_chip_info = {
	.ops = &surface_fan_hwmon_ops,
	.info = surface_fan_info,
};

static void surface_fan_clear_floor(void *data)
{
	struct surface_fan *fan = data;
	__le16 zero = 0;

	if (fan->min_rpm) {
		int ret = __ssam_fan_min_rpm_set(fan->sdev, &zero);

		if (ret)
			dev_warn(&fan->sdev->dev, "failed to clear fan floor: %d\n", ret);
	}
}

static int surface_fan_probe(struct ssam_device *sdev)
{
	struct surface_fan *fan;
	struct device *hdev;
	int ret;

	fan = devm_kzalloc(&sdev->dev, sizeof(*fan), GFP_KERNEL);
	if (!fan)
		return -ENOMEM;

	fan->sdev = sdev;
	fan->has_fan_min = device_property_read_bool(&sdev->dev, "has_fan_min");
	ssam_device_set_drvdata(sdev, fan);

	/*
	 * Register before the hwmon device so that devres runs this after
	 * hwmon_device_unregister(): no sysfs write can re-arm the floor.
	 */
	ret = devm_add_action_or_reset(&sdev->dev, surface_fan_clear_floor, fan);
	if (ret)
		return ret;

	hdev = devm_hwmon_device_register_with_info(&sdev->dev,
						    "surface_fan", fan,
						    &surface_fan_chip_info,
						    NULL);
	if (IS_ERR(hdev))
		return PTR_ERR(hdev);

	fan->hdev = hdev;
	return 0;
}

static int surface_fan_resume(struct device *dev)
{
	struct surface_fan *fan = dev_get_drvdata(dev);
	__le16 value;
	int ret;

	guard(hwmon_lock)(fan->hdev);
	if (!fan->min_rpm)
		return 0;

	value = cpu_to_le16(fan->min_rpm);
	ret = __ssam_fan_min_rpm_set(fan->sdev, &value);
	if (ret)
		dev_warn(dev, "failed to restore fan floor: %d\n", ret);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(surface_fan_pm_ops, NULL, surface_fan_resume);

static const struct ssam_device_id ssam_fan_match[] = {
	{ SSAM_SDEV(FAN, SAM, 0x01, 0x01) },
	{},
};
MODULE_DEVICE_TABLE(ssam, ssam_fan_match);

static struct ssam_device_driver surface_fan = {
	.probe = surface_fan_probe,
	.match_table = ssam_fan_match,
	.driver = {
		.name = "surface_fan",
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.pm = pm_sleep_ptr(&surface_fan_pm_ops),
	},
};
module_ssam_device_driver(surface_fan);

MODULE_AUTHOR("Ivor Wanders <ivor@iwanders.net>");
MODULE_DESCRIPTION("Fan Driver for Surface System Aggregator Module");
MODULE_LICENSE("GPL");
