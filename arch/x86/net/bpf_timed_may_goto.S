// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2025 Meta Platforms, Inc. and affiliates. */

#include <linux/export.h>
#include <linux/linkage.h>
#include <asm/nospec-branch.h>

	.code64
	.section .text, "ax"

SYM_FUNC_START(arch_bpf_timed_may_goto)
	ANNOTATE_NOENDBR

	/* Setup frame. */
	pushq %rbp
	movq %rsp, %rbp

	/* r10 is the address after may_goto. A dump of the stack takes it as the return address. */
	pushq 8(%rbp)
	movq %r10, 8(%rbp)

	/* Save r0-r5. */
	pushq %rax
	pushq %rdi
	pushq %rsi
	pushq %rdx
	pushq %rcx
	pushq %r8
	/* Save stack argument 6. */
	pushq %r9

	/* r11 has the state. Pass it as first argument. */
	pushq %r11
	movq %r11, %rdi

	/* Emit call depth accounting for call below. */
	CALL_DEPTH_ACCOUNT
	call bpf_may_goto_slowpath

	/* The old state goes back in r10. */
	popq %r10
	movq %rax, %r11

	popq %r9
	/* Restore r5-r0. */
	popq %r8
	popq %rcx
	popq %rdx
	popq %rsi
	popq %rdi
	popq %rax
	popq 8(%rbp)

	leave
	RET
SYM_FUNC_END(arch_bpf_timed_may_goto)
