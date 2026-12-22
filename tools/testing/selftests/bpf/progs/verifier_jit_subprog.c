// SPDX-License-Identifier: GPL-2.0
#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include "../../../include/linux/filter.h"
#include "bpf_misc.h"

#if defined(__TARGET_ARCH_x86) || defined(__TARGET_ARCH_arm64)

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1);
} arena SEC(".maps");

__u64 arena_val SEC(".addr_space.1") = 42;
unsigned long unknown_one = 1;
unsigned long unknown_zero;

#define __subprog __naked __noinline __used static unsigned long

/* It overwrites r6 - r9 and the stack below the frame of its caller, and returns *r1 */
__subprog callee(void)
{
	asm volatile (
		"r6 = 6; r7 = 7; r8 = 8; r9 = 9;"
		"*(u64 *)(r10 - 8) = r6;"
		"*(u64 *)(r10 - 16) = r6;"
		"r0 = *(u64 *)(r1 + 0);"
		"exit;"
	);
}

__subprog jumps(void)
{
	asm volatile (
		"r6 = 1; r7 = 1; r8 = 1; r9 = 1;"
		"*(u64 *)(r10 - 8) = r9;"
		"call callee;"
		"exit;"
	);
}

SEC("tc")
__description("call in tail position is a jump")
__success __retval(10042)
__arch_x86_64
__jited("func #1")
__jited("...")
__jited("	nopl	(%rax,%rax)")
__jited("	pushq	%rbp")
__jited("...")
__jited("	popq	%rbx")
__jited("	leave")
__jited("	jmp	0x{{.*}}")
__arch_arm64
__jited("func #1")
__jited("...")
__jited("	stp	x29, x30, [sp, #-0x40]!")
__jited("	mov	x29, sp")
__jited("...")
__jited("	ldp	x29, x30, [sp], #0x40")
__naked void tail_position(void)
{
	asm volatile (
		"r6 = 1000; r7 = 2000; r8 = 3000; r9 = 4000;"
		"*(u64 *)(r10 - 8) = 42;"
		"r1 = r10;"
		"r1 += -8;"
		"call jumps;"
		"r0 += r6; r0 += r7; r0 += r8; r0 += r9;"
		"exit;"
		::: __clobber_all
	);
}

__subprog passes_fp(void)
{
	asm volatile ("*(u64 *)(r10 - 8) = 42; r1 = r10; r1 += -8; call callee; exit;");
}

SEC("tc")
__description("call in tail position gets a pointer to the stack")
__success __retval(42)
__arch_x86_64
__jited("func #1")
__jited("...")
__jited("	callq	0x{{.*}}")
__jited("	leave")
__arch_arm64
__naked void tail_position_fp(void)
{
	asm volatile ("call passes_fp; exit;" ::: __clobber_all);
}

__subprog load_arena(void)
{
	asm volatile (
		"r1 = %[arena_val] ll;"
		".8byte %[cast];" /* r1 = addr_space_cast(r1, 0, 1) */
		"r0 = *(u64 *)(r1 + 0);"
		"exit;"
		:
		: __imm_addr(arena_val),
		  __imm_insn(cast, BPF_RAW_INSN(BPF_ALU64 | BPF_MOV | BPF_X, BPF_REG_1, BPF_REG_1,
						BPF_ADDR_SPACE_CAST, 1))
	);
}

__subprog arena_cb(void)
{
	asm volatile ("r6 = r2; call load_arena; *(u64 *)(r6 + 0) = r0; r0 = 0; exit;");
}

SEC("tc")
__description("callback loads the arena base for a subprog")
__success __retval(42)
__arch_x86_64 __arch_arm64
__naked void arena_callback(void)
{
	asm volatile (
		"*(u64 *)(r10 - 8) = 0;"
		"r1 = 1;"
		"r2 = %[arena_cb] ll;"
		"r3 = r10;"
		"r3 += -8;"
		/* unknown flags, bpf_loop() is not inlined */
		"r4 = %[unknown_zero] ll;"
		"r4 = *(u64 *)(r4 + 0);"
		"call %[bpf_loop];"
		"r0 = *(u64 *)(r10 - 8);"
		"exit;"
		:
		: __imm_addr(arena_cb),
		  __imm_addr(unknown_zero),
		  __imm(bpf_loop)
		: __clobber_all
	);
}

SEC("tc")
__description("jump to the second insn of a pair")
__success __retval(116)
__arch_x86_64
__jited("	leaq	0x8(%rdi), %rsi")
__arch_arm64
__naked void jump_into_pair(void)
{
	asm volatile (
		"r7 = %[unknown_one] ll;"
		"r7 = *(u64 *)(r7 + 0);"
		"r1 = 100;"
		"r2 = r1;"
		"r2 += 8;"
		"r3 = r2;"
		"if r7 == 1 goto 1f;"
		"r3 = r1;"
	"1:"	"r3 += 8;"
		"r0 = r3;"
		"r4 = r7;"
		/* ZF is set at 2: */
		"if r7 == 1 goto 2f;"
		"r4 &= 3;"
	"2:"	"if r4 != 0 goto 3f;"
		"r0 = 1;"
	"3:"	"exit;"
		:
		: __imm_addr(unknown_one)
		: __clobber_all
	);
}

#else

SEC("tc")
__skip("not supported")
__success
int jit_subprog(void)
{
	return 0;
}

#endif

char _license[] SEC("license") = "GPL";
