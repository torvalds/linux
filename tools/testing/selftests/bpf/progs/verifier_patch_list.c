// SPDX-License-Identifier: GPL-2.0

#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include "../../../include/linux/filter.h"
#include "bpf_misc.h"

/*
 * bpf_do_misc_fixups() guards each division by a register against division
 * by zero with a 4 insn patch. Jumps to a patched insn must land on the
 * first insn of its patch, other jumps must follow the insns they target.
 *
 * JITs that need explicit zero extensions, like s390x and riscv64, get one
 * more insn behind the 'w0 ^= w0' of that patch. The tests that compare such
 * code don't run there.
 */

SEC("raw_tp")
__description("patch list: forward jumps to and over patched insns")
__arch_x86_64
__arch_arm64
__success
__xlated("0: call")
__xlated("1: r1 = r0")
__xlated("2: r0 = 7")
__xlated("3: if r1 > 0x5 goto pc+1")
__xlated("4: r0 = 9")
__xlated("5: if r1 != 0x0 goto pc+2")
__xlated("6: w0 ^= w0")
__xlated("7: goto pc+1")
__xlated("8: r0 /= r1")
__xlated("9: if r0 > 0x3 goto pc+4")
__xlated("10: if r1 != 0x0 goto pc+2")
__xlated("11: w0 ^= w0")
__xlated("12: goto pc+1")
__xlated("13: r0 /= r1")
__xlated("14: exit")
__naked void patch_list_forward(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r1 = r0;"
	"r0 = 7;"
	"if r1 > 5 goto l0_%=;"
	"r0 = 9;"
"l0_%=:"
	"r0 /= r1;"
	"if r0 > 3 goto l1_%=;"
	"r0 /= r1;"
"l1_%=:"
	"exit;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("raw_tp")
__description("patch list: backward jump to a patched insn")
__arch_x86_64
__arch_arm64
__success
__xlated("0: call")
__xlated("1: r1 = r0")
__xlated("2: r2 = 0")
__xlated("3: if r1 != 0x0 goto pc+2")
__xlated("4: w0 ^= w0")
__xlated("5: goto pc+1")
__xlated("6: r0 /= r1")
__xlated("7: r2 += 1")
__xlated("8: if r2 < 0x3 goto pc-6")
__xlated("9: exit")
__naked void patch_list_backward(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r1 = r0;"
	"r2 = 0;"
"l0_%=:"
	"r0 /= r1;"
	"r2 += 1;"
	"if r2 < 3 goto l0_%=;"
	"exit;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * The jump of may_goto crosses a patch on the way to the landing pad that follows the prog.
 */
SEC("raw_tp")
__description("patch list: may_goto between patched insns")
__arch_x86_64
__arch_arm64
__success
__xlated("0: may_goto_init")
__xlated("1: call")
__xlated("2: r1 = r0")
__xlated("3: if r1 != 0x0 goto pc+2")
__xlated("4: w0 ^= w0")
__xlated("5: goto pc+1")
__xlated("6: r0 /= r1")
__xlated("7: may_goto pc+5")
__xlated("8: if r1 != 0x0 goto pc+2")
__xlated("9: w0 ^= w0")
__xlated("10: goto pc+1")
__xlated("11: r0 /= r1")
__xlated("12: exit")
__xlated("13: r0 = 0")
__xlated("14: exit")
__naked void patch_list_may_goto(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r1 = r0;"
	"r0 /= r1;"
	".8byte %[may_goto];"
	"r0 /= r1;"
	"exit;"
	:
	: __imm(bpf_get_prandom_u32),
	  __imm_insn(may_goto, BPF_RAW_INSN(BPF_JMP | BPF_JCOND, 0, 0, 1 /* offset */, 0))
	: __clobber_all);
}

/* the JITs that support gotol */
#if defined(__TARGET_ARCH_x86) || defined(__TARGET_ARCH_arm64) || \
	defined(__TARGET_ARCH_powerpc) || defined(__TARGET_ARCH_s390) || \
	defined(__TARGET_ARCH_loongarch) || \
	(defined(__TARGET_ARCH_riscv) && __riscv_xlen == 64)

/* The patches turn 8200 divisions into 32800 insns, too far for a 16-bit offset. */
#define DIVS ".rept 8200; r7 /= r6; .endr;"

/* len is not 0 and mark is 0, which the verifier doesn't know */
#define FAR_JUMP(name, field)				\
__naked void name(void)					\
{							\
	asm volatile (					\
	"r6 = *(u32 *)(r1 + %[off]);"			\
	"r7 = 1;"					\
	"r0 = 1;"					\
	"if r6 == 0 goto 0f;"				\
	DIVS						\
	"r0 = 2;"					\
"0:	exit;"						\
	:						\
	: __imm_const(off, offsetof(struct __sk_buff, field)) \
	: __clobber_all);				\
}

SEC("tc")
__description("patch list: far jump, taken")
__success __retval(1)
__arch_x86_64
__arch_arm64
__xlated("3: if r6 == 0x0 goto pc+1")
__xlated("4: goto pc+1")
__xlated("5: gotol pc+32801")
FAR_JUMP(patch_list_far_jump_taken, mark)

SEC("tc")
__description("patch list: far jump, not taken")
__success __retval(2)
FAR_JUMP(patch_list_far_jump_not_taken, len)

/* The first jump is in range, 32766, until the second one, 32768, gets two more insns. */
SEC("tc")
__description("patch list: far jump over a far jump")
__success __retval(1)
__arch_x86_64
__arch_arm64
__xlated("3: if r6 == 0x0 goto pc+1")
__xlated("4: goto pc+1")
__xlated("5: gotol pc+32768")
__xlated("6: if r6 == 0x1 goto pc+1")
__xlated("7: goto pc+1")
__xlated("8: gotol pc+32768")
__naked void patch_list_far_jump_over_far_jump(void)
{
	asm volatile (
	"r6 = *(u32 *)(r1 + %[mark]);"
	"r7 = 1;"
	"r0 = 1;"
	"if r6 == 0 goto 0f;"
	"if r6 == 1 goto 1f;"
	".rept 8191; r7 /= r6; .endr;"
	"r0 = 2;"
"0:	r7 = 0;"
	"r0 = 1;"
	"exit;"
"1:	r0 = 3;"
	"exit;"
	:
	: __imm_const(mark, offsetof(struct __sk_buff, mark))
	: __clobber_all);
}

SEC("tc")
__description("patch list: far goto, far jump back, far may_goto")
__success __retval(3)
__naked void patch_list_far_loop(void)
{
	asm volatile (
	"r6 = *(u32 *)(r1 + %[len]);"
	"r7 = 1;"
	"r0 = 0;"
	"goto 1f;"
"0:	.8byte %[may_goto];"
	DIVS
	"r0 += 1;"
"1:	if r0 < 3 goto 0b;"
	"exit;"
	:
	: __imm_const(len, offsetof(struct __sk_buff, len)),
	  __imm_insn(may_goto, BPF_RAW_INSN(BPF_JMP | BPF_JCOND, 0, 0, 8202, 0))
	: __clobber_all);
}

/* The loop has no bound. The verifier adds may_goto at its head, the exit is far. */
#define FAR_GUARD(name, off, expect)				\
__naked __noinline __used static unsigned long name##_func(void) \
{							\
	asm volatile (					\
"0:	call %[bpf_get_prandom_u32];"			\
	"if r0 != 1 goto +1;"				\
	"goto 0b;"					\
	".rept 33000; r3 = 0; .endr;"			\
	"if r0 != 2 goto +1;"				\
	".8byte %[back];"				\
	"r1 = %[far_data] ll;"				\
	"r0 = *(u8 *)(r1 + " #off ");"			\
	"exit;"						\
	:						\
	: __imm(bpf_get_prandom_u32),			\
	  __imm_addr(far_data),				\
	  __imm_insn(back, BPF_JMP32_A(-33005))		\
	: __clobber_all);				\
}							\
SEC("tc") expect					\
__naked void name(void)					\
{							\
	asm volatile ("call " #name "_func; exit;" ::: __clobber_all); \
}

char far_data[8] SEC(".data.far") = { [7] = 9 };

FAR_GUARD(patch_list_far_guard, 7, __arch_x86_64 __arch_arm64 __success __retval(9))
FAR_GUARD(patch_list_far_guard_bad, 8, __failure __msg("invalid access to map value"))
#endif

/* the JITs that support gotox, as in verifier_gotox.c */
#if defined(__TARGET_ARCH_x86) || defined(__TARGET_ARCH_arm64) || \
	defined(__TARGET_ARCH_powerpc) || \
	(defined(__TARGET_ARCH_riscv) && __riscv_xlen == 64)
/*
 * An indirect jump to a patched insn must land on the first insn of its
 * patch. The load of pkt_type, which is 0, becomes a load and a mask. Behind
 * the load r0 still has bits of 255, and the result isn't 7.
 *
 * mark is 0, which the verifier doesn't know. So the division stays, never
 * runs, and its patch moves the target by 3 insns. The old index of the target
 * is the 'goto +1' of that patch, which goes to the exit with 255 in r0.
 */
SEC("socket")
__description("patch list: indirect jump to a patched insn")
__success __retval(7)
__load_if_JITed()
__naked void patch_list_indirect(void)
{
	asm volatile ("					\
	.pushsection .jumptables,\"\",@progbits;	\
jt0_%=:							\
	.quad l1_%= - socket;				\
	.quad l0_%= - socket;				\
	.size jt0_%=, 16;				\
	.global jt0_%=;					\
	.popsection;					\
	r2 = *(u32 *)(r1 + %[mark]);			\
	r2 &= 8;					\
	r3 = jt0_%= ll;					\
	r3 += r2;					\
	r3 = *(u64 *)(r3 + 0);				\
	r0 = 255;					\
	.8byte %[gotox_r3];				\
l0_%=:							\
	r0 /= r2;					\
	exit;						\
l1_%=:							\
	r0 = *(u32 *)(r1 + %[pkt_type]);		\
	r0 += 7;					\
	exit;						\
"	:
	: __imm_const(mark, offsetof(struct __sk_buff, mark)),
	  __imm_const(pkt_type, offsetof(struct __sk_buff, pkt_type)),
	  __imm_insn(gotox_r3, BPF_RAW_INSN(BPF_JMP | BPF_JA | BPF_X, BPF_REG_3, 0, 0, 0))
	: __clobber_all);
}
#else
SEC("socket")
__description("patch list: indirect jump to a patched insn")
__skip("the JIT does not support gotox")
__success
int patch_list_indirect(void)
{
	return 0;
}
#endif

/*
 * When the time is up may_goto goes to the landing pad, which follows the prog: over 8192
 * divisions, 32768 insns once each of them is guarded by a patch of 4 insns. That does not fit
 * 16 bits.
 */
SEC("raw_tp")
__description("patch list: far may_goto")
__arch_x86_64
__arch_arm64
__success
__xlated("4: may_goto pc+32770")
__xlated("...")
__xlated("32774: exit")
__xlated("32775: r0 = 0")
__xlated("32776: exit")
__naked void patch_list_may_goto_far(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r1 = r0;					\
	r6 = 0;						\
	.8byte %[may_goto];				\
	.rept 8192;					\
	r0 /= r1;					\
	.endr;						\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32),
	  __imm_insn(may_goto, BPF_RAW_INSN(BPF_JMP | BPF_JCOND, 0, 0, 8192 /* offset */, 0))
	: __clobber_all);
}

