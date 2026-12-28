// SPDX-License-Identifier: GPL-2.0

#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>
#include "bpf_misc.h"
#include <bpf_arena_common.h>

#if (defined(__TARGET_ARCH_arm64) || defined(__TARGET_ARCH_x86) || \
	(defined(__TARGET_ARCH_riscv) && __riscv_xlen == 64) || \
	defined(__TARGET_ARCH_arm) || defined(__TARGET_ARCH_s390) || \
	defined(__TARGET_ARCH_loongarch)) && \
	(__clang_major__ >= 18 || defined(__BPF_FEATURE_LDSX))

SEC("socket")
__description("LDSX, S8")
__success __success_unpriv __retval(-2)
__naked void ldsx_s8(void)
{
	asm volatile (
	"r1 = 0x3fe;"
	"*(u64 *)(r10 - 8) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s8 *)(r10 - 8);"
#else
	"r0 = *(s8 *)(r10 - 1);"
#endif
	"exit;"
	::: __clobber_all);
}

SEC("socket")
__description("LDSX, S16")
__success __success_unpriv __retval(-2)
__naked void ldsx_s16(void)
{
	asm volatile (
	"r1 = 0x3fffe;"
	"*(u64 *)(r10 - 8) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s16 *)(r10 - 8);"
#else
	"r0 = *(s16 *)(r10 - 2);"
#endif
	"exit;"
	::: __clobber_all);
}

SEC("socket")
__description("LDSX, S32")
__success __success_unpriv __retval(-1)
__naked void ldsx_s32(void)
{
	asm volatile (
	"r1 = 0xfffffffe;"
	"*(u64 *)(r10 - 8) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s32 *)(r10 - 8);"
#else
	"r0 = *(s32 *)(r10 - 4);"
#endif
	"r0 >>= 1;"
	"exit;"
	::: __clobber_all);
}

SEC("socket")
__description("LDSX, S8 range checking, privileged")
__log_level(2) __success __retval(1)
__msg("R1=scalar(smin=smin32=-128,smax=smax32=127)")
__naked void ldsx_s8_range_priv(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"*(u64 *)(r10 - 8) = r0;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r1 = *(s8 *)(r10 - 8);"
#else
	"r1 = *(s8 *)(r10 - 1);"
#endif
	/* r1 with s8 range */
	"if r1 s> 0x7f goto l0_%=;"
	"if r1 s< -0x80 goto l0_%=;"
	"r0 = 1;"
"l1_%=:"
	"exit;"
"l0_%=:"
	"r0 = 2;"
	"goto l1_%=;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("socket")
__description("LDSX, S16 range checking")
__success __success_unpriv __retval(1)
__naked void ldsx_s16_range(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"*(u64 *)(r10 - 8) = r0;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r1 = *(s16 *)(r10 - 8);"
#else
	"r1 = *(s16 *)(r10 - 2);"
#endif
	/* r1 with s16 range */
	"if r1 s> 0x7fff goto l0_%=;"
	"if r1 s< -0x8000 goto l0_%=;"
	"r0 = 1;"
"l1_%=:"
	"exit;"
"l0_%=:"
	"r0 = 2;"
	"goto l1_%=;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("socket")
__description("LDSX, S32 range checking")
__success __success_unpriv __retval(1)
__naked void ldsx_s32_range(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"*(u64 *)(r10 - 8) = r0;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r1 = *(s32 *)(r10 - 8);"
#else
	"r1 = *(s32 *)(r10 - 4);"
#endif
	/* r1 with s16 range */
	"if r1 s> 0x7fffFFFF goto l0_%=;"
	"if r1 s< -0x80000000 goto l0_%=;"
	"r0 = 1;"
"l1_%=:"
	"exit;"
"l0_%=:"
	"r0 = 2;"
	"goto l1_%=;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("xdp")
__description("LDSX, xdp s32 xdp_md->data")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_1(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[xdp_md_data]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(xdp_md_data, offsetof(struct xdp_md, data))
	: __clobber_all);
}

SEC("xdp")
__description("LDSX, xdp s32 xdp_md->data_end")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_2(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[xdp_md_data_end]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(xdp_md_data_end, offsetof(struct xdp_md, data_end))
	: __clobber_all);
}

SEC("xdp")
__description("LDSX, xdp s32 xdp_md->data_meta")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_3(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[xdp_md_data_meta]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(xdp_md_data_meta, offsetof(struct xdp_md, data_meta))
	: __clobber_all);
}

SEC("tcx/ingress")
__description("LDSX, tcx s32 __sk_buff->data")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_4(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[sk_buff_data]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(sk_buff_data, offsetof(struct __sk_buff, data))
	: __clobber_all);
}

