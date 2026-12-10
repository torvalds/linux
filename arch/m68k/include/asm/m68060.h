/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_M68K_M68060_H
#define _ASM_M68K_M68060_H

#include <linux/bits.h>

/* From MC68060 User's Manual (section 3.2.2.5) */
#define M68060_PCR_ID		GENMASK(31, 16)
#define M68060_PCR_ID_68060	0x0430
#define M68060_PCR_ID_68LC060	0x0431		/* LC or EC */
#define M68060_PCR_REVISION	GENMASK(15, 8)
#define M68060_PCR_EDEBUG	BIT(7)		/* internal state on idle bus cycles */
#define M68060_PCR_I14		BIT(5)		/* Reserved: errata I14 workaround */
#define M68060_PCR_DFP		BIT(1)		/* disable the FPU */
#define M68060_PCR_ESS		BIT(0)		/* enable superscalar dispatch */

#endif /* _ASM_M68K_M68060_H */