/*
 * The aux data follows its insn: the verifier still knows which insn loads
 * from the ctx when the dead code and the nops in front of it are gone.
 */
SEC("socket")
__description("patch list: ctx access behind removed insns")
__success __retval(50) /* TEST_DATA_LEN without the Ethernet header */
__naked void patch_list_ctx_behind_removed(void)
{
	asm volatile (
	"r0 = 0;"
	"if r0 == 0 goto l0_%=;"
	"r0 = 1;"
	"r0 = 2;"
"l0_%=:"
	"goto +0;"
	"r0 = *(u32 *)(r1 + %[len]);"
	"exit;"
	:
	: __imm_const(len, offsetof(struct __sk_buff, len))
	: __clobber_all);
}

__naked __noinline __used
static unsigned long patch_list_loop_at_start(void)
{
	asm volatile (
"l0_%=:"
	"r1 += -1;"
	".8byte %[may_goto];"
	"if r1 != 0 goto l0_%=;"
	"r0 = 0;"
	"exit;"
	:
	: __imm_insn(may_goto, BPF_RAW_INSN(BPF_JMP | BPF_JCOND, 0, 0, 1 /* offset */, 0))
	: __clobber_all);
}

#define INSERT_IN_FRONT					\
	asm volatile (					\
	"r1 = 3;"					\
	"r2 = %[patch_list_loop_at_start] ll;"		\
	"r3 = 0;"					\
	"r4 = 0;"					\
	"call %[bpf_loop];"				\
	"exit;"						\
	:						\
	: __imm_addr(patch_list_loop_at_start),		\
	  __imm(bpf_loop)				\
	: __clobber_all)

