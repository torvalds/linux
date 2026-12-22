/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_BPF_UNWIND_H
#define _LINUX_BPF_UNWIND_H

/*
 * The unwind label of a helper, which the identifiers call a pad.
 *
 * A helper that calls a callback is a C frame between the callback and the BPF code that called
 * the helper. For the callback to leave with unwind_exit or cancel_exit, the helper calls it with
 * bpf_call_cb() and names a label, at which it continues when the callback does not return:
 *
 *		bpf_call_cb(cb, a1, a2, a3, a4, a5, r0, kind, unwound);
 *		...
 *	unwound:
 *		rcu_read_unlock();		<- the helper releases what it holds
 *		bpf_unwind_leave(kind);		<- and returns to the unwind_goto or cancel_goto
 *		return r0;			   after its own call, with R0 of the callback alone
 *
 * The return address of the callback has an exception table entry, EX_TYPE_BPF, that points to a
 * stub with two entry points. unwind_exit returns to the one at BPF_CB_PAD_OFF and cancel_exit to
 * the one at BPF_CB_CANCEL_OFF, see bpf_unwind_target() and bpf_cancel_target(). The stub sets
 * 'kind' and jumps to the label. It is out of line, so a callback that returns costs nothing.
 *
 * A function with an unwind label must be:
 *  - noinline. bpf_unwind_leave() rewrites the return address of the function that it is in, so
 *    the label has to be in the function that BPF code called, or in one that such a function
 *    called with bpf_call_cb(). A body that two kfuncs share is inlined into both. noinline also
 *    keeps gcc from splitting the label out of the function (ipa-split).
 *  - notrace and on the kprobe blacklist. An fexit or fmod_ret trampoline, the function graph
 *    tracer, an fprobe and a kretprobe put a return address of their own into the slot.
 *
 * The key of the entry is the return address itself, not ret_addr - 1 as in the JITs, because
 * objtool wants the key to be an insn. fixup_exception() searches the same table, so that insn,
 * which follows bpf_call_cb(), must not fault or have a fixup of its own.
 *
 * Without asm goto outputs, and on other architectures, bpf_call_cb() is a plain call and
 * BPF_HAS_CB_PADS is 0: the verifier rejects a callback that can unwind. Kernel code that ends a
 * cancellation at its label, without bpf_unwind_leave(), has to tell the struct_ops itself, see
 * bpf_prog_cancelled_to_kernel().
 */

#include <linux/bug.h>
#include <linux/compiler.h>
#include <linux/kprobes.h>
#include <linux/types.h>
#include <linux/filter.h>
#include <linux/stringify.h>

/* UML on x86-64 has no JIT, and the x86 headers below are not for it */
#if defined(CONFIG_X86_64) && !defined(CONFIG_UML) && defined(CONFIG_CC_HAS_ASM_GOTO_OUTPUT)

#include <asm/asm.h>
#include <asm/extable_fixup_types.h>
#include <asm/nospec-branch.h>

#define BPF_HAS_CB_PADS 1

#ifdef CONFIG_CFI
/*
 * The kCFI check as the compiler emits it, byte for byte, so that apply_fineibt() and
 * handle_cfi_failure() take it for one of the compiler: the hash where the compiler and the JIT
 * put it, the trap in .kcfi_traps, the target in r11 for FineIBT. The type id is the symbol that
 * clang emits for a declaration of the type whose address is taken, see BPF_CB_PAD_TYPE(). The
 * symbol is absolute, so the assembler can negate it.
 */
#define BPF_CB_PAD_TYPE(name, type)						\
	extern type name;							\
	__ADDRESSABLE(name)

#ifdef CONFIG_CALL_PADDING
#define BPF_KCFI_HASH_OFF	(4 + CONFIG_FUNCTION_PADDING_CFI)
#else
#define BPF_KCFI_HASH_OFF	4
#endif

#define BPF_KCFI_CHECK(type)							\
	"	movl $-__kcfi_typeid_" #type ", %%r10d\n"			\
	"	addl -" __stringify(BPF_KCFI_HASH_OFF) "(%%r11), %%r10d\n"	\
	"	je 2f\n"							\
	"3:	ud2\n"								\
	"	.pushsection .kcfi_traps, \"ao\", @progbits, .text\n"		\
	"	.long 3b - .\n"							\
	"	.popsection\n"							\
	"2:\n"
