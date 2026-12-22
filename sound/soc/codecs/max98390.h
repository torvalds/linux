/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2020, Maxim Integrated.
 */

#ifndef _MAX98390_H
#define _MAX98390_H

#include <sound/max98390.h>

struct max98390_priv {
	struct regmap *regmap;
	unsigned int sysclk;
	unsigned int provider;
	unsigned int tdm_mode;
	unsigned int v_l_slot;
	unsigned int i_l_slot;
	unsigned int ref_rdc_value;
	unsigned int ambient_temp_value;
	const char *dsm_param_name;
};
#endif
