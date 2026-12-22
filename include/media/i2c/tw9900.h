/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Techwell TW9900 multi-standard video decoder
 */

#ifndef _MEDIA_I2C_TW9900_H_
#define _MEDIA_I2C_TW9900_H_

#include <linux/types.h>

/* Inputs for the s_routing video op */
#define TW9900_INPUT_COMPOSITE	0 /* composite on Mux0 */
#define TW9900_INPUT_SVIDEO	1 /* Y on Mux1, C on the chroma input */

struct tw9900_regval {
	u8 addr;
	u8 val;
};

/**
 * struct tw9900_platform_data - board-specific register setup
 * @init_regs: written each time the decoder is powered up
 * @n_init_regs: number of entries in @init_regs
 * @ntsc_regs: written when streaming starts with a 525-line standard
 * @n_ntsc_regs: number of entries in @ntsc_regs
 * @pal_regs: written when streaming starts with a 625-line standard
 * @n_pal_regs: number of entries in @pal_regs
 */
struct tw9900_platform_data {
	const struct tw9900_regval *init_regs;
	unsigned int n_init_regs;
	const struct tw9900_regval *ntsc_regs;
	unsigned int n_ntsc_regs;
	const struct tw9900_regval *pal_regs;
	unsigned int n_pal_regs;
};

#endif