#else
#define BPF_CB_PAD_TYPE(name, type)
#define BPF_KCFI_CHECK(type)
#endif

/*
 * The offsets of the two entry points in the stub. unwind_exit returns after an int3 that nothing
 * runs. A stack walk looks up the insn before a return address, and for a sample that is taken
 * while the callback returns to the stub that has to be an insn of the stub. It is not a nop,
 * because the 5 byte jump of an optimized kprobe before the stub could cover a nop and end after
 * the entry point. No such jump covers an int3, see copy_optimized_instructions(), or the jnc
 * before the second entry point, where cancel_exit returns.
 */
#define BPF_CB_PAD_OFF		1
#define BPF_CB_CANCEL_OFF	4

/*
 * The registers that the call clobbers are outputs, so that the compiler uses none of them for
 * another operand. r0 is rax after the call and at the label: the outputs of an asm goto are
 * valid on both edges, see CC_HAS_ASM_GOTO_OUTPUT. apply_retpolines() and apply_fineibt() pad
 * before the call, never after it, so the return address stays the byte after the call. The
 * arguments are evaluated before the register variables are set, because a call among them,
 * instrumentation included, would clobber the variables.
 *
 * The stub is in a subsection after the code, where nothing falls into it. unwind_exit returns
 * after the int3 at 4, with the carry flag clear from there on. cancel_exit returns to 5, which
 * sets the flag. sbb turns the flag into 'kind', in rcx, which the call clobbers anyway. objtool
 * reaches 4 through the exception table and 5 as the fall-through of the jnc, although the jnc
 * is always taken. The jnc is spelled in bytes so that its length does not depend on the
 * assembler.
 */
#define __bpf_call_cb(type, fn, a1, a2, a3, a4, a5, r0, kind, unwound)		\
do {										\
	u64 __f = (u64)(long)(fn), __1 = (u64)(long)(a1), __2 = (u64)(long)(a2),	\
	    __3 = (u64)(long)(a3), __4 = (u64)(long)(a4), __5 = (u64)(long)(a5);	\
	register u64 __fn asm("r11") = __f;					\
	register u64 __a5 asm("r8") = __5;					\
	register u64 __c5 asm("r8");						\
	register u64 __c11 asm("r11");						\
	u64 __c1, __c2, __c3;							\
										\
	asm_goto_output(BPF_KCFI_CHECK(type)					\
		 "	" CALL_NOSPEC "\n"					\
		 "1:\n"								\
		 "	.subsection 1\n"					\
		 "4:	int3\n"							\
		 "	clc\n"							\
		 "	.byte 0x73, 0x01\n"	/* jnc 6f */			\
		 "5:	stc\n"							\
		 "6:	sbb %%ecx, %%ecx\n"					\
		 "	jmp %l[" __stringify(unwound) "]\n"			\
		 "	.previous\n"						\
		 _ASM_EXTABLE_TYPE(1b, 4b, EX_TYPE_BPF)				\
		 : "=a"(r0), "=D"(__c1), "=S"(__c2), "=d"(__c3), "=c"(kind),	\
		   "=r"(__c5), "=r"(__c11)					\
		 : [thunk_target] "r"(__fn), "D"(__1), "S"(__2), "d"(__3),	\
		   "c"(__4), "r"(__a5)						\
		 : "r9", "r10", "memory", "cc"					\
		 : unwound);							\
} while (0)

/*
 * Make the function that this is inlined into return to the target of the unwind_goto after its
 * call, or of the cancel_goto if @kind, which the stub of bpf_call_cb() set, is not 0. The return
 * address is the word below the canonical frame address. Nothing checks that a target was found:
 * after 'unwind_goto +0' the target is the return address itself, because the JIT emits no code
 * for unwind_goto.
 * The store is the last thing before the return, into the frame of the function itself, so a
 * compiler may take it for a dead store. Hence WRITE_ONCE().
 */
static __always_inline void bpf_unwind_leave(u64 kind)
{
	unsigned long *slot = (unsigned long *)__builtin_dwarf_cfa() - 1;

	WRITE_ONCE(*slot, kind ? bpf_cancel_target(*slot) : bpf_unwind_target(*slot));
}