/*
 * The check of the time of may_goto goes in front of the callback of bpf_loop().
 * The call of the inlined bpf_loop() lands on the check, the jump to the first
 * insn of the callback behind it.
 * This is the code for the JITs that support the timed may_goto and unwind programs: the callback
 * can unwind at its may_goto, so the inlined bpf_loop() has a landing pad, and the callback has
 * one after its last insn.
 */
SEC("raw_tp")
__description("patch list: call of and jump to an insn with insns inserted in front")
__arch_x86_64
__arch_arm64
__success
__xlated("22: call pc+10")
__xlated("23: cancel_goto pc-15")
__xlated("...")
__xlated("32: exit")
__xlated("33: may_goto_read r0")
__xlated("34: r0 &= 1")
__xlated("35: if r0 == 0x0 goto pc+1")
__xlated("36: exit")
__xlated("37: r1 += -1")
__xlated("38: may_goto pc+3")
__xlated("39: if r1 != 0x0 goto pc-3")
__xlated("40: r0 = 0")
__xlated("41: exit")
__xlated("42: r0 = 0")
__xlated("43: r2 = 0")
__xlated("44: cancel_exit")
__naked void patch_list_insert_in_front(void)
{
	INSERT_IN_FRONT;
}

/* The JITs that do not unwind programs: the callback cannot unwind, and its may_goto jumps */
SEC("raw_tp")
__description("patch list: call of and jump to an insn with insns inserted in front, no pads")
__arch_s390x
__arch_riscv64
__arch_loongarch
__success
__xlated("24: call pc+15")
__xlated("...")
__xlated("39: exit")
__xlated("40: call bpf_get_current_task")
__xlated("41: r0 += ")
__xlated("42: r0 = *(u64 *)(r0 +0)")
__xlated("43: r0 &= 1")
__xlated("44: if r0 == 0x0 goto pc+1")
__xlated("45: exit")
__xlated("46: r1 += -1")
__xlated("...")
__xlated("58: if r1 != 0x0 goto pc-13")
__xlated("59: r0 = 0")
__xlated("60: exit")
__naked void patch_list_insert_in_front_no_pads(void)
{
	INSERT_IN_FRONT;
}

