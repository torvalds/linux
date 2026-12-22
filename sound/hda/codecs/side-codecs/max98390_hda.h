/* SPDX-License-Identifier: GPL-2.0 */
/*
 * MAX98390 HDA driver
 */

#ifndef __MAX98390_HDA_H__
#define __MAX98390_HDA_H__

struct device;
struct dev_pm_ops;
struct regmap;

int max98390_hda_probe(struct device *dev, int index, struct regmap *regmap);
void max98390_hda_remove(struct device *dev);

extern const struct dev_pm_ops max98390_hda_pm_ops;

#endif /* __MAX98390_HDA_H__ */