SEC("tcx/ingress")
__description("LDSX, tcx s32 __sk_buff->data_end")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_5(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[sk_buff_data_end]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(sk_buff_data_end, offsetof(struct __sk_buff, data_end))
	: __clobber_all);
}

SEC("tcx/ingress")
__description("LDSX, tcx s32 __sk_buff->data_meta")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_6(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[sk_buff_data_meta]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(sk_buff_data_meta, offsetof(struct __sk_buff, data_meta))
	: __clobber_all);
}

SEC("flow_dissector")
__description("LDSX, flow_dissector s32 __sk_buff->data")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_7(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[sk_buff_data]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(sk_buff_data, offsetof(struct __sk_buff, data))
	: __clobber_all);
}

SEC("flow_dissector")
__description("LDSX, flow_dissector s32 __sk_buff->data_end")
__failure __msg("invalid bpf_context access")
__naked void ldsx_ctx_8(void)
{
	asm volatile (
	"r2 = *(s32 *)(r1 + %[sk_buff_data_end]);"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(sk_buff_data_end, offsetof(struct __sk_buff, data_end))
	: __clobber_all);
}

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1);
} arena SEC(".maps");

SEC("syscall")
__description("Arena LDSX Disasm")
__success
__arch_x86_64
__jited("movslq	0x10(%rax,%r12), %r14")
__jited("movswq	0x18(%rax,%r12), %r14")
__jited("movsbq	0x20(%rax,%r12), %r14")
__jited("movslq	0x10(%rdi,%r12), %r15")
__jited("movswq	0x18(%rdi,%r12), %r15")
__jited("movsbq	0x20(%rdi,%r12), %r15")
__arch_arm64
__jited("add	x11, x28, #0x10")
__jited("ldrsw	x21, [x11, w8, uxtw]")
__jited("add	x11, x28, #0x18")
__jited("ldrsh	x21, [x11, w8, uxtw]")
__jited("add	x11, x28, #0x20")
__jited("ldrsb	x21, [x11, w8, uxtw]")
__jited("add	x11, x28, #0x10")
__jited("ldrsw	x22, [x11, w0, uxtw]")
__jited("add	x11, x28, #0x18")
__jited("ldrsh	x22, [x11, w0, uxtw]")
__jited("add	x11, x28, #0x20")
__jited("ldrsb	x22, [x11, w0, uxtw]")
__arch_riscv64
__jited("add	t2, t6, s7")
__jited("lw	s3, 0x10(t2)")
__jited("add	t2, t6, s7")
__jited("lh	s3, 0x18(t2)")
__jited("add	t2, t6, s7")
__jited("lb	s3, 0x20(t2)")
__jited("add	t2, a0, s7")
__jited("lw	s4, 0x10(t2)")
__jited("add	t2, a0, s7")
__jited("lh	s4, 0x18(t2)")
__jited("add	t2, a0, s7")
__jited("lb	s4, 0x20(t2)")
__arch_loongarch
__jited("add.d	$t2, $a5, $s6")
__jited("ld.w	$s2, $t2, 16")
__jited("add.d	$t2, $a5, $s6")
__jited("ld.h	$s2, $t2, 24")
__jited("add.d	$t2, $a5, $s6")
__jited("ld.b	$s2, $t2, 32")
__jited("add.d	$t2, $a0, $s6")
__jited("ld.w	$s3, $t2, 16")
__jited("add.d	$t2, $a0, $s6")
__jited("ld.h	$s3, $t2, 24")
__jited("add.d	$t2, $a0, $s6")
__jited("ld.b	$s3, $t2, 32")
__naked void arena_ldsx_disasm(void *ctx)
{
	asm volatile (
	"r1 = %[arena] ll;"
	"r2 = 0;"
	"r3 = 1;"
	"r4 = %[numa_no_node];"
	"r5 = 0;"
	"call %[bpf_arena_alloc_pages];"
	"r0 = addr_space_cast(r0, 0, 1);"
	"r1 = r0;"
	"r8 = *(s32 *)(r0 + 16);"
	"r8 = *(s16 *)(r0 + 24);"
	"r8 = *(s8  *)(r0 + 32);"
	"r9 = *(s32 *)(r1 + 16);"
	"r9 = *(s16 *)(r1 + 24);"
	"r9 = *(s8  *)(r1 + 32);"
	"r0 = 0;"
	"exit;"
	:: __imm(bpf_arena_alloc_pages),
	   __imm_addr(arena),
	   __imm_const(numa_no_node, NUMA_NO_NODE)
	:  __clobber_all
	);
}

