// SPDX-License-Identifier: GPL-2.0
//
// MAX98390 HDA I2C driver
//

#include <linux/i2c.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/pm.h>
#include <linux/regmap.h>
#include <linux/string.h>
#include <sound/max98390.h>

#include "max98390_hda.h"

static const struct regmap_config max98390_hda_regmap = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = MAX98390_R24FF_REV_ID,
	.cache_type = REGCACHE_NONE,
};

static int max98390_hda_i2c_probe(struct i2c_client *clt)
{
	const char *index_suffix;
	int index;
	int ret;

	if (!strstr(dev_name(&clt->dev), "MAX98390"))
		return -ENODEV;

	index_suffix = strrchr(dev_name(&clt->dev), '.');
	if (!index_suffix)
		return dev_err_probe(&clt->dev, -EINVAL, "Missing index in %s\n",
				     dev_name(&clt->dev));

	ret = kstrtoint(index_suffix + 1, 10, &index);
	if (ret)
		return dev_err_probe(&clt->dev, ret, "Failed to parse index from %s\n",
				     dev_name(&clt->dev));

	return max98390_hda_probe(&clt->dev, index,
				  devm_regmap_init_i2c(clt, &max98390_hda_regmap));
}

static void max98390_hda_i2c_remove(struct i2c_client *clt)
{
	max98390_hda_remove(&clt->dev);
}

static const struct i2c_device_id max98390_hda_i2c_id[] = {
	{ .name = "max98390-hda" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, max98390_hda_i2c_id);

static const struct acpi_device_id max98390_acpi_hda_match[] = {
	{ .id = "MAX98390" },
	{ }
};
MODULE_DEVICE_TABLE(acpi, max98390_acpi_hda_match);

static struct i2c_driver max98390_hda_i2c_driver = {
	.driver = {
		.name		= "max98390-hda",
		.acpi_match_table = max98390_acpi_hda_match,
		.pm		= pm_sleep_ptr(&max98390_hda_pm_ops),
	},
	.id_table	= max98390_hda_i2c_id,
	.probe		= max98390_hda_i2c_probe,
	.remove		= max98390_hda_i2c_remove,
};
module_i2c_driver(max98390_hda_i2c_driver);

MODULE_DESCRIPTION("HDA MAX98390 I2C driver");
MODULE_IMPORT_NS("SND_HDA_SCODEC_MAX98390");
MODULE_AUTHOR("Kevin Cuperus <cuperus.kevin@hotmail.com>");
MODULE_AUTHOR("Stephan Lensky <linux@slensky.com>");
MODULE_LICENSE("GPL");