__naked __noinline __used
static unsigned long patch_list_never_called(void)
{
	asm volatile (
	"r0 = 100;"
	"exit;"
	);
}

__naked __noinline __used
static unsigned long patch_list_nop_add1(void)
{
	asm volatile (
	"goto +0;"
	"r0 = r1;"
	"r0 += 1;"
	"exit;"
	);
}

/*
 * A function goes away as dead code, the one behind it loses its first insn,
 * and the caller both loses and gets insns in front of the call.
 */
SEC("socket")
__description("patch list: call over removed and patched insns")
__success __retval(11)
__naked void patch_list_call_over_removed(void)
{
	asm volatile (
	"r1 = 1;"
	"if r1 == 1 goto l0_%=;"
	"call patch_list_never_called;"
"l0_%=:"
	"goto +0;"
	"r2 = 2;"
	"r0 = 12;"
	"r0 /= r2;"
	"r6 = r0;"
	"r1 = 4;"
	"call patch_list_nop_add1;"
	"r0 += r6;"
	"exit;"
	::: __clobber_all);
}

/*
 * A goto or a may_goto that jumps over nops only is a nop. The nops are not
 * dead code: may_goto falls through to its nop, 'if' jumps to the other one.
 */
SEC("raw_tp")
__description("patch list: may_goto over a nop")
__success
__xlated("0: r0 = 1")
__xlated("1: exit")
__naked void patch_list_may_goto_over_nop(void)
{
	asm volatile (
	".8byte %[may_goto];"
	"goto +0;"
	"r0 = 1;"
	"exit;"
	:
	: __imm_insn(may_goto, BPF_RAW_INSN(BPF_JMP | BPF_JCOND, 0, 0, 1 /* offset */, 0))
	: __clobber_all);
}

