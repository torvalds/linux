/* SPDX-License-Identifier: MIT */
/*
 * Copyright © 2019 Intel Corporation
 */

#ifndef __INTEL_DP_AUX_BACKLIGHT_H__
#define __INTEL_DP_AUX_BACKLIGHT_H__

#include <linux/types.h>

struct intel_connector;

int intel_dp_aux_init_backlight_funcs(struct intel_connector *intel_connector);
bool intel_dp_aux_is_hdr_backlight(const struct intel_connector *connector);

#endif /* __INTEL_DP_AUX_BACKLIGHT_H__ */
