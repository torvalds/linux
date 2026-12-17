// SPDX-License-Identifier: GPL-2.0
/*
 * Raspberry Pi 5 PMIC hwmon driver
 *
 * Reads voltages, currents and temperatures through the VideoCore
 * firmware mailbox property
 */

#include <linux/device.h>
#include <linux/err.h>
#include <linux/hwmon.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <soc/bcm2835/raspberrypi-firmware.h>

#define RPI_PMIC_NUM_CHANNELS	35	/* 0..34 */
#define RPI_PMIC_CACHE_MS	500

struct rpi_pmic_data {
	struct rpi_firmware *fw;
	u32 values[RPI_PMIC_NUM_CHANNELS];
	u64 last_update;
};

struct rpi_pmic_adc_msg {
	__le32 index;
	__le32 length;
	__le32 values[RPI_PMIC_NUM_CHANNELS];
} __packed;

static const char * const rpi_pmic_labels[RPI_PMIC_NUM_CHANNELS] = {
	/* Currents 0-7 */
	[0]  = "3V7_WL_SW",
	[1]  = "3V3_SYS",
	[2]  = "1V8_SYS",
	[3]  = "DDR_VDD2",
	[4]  = "DDR_VDDQ",
	[5]  = "1V1_SYS",
	[6]  = "0V8_SW",
	[7]  = "VDD_CORE",
	/* Voltages 8-15 */
	[8]  = "3V7_WL_SW",
	[9]  = "3V3_SYS",
	[10] = "1V8_SYS",
	[11] = "DDR_VDD2",
	[12] = "DDR_VDDQ",
	[13] = "1V1_SYS",
	[14] = "0V8_SW",
	[15] = "VDD_CORE",
	/* More currents / voltages */
	[16] = "0V8_AON",
	[17] = "3V3_DAC",
	[18] = "3V3_ADC",
	[19] = "0V8_AON",
	[20] = "3V3_DAC",
	[21] = "3V3_ADC",
	[22] = "HDMI",
	[23] = "HDMI",
	[24] = "EXT5V",
	[25] = "BATT",
	/* Temperatures 26-34 (µ°C) */
	[26] = "TEMP1",
	[27] = "TEMP2",
	[28] = "TEMP3",
	[29] = "TEMP4",
	[30] = "TEMP5",
	[31] = "TEMP6",
	[32] = "TEMP7",
	[33] = "TEMP8",
	[34] = "TEMP_BG",
};

/* Firmware ADC indices for each hwmon channel */
static const u8 rpi_pmic_curr_idx[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 22
};

static const u8 rpi_pmic_in_idx[] = {
	8, 9, 10, 11, 12, 13, 14, 15, 19, 20, 21, 23, 24, 25
};

static const u8 rpi_pmic_temp_idx[] = {
	26, 27, 28, 29, 30, 31, 32, 33, 34
};

static int rpi_pmic_update(struct device *dev, struct rpi_pmic_data *data)
{
	struct rpi_pmic_adc_msg msg = {
		.index  = cpu_to_le32(0),
		.length = cpu_to_le32(RPI_PMIC_NUM_CHANNELS),
	};
	int ret;
	unsigned int i;

	ret = rpi_firmware_property(data->fw, RPI_FIRMWARE_GET_PMIC_ADC,
				    &msg, sizeof(msg));
	if (ret)
		return ret;

	/* Sanity-check the response */
	if (le32_to_cpu(msg.length) != RPI_PMIC_NUM_CHANNELS) {
		dev_warn_once(dev, "PMIC ADC length mismatch: got %u, expected %u\n",
			      le32_to_cpu(msg.length), RPI_PMIC_NUM_CHANNELS);
		return -EIO;
	}

	for (i = 0; i < RPI_PMIC_NUM_CHANNELS; i++)
		data->values[i] = le32_to_cpu(msg.values[i]);

	data->last_update = get_jiffies_64();
	return 0;
}