#elif defined(CONFIG_ARM64) && defined(CONFIG_CC_HAS_ASM_GOTO_OUTPUT)

#include <linux/scs.h>
#include <asm/asm-extable.h>
#include <asm/brk-imm.h>
#include <asm/compiler.h>

#define BPF_HAS_CB_PADS 1

#ifdef CONFIG_CFI
/*
 * The kCFI check as the compiler emits it: the type id is in w17 and the target in x15, and the
 * brk says so. The hash of the callee is the word before its first insn.
 */
#define BPF_CB_PAD_TYPE(name, type)						\
	extern type name;							\
	__ADDRESSABLE(name)

#define BPF_KCFI_CHECK(type)							\
	"	ldur w16, [x15, #-4]\n"						\
	"	movz w17, #:abs_g0_nc:__kcfi_typeid_" #type "\n"		\
	"	movk w17, #:abs_g1_nc:__kcfi_typeid_" #type "\n"		\
	"	cmp w16, w17\n"							\
	"	b.eq 2f\n"							\
	"	brk #" __stringify((CFI_BRK_IMM_BASE | (17 << 5) | 15)) "\n"	\
	"2:\n"
#else
#define BPF_CB_PAD_TYPE(name, type)
#define BPF_KCFI_CHECK(type)
#endif

/* x18 is a temporary, unless it holds the shadow call stack: then the callee keeps it */
#ifdef CONFIG_SHADOW_CALL_STACK
#define BPF_CB_CLOBBER_X18
#else
#define BPF_CB_CLOBBER_X18	"x18",
#endif

/* The offsets of the two entry points in the stub: the second one is two insns in */
#define BPF_CB_PAD_OFF		0
#define BPF_CB_CANCEL_OFF	8

/*
 * r0 is x0, which only a register variable can name, and gcc does not keep such a variable across
 * a call. KCOV puts a call at the head of each block, and an asm goto ends its block, so C code
 * after it would read x0 too late on either edge. So the assembly moves x0 to r0 itself, after
 * the call and at both entry points. For the same reason the arguments are evaluated before the
 * register variables are set.
 * unwind_exit returns to 3 and cancel_exit to 4. Each branches to a C label of its own that sets
 * 'kind'. A register for it would have to be one that the call keeps, and the helper would save
 * that register also when the callback returns.
 */
#define __bpf_call_cb(type, fn, a1, a2, a3, a4, a5, r0, kind, unwound)		\
do {										\
	__label__ __prog, __cancel;						\
	u64 __f = (u64)(long)(fn), __1 = (u64)(long)(a1), __2 = (u64)(long)(a2),	\
	    __3 = (u64)(long)(a3), __4 = (u64)(long)(a4), __5 = (u64)(long)(a5);	\
	register u64 __fn asm("x15") = __f;					\
	register u64 __a0 asm("x0") = __1;					\
	register u64 __a1 asm("x1") = __2;					\
	register u64 __a2 asm("x2") = __3;					\
	register u64 __a3 asm("x3") = __4;					\
	register u64 __a4 asm("x4") = __5;					\
	register u64 __c0 asm("x0");						\
	register u64 __c1 asm("x1");						\
	register u64 __c2 asm("x2");						\
	register u64 __c3 asm("x3");						\
	register u64 __c4 asm("x4");						\
	register u64 __c15 asm("x15");						\
										\
	asm_goto_output(BPF_KCFI_CHECK(type)					\
		 "	blr x15\n"						\
		 "1:	mov %[ret], x0\n"					\
		 "	.subsection 1\n"					\
		 "3:	mov %[ret], x0\n"					\
		 "	b %l[__prog]\n"						\
		 "4:	mov %[ret], x0\n"					\
		 "	b %l[__cancel]\n"					\
		 "	.previous\n"						\
		 __ASM_EXTABLE_RAW("1b", "3b", __stringify(EX_TYPE_BPF), "0")	\
		 : [ret] "=r"(r0), "=r"(__c0), "=r"(__c1), "=r"(__c2),		\
		   "=r"(__c3), "=r"(__c4), "=r"(__c15)				\
		 : "r"(__fn), "r"(__a0), "r"(__a1), "r"(__a2), "r"(__a3),	\
		   "r"(__a4)							\
		 : "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",	\
		   "x14", "x16", "x17", BPF_CB_CLOBBER_X18 "x30", "memory", "cc"	\
		 : __prog, __cancel);						\
	break;									\
__prog:										\
	(kind) = 0;								\
	goto unwound;								\
__cancel:									\
	(kind) = 1;								\
	goto unwound;								\
} while (0)