/*
 * The store faults. Where the JIT can unwind that ends the prog, with the value of an unwound prog
 * of its type, -ECANCELED. Elsewhere the store is skipped, and the load that follows reads 0.
 */
#if defined(__TARGET_ARCH_x86) || defined(__TARGET_ARCH_arm64)
#define ARENA_FAULT_RETVAL	-125
#else
#define ARENA_FAULT_RETVAL	0
#endif

SEC("syscall")
__description("Arena LDSX Exception")
__success __retval(ARENA_FAULT_RETVAL)
__arch_x86_64
__arch_arm64
__arch_riscv64
__arch_loongarch
__naked void arena_ldsx_exception(void *ctx)
{
	asm volatile (
	"r1 = %[arena] ll;"
	"r0 = 0xdeadbeef;"
	"r0 = addr_space_cast(r0, 0, 1);"
	"r1 = 0x3fe;"
	"*(u64 *)(r0 + 0) = r1;"
	"r0 = *(s8 *)(r0 + 0);"
	"exit;"
	:
	:  __imm_addr(arena)
	:  __clobber_all
	);
}

SEC("syscall")
__description("Arena LDSX, S8")
__success __retval(-1)
__arch_x86_64
__arch_arm64
__arch_riscv64
__arch_loongarch
__naked void arena_ldsx_s8(void *ctx)
{
	asm volatile (
	"r1 = %[arena] ll;"
	"r2 = 0;"
	"r3 = 1;"
	"r4 = %[numa_no_node];"
	"r5 = 0;"
	"call %[bpf_arena_alloc_pages];"
	"r0 = addr_space_cast(r0, 0, 1);"
	"r1 = 0x3fe;"
	"*(u64 *)(r0 + 0) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s8 *)(r0 + 0);"
#else
	"r0 = *(s8 *)(r0 + 7);"
#endif
	"r0 >>= 1;"
	"exit;"
	:: __imm(bpf_arena_alloc_pages),
	   __imm_addr(arena),
	   __imm_const(numa_no_node, NUMA_NO_NODE)
	:  __clobber_all
	);
}

SEC("syscall")
__description("Arena LDSX, S16")
__success __retval(-1)
__arch_x86_64
__arch_arm64
__arch_riscv64
__arch_loongarch
__naked void arena_ldsx_s16(void *ctx)
{
	asm volatile (
	"r1 = %[arena] ll;"
	"r2 = 0;"
	"r3 = 1;"
	"r4 = %[numa_no_node];"
	"r5 = 0;"
	"call %[bpf_arena_alloc_pages];"
	"r0 = addr_space_cast(r0, 0, 1);"
	"r1 = 0x3fffe;"
	"*(u64 *)(r0 + 0) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s16 *)(r0 + 0);"
#else
	"r0 = *(s16 *)(r0 + 6);"
#endif
	"r0 >>= 1;"
	"exit;"
	:: __imm(bpf_arena_alloc_pages),
	   __imm_addr(arena),
	   __imm_const(numa_no_node, NUMA_NO_NODE)
	:  __clobber_all
	);
}

SEC("syscall")
__description("Arena LDSX, S32")
__success __retval(-1)
__arch_x86_64
__arch_arm64
__arch_riscv64
__arch_loongarch
__naked void arena_ldsx_s32(void *ctx)
{
	asm volatile (
	"r1 = %[arena] ll;"
	"r2 = 0;"
	"r3 = 1;"
	"r4 = %[numa_no_node];"
	"r5 = 0;"
	"call %[bpf_arena_alloc_pages];"
	"r0 = addr_space_cast(r0, 0, 1);"
	"r1 = 0xfffffffe;"
	"*(u64 *)(r0 + 0) = r1;"
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	"r0 = *(s32 *)(r0 + 0);"
#else
	"r0 = *(s32 *)(r0 + 4);"
#endif
	"r0 >>= 1;"
	"exit;"
	:: __imm(bpf_arena_alloc_pages),
	   __imm_addr(arena),
	   __imm_const(numa_no_node, NUMA_NO_NODE)
	:  __clobber_all
	);
}

/* to retain debug info for BTF generation */
void kfunc_root(void)
{
	bpf_arena_alloc_pages(0, 0, 0, 0, 0);
}

#else

SEC("socket")
__description("cpuv4 is not supported by compiler or jit, use a dummy test")
__skip("cpuv4 is not supported by compiler or jit")
__success
int dummy_test(void)
{
	return 0;
}

#endif

char _license[] SEC("license") = "GPL";