static int rpi_pmic_read(struct device *dev, enum hwmon_sensor_types type,
			 u32 attr, int channel, long *val)
{
	struct rpi_pmic_data *data = dev_get_drvdata(dev);
	int ret = 0;

	if (time_after64(get_jiffies_64(),
			 data->last_update + msecs_to_jiffies(RPI_PMIC_CACHE_MS))) {
		ret = rpi_pmic_update(dev, data);
		if (ret)
			return ret;
	}

	switch (type) {
	case hwmon_in:
		*val = data->values[rpi_pmic_in_idx[channel]] / 1000;	/* µV → mV */
		break;
	case hwmon_curr:
		*val = data->values[rpi_pmic_curr_idx[channel]] / 1000;	/* µA → mA */
		break;
	case hwmon_temp:
		*val = data->values[rpi_pmic_temp_idx[channel]] / 1000;	/* µ°C → m°C */
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static int rpi_pmic_read_string(struct device *dev,
				enum hwmon_sensor_types type, u32 attr,
				int channel, const char **str)
{
	size_t idx;

	switch (type) {
	case hwmon_in:
		idx = rpi_pmic_in_idx[channel];
		break;
	case hwmon_curr:
		idx = rpi_pmic_curr_idx[channel];
		break;
	case hwmon_temp:
		idx = rpi_pmic_temp_idx[channel];
		break;
	default:
		return -EOPNOTSUPP;
	}

	*str = rpi_pmic_labels[idx];
	return 0;
}

static umode_t rpi_pmic_is_visible(const void *data,
				   enum hwmon_sensor_types type,
				   u32 attr, int channel)
{
	switch (type) {
	case hwmon_in:
		if (channel < ARRAY_SIZE(rpi_pmic_in_idx) &&
		    (attr == hwmon_in_input || attr == hwmon_in_label))
			return 0444;
		break;
	case hwmon_curr:
		if (channel < ARRAY_SIZE(rpi_pmic_curr_idx) &&
		    (attr == hwmon_curr_input || attr == hwmon_curr_label))
			return 0444;
		break;
	case hwmon_temp:
		if (channel < ARRAY_SIZE(rpi_pmic_temp_idx) &&
		    (attr == hwmon_temp_input || attr == hwmon_temp_label))
			return 0444;
		break;
	default:
		break;
	}
	return 0;
}

static const struct hwmon_ops rpi_pmic_ops = {
	.is_visible	= rpi_pmic_is_visible,
	.read		= rpi_pmic_read,
	.read_string	= rpi_pmic_read_string,
};

static const struct hwmon_channel_info * const rpi_pmic_info[] = {
	HWMON_CHANNEL_INFO(in,
			   HWMON_I_INPUT | HWMON_I_LABEL,	/*  8 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/*  9 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 10 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 11 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 12 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 13 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 14 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 15 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 19 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 20 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 21 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 23 */
			   HWMON_I_INPUT | HWMON_I_LABEL,	/* 24 */
			   HWMON_I_INPUT | HWMON_I_LABEL	/* 25 */
	),
	HWMON_CHANNEL_INFO(curr,
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  0 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  1 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  2 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  3 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  4 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  5 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  6 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/*  7 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/* 16 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/* 17 */
			   HWMON_C_INPUT | HWMON_C_LABEL,	/* 18 */
			   HWMON_C_INPUT | HWMON_C_LABEL	/* 22 */
	),
	HWMON_CHANNEL_INFO(temp,
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 26 TEMP1 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 27 TEMP2 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 28 TEMP3 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 29 TEMP4 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 30 TEMP5 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 31 TEMP6 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 32 TEMP7 */
			   HWMON_T_INPUT | HWMON_T_LABEL,	/* 33 TEMP8 */
			   HWMON_T_INPUT | HWMON_T_LABEL	/* 34 TEMP_BG */
	),
	NULL
};

static const struct hwmon_chip_info rpi_pmic_chip_info = {
	.ops	= &rpi_pmic_ops,
	.info	= rpi_pmic_info,
};

static int rpi_pmic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rpi_pmic_data *data;
	struct rpi_firmware *fw;
	struct device *hwmon_dev;
	int ret;

	fw = devm_rpi_firmware_get(dev, dev->parent->of_node);
	if (!fw)
		return -EPROBE_DEFER;

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->fw = fw;

	ret = rpi_pmic_update(dev, data);
	if (ret)
		return -ENODEV;

	hwmon_dev =
		devm_hwmon_device_register_with_info(dev,
						     "rpi_pmic", data, &rpi_pmic_chip_info, NULL);

	return PTR_ERR_OR_ZERO(hwmon_dev);
}

static const struct platform_device_id rpi_pmic_id[] = {
	{ "raspberrypi-pmic-hwmon", },
	{ }
};
MODULE_DEVICE_TABLE(platform, rpi_pmic_id);

static struct platform_driver rpi_pmic_driver = {
	.probe = rpi_pmic_probe,
	.driver = {
		.name = "raspberrypi-pmic-hwmon",
	},
	.id_table = rpi_pmic_id,
};
module_platform_driver(rpi_pmic_driver);

MODULE_AUTHOR("Sander Speetjens <sander.speetjens@gmail.com>");
MODULE_DESCRIPTION("Raspberry Pi 5 PMIC hwmon driver");
MODULE_LICENSE("GPL");
