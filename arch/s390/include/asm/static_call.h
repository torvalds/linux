/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_S390_STATIC_CALL_H
#define _ASM_S390_STATIC_CALL_H

#include <linux/string.h>
#include <linux/types.h>
#include <asm/alternative.h>

/*
 * The static call trampoline allows changing the call target without
 * stopping all other CPUs. Modifying instructions while other CPUs execute
 * them is only allowed with the sequential-instruction-fetching facility
 * (facility 85). Therefore:
 *
 * Without facility 85 the trampoline stays in indirect form. If the static
 * call target changes, only the .rodata literal holding the target address
 * is overwritten.
 *
 * With facility 85 the leading brcl nop is patched at boot to a jg to the
 * target, using the alternatives mechanism. The indirect code behind it is
 * then never executed. jg is pc-relative, so a special alternative type
 * adjusts its displacement while copying it. If the static call target
 * changes, the displacement of jg is updated.
 *
 *   Indirect form:		      Direct form:
 *
 *   brcl  0,.	   <-- nop	      jg    <target>
 *   lgrl  %r1,1f		      lgrl  %r1,1f	<-- never executed
 *   br	   %r1			      br    %r1		<-- never executed
 *
 * With expolines br is an expoline thunk branch, which is patched back to
 * a plain br if expolines are not in use:
 *
 *   Indirect form:		      Direct form:
 *
 *   brcl  0,.			      jg    <target>
 *   lgrl  %r1,1f		      lgrl  %r1,1f
 *   jg	   __s390_indirect_jump_r1    jg    __s390_indirect_jump_r1
 */

#ifdef CC_USING_EXPOLINE

#ifdef CONFIG_EXPOLINE_EXTERN

#define __STATIC_CALL_BR_EX_R1						\
	"557:	jg	__s390_indirect_jump_r1\n"			\
	"	.pushsection .s390_indirect_branches,\"a\",@progbits\n"	\
	"	.long	557b-.\n"					\
	"	.popsection\n"

#else /* CONFIG_EXPOLINE_EXTERN */

/*
 * Without thunk-extern the compiler generated thunks are not available
 * to modules. Use a local thunk which is part of the trampoline.
 */
#define __STATIC_CALL_BR_EX_R1						\
	"557:	jg	2f\n"						\
	"	.pushsection .s390_indirect_branches,\"a\",@progbits\n"	\
	"	.long	557b-.\n"					\
	"	.popsection\n"						\
	"2:	exrl	0,3f\n"						\
	"	j	.\n"						\
	"3:	br	%r1\n"

#endif /* CONFIG_EXPOLINE_EXTERN */

#else /* CC_USING_EXPOLINE */

#define __STATIC_CALL_BR_EX_R1			\
	"	br	%r1\n"

#endif /* CC_USING_EXPOLINE */

#define __ARCH_DEFINE_STATIC_CALL_TRAMP(name, target)			\
	asm("	.pushsection .static_call.text, \"ax\"\n"		\
	    "	.balign	8\n"						\
	    "	.globl	" name "\n"					\
	    name ":\n"							\
	    ALTERNATIVE("	brcl	0,.",				\
			"	jg	" target,			\
			ALT_STATIC_CALL(85))				\
	    "	lgrl	%r1,1f\n"					\
	    __STATIC_CALL_BR_EX_R1					\
	    "	.type	" name ", @function\n"				\
	    "	.size	" name ", . - " name "\n"			\
	    "	.popsection\n"						\
	    "	.pushsection .rodata, \"a\"\n"				\
	    "	.balign	8\n"						\
	    "1:	.quad	" target "\n"					\
	    "	.popsection\n")

#define ARCH_DEFINE_STATIC_CALL_TRAMP(name, target)			\
	__ARCH_DEFINE_STATIC_CALL_TRAMP(STATIC_CALL_TRAMP_STR(name), #target)

#define ARCH_DEFINE_STATIC_CALL_NULL_TRAMP(name)			\
	ARCH_DEFINE_STATIC_CALL_TRAMP(name, __static_call_return0)

#define ARCH_DEFINE_STATIC_CALL_RET0_TRAMP(name)			\
	ARCH_DEFINE_STATIC_CALL_TRAMP(name, __static_call_return0)

struct insn_ril {
	u16	opc;
	s32	ri2;
} __packed;

static inline void static_call_alt_fixup(void *buffer, const void *new, u8 len, const void *old)
{
	struct insn_ril *insn = buffer;
	const void *target;

	memcpy(buffer, new, len);
	target = new + (s64)insn->ri2 * 2;
	insn->ri2 = (target - old) >> 1;
}

#endif /* _ASM_S390_STATIC_CALL_H */