SEC("raw_tp")
__description("patch list: goto over a nop")
__success
__xlated("0: r0 = *(u64 *)(r1 +0)")
__xlated("1: if r0 == 0x0 goto pc+0")
__xlated("2: r0 = 1")
__xlated("3: exit")
__naked void patch_list_goto_over_nop(void)
{
	asm volatile (
	"r0 = *(u64 *)(r1 + 0);"
	"if r0 == 0 goto l0_%=;"
	"goto l1_%=;"
"l0_%=:"
	"goto +0;"
"l1_%=:"
	"r0 = 1;"
	"exit;"
	::: __clobber_all);
}

/* this goto also jumps over an insn that stays */
SEC("raw_tp")
__description("patch list: goto over a nop and an insn")
__success
__xlated("0: r0 = *(u64 *)(r1 +0)")
__xlated("1: if r0 == 0x0 goto pc+1")
__xlated("2: goto pc+1")
__xlated("3: r0 = 1")
__xlated("4: exit")
__naked void patch_list_goto_over_nop_and_insn(void)
{
	asm volatile (
	"r0 = *(u64 *)(r1 + 0);"
	"if r0 == 0 goto l0_%=;"
	"goto l1_%=;"
"l0_%=:"
	"goto +0;"
	"r0 = 1;"
"l1_%=:"
	"exit;"
	::: __clobber_all);
}

/*
 * Load skb->ifindex where a mispredicted path through l1 has a scalar instead
 * of the ctx, so that the verifier puts a barrier in front of the load. The
 * load becomes a second patch of 3 insns behind the barrier, and its jump must
 * still skip one insn. Only a prog without CAP_PERFMON gets the barrier.
 */
SEC("socket")
__description("patch list: second patch with a jump behind a barrier")
__success __success_unpriv
__caps_unpriv(CAP_BPF)
#ifdef SPEC_V1
__xlated_unpriv("nospec")
__xlated_unpriv("r0 = *(u64 *)(r2 +{{[0-9]+}})")
__xlated_unpriv("if r0 == 0x0 goto pc+1")
__xlated_unpriv("r0 = *(u32 *)(r0 +{{[0-9]+}})")
__xlated_unpriv("exit")
#endif
__naked void patch_list_second_patch_jump(void)
{
	asm volatile ("					\
	r8 = 0;						\
	r8 ^= r8;					\
	r9 = 0;						\
	r9 ^= r9;					\
	r0 = 0;						\
	r2 = r1;					\
	if r8 != 0 goto l1_%=;				\
	goto l2_%=;					\
l1_%=:	if r9 == 0 goto l3_%=;				\
	r2 = r0;					\
l2_%=:	r0 = *(u32 *)(r2 + %[ifindex]);			\
	goto l4_%=;					\
l3_%=:	r0 = 0;						\
l4_%=:	exit;						\
"	:
	: __imm_const(ifindex, offsetof(struct __sk_buff, ifindex))
	: __clobber_all);
}

char _license[] SEC("license") = "GPL";
