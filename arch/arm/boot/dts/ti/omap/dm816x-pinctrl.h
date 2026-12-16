/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * This header provides constants specific to DM816X pinctrl defines.
 */

#ifndef _PINCTRL_DM816X_H
#define _PINCTRL_DM816X_H

#include <dt-bindings/pinctrl/omap.h>

#undef PULL_UP
#undef PULL_ENA

/* DM816x mux bit defines */
#define PULL_ENA		(0 << 3)
#define PULL_DIS		(1 << 3)
#define PULL_DN			(0 << 4)
#define PULL_UP			(1 << 4)

#endif
