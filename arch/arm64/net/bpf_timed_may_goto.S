/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2025 Puranjay Mohan <puranjay@kernel.org> */

#include <linux/linkage.h>

SYM_FUNC_START(arch_bpf_timed_may_goto)
	/* Allocate stack space and emit frame record */
	stp     x29, x30, [sp, #-96]!
	mov     x29, sp

	/* Save BPF registers R0 - R5 (x8, x0-x4)*/
	stp	x8, x0, [sp, #16]
	stp	x1, x2, [sp, #32]
	stp	x3, x4, [sp, #48]
	/* Save stack arguments 6 - 8 (x5-x7) and BPF_REG_AX (x9) */
	stp	x5, x6, [sp, #64]
	stp	x7, x9, [sp, #80]

	/* The state is in x24, LR is the address after may_goto */
	mov	x0, x24
	bl	bpf_may_goto_slowpath
	mov	x24, x0

	/* Restore BPF registers R0 - R5 (x8, x0-x4) */
	ldp	x8, x0, [sp, #16]
	ldp	x1, x2, [sp, #32]
	ldp	x3, x4, [sp, #48]
	/* Restore stack arguments 6 - 8 (x5-x7) and BPF_REG_AX (x9) */
	ldp	x5, x6, [sp, #64]
	ldp	x7, x9, [sp, #80]

	/* Restore FP and LR */
	ldp     x29, x30, [sp], #96

	ret
SYM_FUNC_END(arch_bpf_timed_may_goto)