/*
 * See x86-64 above. The return address is the second word of the frame record. A missing target
 * is a bug: the helper would return as if the callback had returned. It shows as a target that
 * is the return address itself, which no unwind_goto gives here, because after the call of a
 * helper the JIT emits a landing for it.
 *
 * With pointer authentication the return address is signed with the stack pointer at entry, so
 * the new one is signed the same way. pacia1716 is a hint, a nop without pointer authentication,
 * like paciasp. On arm64 clang gives the frame pointer for __builtin_dwarf_cfa() and the stack
 * pointer at entry for __builtin_sponentry().
 *
 * A shadow call stack holds a copy of the return address, which the epilogue prefers. A dynamic
 * one is off where there is pointer authentication. A static one holds what the compiler pushed:
 * gcc and clang from 21 on sign first, so the copy is the word of the frame record. clang up to
 * 20 pushes first, so the copy is plain. The copy is read and written in assembly, because KASAN
 * poisons the shadow call stack.
 */
static __always_inline void bpf_unwind_leave(u64 kind)
{
	unsigned long *slot = (unsigned long *)__builtin_frame_address(0) + 1;
	unsigned long old = *slot;
	unsigned long from = ptrauth_strip_kernel_insn_pac(old);
	unsigned long to = kind ? bpf_cancel_target(from) : bpf_unwind_target(from), sig = to;

	WARN_ON_ONCE(to == from);
#ifdef CONFIG_ARM64_PTR_AUTH_KERNEL
	{
		register unsigned long x17 asm("x17") = to;
#ifdef __clang__
		register unsigned long x16 asm("x16") = (unsigned long)__builtin_sponentry();
#else
		register unsigned long x16 asm("x16") = (unsigned long)__builtin_dwarf_cfa();
#endif

		asm("pacia1716" : "+r"(x17) : "r"(x16));
		sig = x17;
	}
#endif
	/* the store is the last before the return, see x86-64 above */
	WRITE_ONCE(*slot, sig);
#ifdef CONFIG_SHADOW_CALL_STACK
	if (scs_is_enabled()) {
		unsigned long copy;

		asm volatile("ldur %0, [x18, #-8]" : "=r"(copy));
		asm volatile("stur %0, [x18, #-8]"
			     : : "r"(copy == old ? sig : to) : "memory");
	}
#endif
}

#else

#define BPF_HAS_CB_PADS		0
#define BPF_CB_PAD_OFF		0
#define BPF_CB_CANCEL_OFF	0

#define BPF_CB_PAD_TYPE(name, type)

#define __bpf_call_cb(type, fn, a1, a2, a3, a4, a5, r0, kind, unwound)		\
do {										\
	(r0) = ((bpf_callback_t)(void *)(fn))((u64)(long)(a1), (u64)(long)(a2),	\
					      (u64)(long)(a3), (u64)(long)(a4),	\
					      (u64)(long)(a5));			\
	(kind) = 0;								\
	if (0)									\
		goto unwound;							\
} while (0)

static __always_inline void bpf_unwind_leave(u64 kind)
{
}

#endif

/*
 * bpf_call_cb() checks the call against the type of a callback, bpf_callback_t. A function of
 * another type is called with __bpf_call_cb() and a name that BPF_CB_PAD_TYPE() declares for it.
 */
BPF_CB_PAD_TYPE(__bpf_callback_fn, typeof(*(bpf_callback_t)0));

#define bpf_call_cb(fn, a1, a2, a3, a4, a5, r0, kind, unwound)			\
	__bpf_call_cb(__bpf_callback_fn, fn, a1, a2, a3, a4, a5, r0, kind, unwound)

#endif /* _LINUX_BPF_UNWIND_H */
