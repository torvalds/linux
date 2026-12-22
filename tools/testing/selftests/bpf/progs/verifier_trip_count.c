// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2026 Meta Platforms, Inc. and affiliates. */

#include <linux/bpf.h>
#include <stdbool.h>
#include <stdint.h>
#include <bpf/bpf_helpers.h>
#include "../../../include/linux/filter.h"
#include "bpf_misc.h"
#include "bpf_kfuncs.h"
#include "bpf_compiler.h"

/* The state at insn @at has @min..@max in @xreg */
#define RANGE(at, xreg, min, max)	"to " at ": " RANGE_TOO(xreg, min, max)
#define RANGE_TOO(xreg, min, max)						\
	"{{.*}}" xreg "={{[a-z_?0]+[(]([^)]*,)?}}smin={{([a-z0-9]+=)*}}" #min	\
	",smax={{([a-z0-9]+=)*}}" #max "{{[,)]}}"

/* No may_goto. __not_msg() searches only between the __msg() before it and the next one. */
#define NO_GUARD	__not_msg("has no trip count")
#define COUNT(n)	NO_GUARD __msg("has trip count " #n "{{$}}") NO_GUARD
#define ANY_COUNT	NO_GUARD __msg("has trip count") NO_GUARD
#define ONCE		NO_GUARD
#define NO_COUNT	__msg("has no trip count")

#define COND_TEST(name, _initial, _step, _bound, msg, body)                     \
SEC("xdp")                                                                      \
__success                                                                       \
__log_level(2)                                                                  \
__flag(BPF_F_TEST_STATE_FREQ)                                                   \
msg                                                                             \
__naked void name(void)                                                         \
{                                                                               \
	asm volatile (                                                          \
		"r6 = %[initial] ll;"                                           \
		"r7 = %[bound] ll;"                                             \
		"r9 = 0;"                                                       \
		body                                                            \
		"2: r0 = 0;"                                                    \
		"exit;"                                                         \
		:                                                               \
		: __imm_const(initial, _initial),                               \
		  __imm_const(step, _step),                                     \
		  __imm_const(bound, _bound)                                    \
		: __clobber_all);                                               \
}

/* Optional assembly runs before the tested condition, preserving its latch. */
#define PRE__COND_TEST(name, op, initial, step, bound, msg, ...)                 \
	COND_TEST(name, initial, step, bound, msg,                              \
		"1: r8 = %[step] ll;" __VA_ARGS__                               \
		"if r6 " op " r7 goto 2f;"                                      \
		"r6 += r8;"                                                     \
		"goto 1b;")

#define POST_COND_TEST(name, op, initial, step, bound, msg, ...)                \
	COND_TEST(name, initial, step, bound, msg,                              \
		"1: r8 = %[step] ll;" __VA_ARGS__                               \
		"r6 += r8;"                                                     \
		"if r6 " op " r7 goto 1b;")

/*
 * Leave the loop in trip 8. r9 moves with the trip index, so a jump on r9 gives a trip count.
 * r3 is r9 at run time. An atomic add hides that, so the tested condition alone gives the count.
 */
#define LIMIT_ITERATIONS							\
	"r9 += 1; *(u64 *)(r10 - 24) = 0; lock *(u64 *)(r10 - 24) += r9;"	\
	"r3 = *(u64 *)(r10 - 24); if r3 & 8 goto 2f;"

#define PRE__COND_TEST2(name, op, initial, step, bound, msg)                     \
	PRE__COND_TEST(name, op, initial, step, bound, msg, LIMIT_ITERATIONS)

#define POST_COND_TEST32(name, op, initial, step, bound, msg)                    \
	COND_TEST(name, initial, step, bound, msg,                              \
		"1: r8 = %[step] ll;" LIMIT_ITERATIONS                           \
		"w6 += w8;"                                                     \
		"if w6 " op " w7 goto 1b;")

#define ITER_U64_MAX (~0ULL)
#define ITER_S64_MAX ((1ULL << 63) - 1)
#define ITER_S64_MIN (1ULL << 63)
#define ITER_U32_MAX ((1ULL << 32) - 1)

struct map_val {
	char foo[1024];
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1);
	__type(key, int);
	__type(value, struct map_val);
} map SEC(".maps");

typeof(map) other_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, int);
	__type(value, __u64);
} small_map SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 4096);
} ringbuf SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY_OF_MAPS);
	__uint(max_entries, 1);
	__type(key, int);
	__type(value, int);
	__array(values, struct {
		__uint(type, BPF_MAP_TYPE_ARRAY);
		__uint(map_flags, BPF_F_INNER_MAP);
		__uint(max_entries, 1);
		__type(key, int);
		__type(value, struct map_val);
	});
} outer_map SEC(".maps");

struct bpf_iter__bpf_map_elem {
	struct bpf_iter_meta *meta;
	struct bpf_map *map;
	void *key;
	void *value;
};

SEC("xdp")
__success
__log_level(2)
__msg("loop at 1 has trip count 11{{$}}")
__naked void simple_loop1(void)
{
	asm volatile ("					\
	r0 = 0;						\
loop_%=:						\
	if r0 == 10 goto exit_%=;			\
	r0 += 1;					\
	goto loop_%=;					\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 2 has trip count 11{{$}}")
__naked void indirect_write_deletes_equation(void)
{
	asm volatile ("					\
	r0 = 0;						\
	*(u64 *)(r10 - 8) = r0;				\
loop_%=:						\
	r0 = *(u64 *)(r10 - 8);				\
	if r0 == 10 goto exit_%=;			\
	r0 += 1;					\
	*(u64 *)(r10 - 8) = r0;				\
	r1 = r10;					\
	r1 += -8;					\
	*(u64 *)(r1 + 0) = r0;				\
	goto loop_%=;					\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/* Even a no-op global callee can be freplaced with one that writes to *p. */
__noinline int global_noop_counter(__u64 *p)
{
	return 0;
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 3 has trip count 3{{$}}")
__naked void global_call_deletes_equation(void)
{
	asm volatile (
	"r0 = 0;"
	"*(u64 *)(r10 - 8) = r0;"
	"r6 = 0;"
"1:"
	"r0 = *(u64 *)(r10 - 8);"
	"r0 += 1;"
	"*(u64 *)(r10 - 8) = r0;"
	"r1 = r10;"
	"r1 += -8;"
	"call global_noop_counter;"
	"r6 += 1;"
	"if r6 < 3 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 2 has trip count 11{{$}}")
__naked void simple_loop2(void)
{
	asm volatile ("					\
	r0 = 0;						\
	*(u64 *)(r10 - 8) = r0;				\
loop_%=:						\
	r0 = *(u64 *)(r10 - 8);				\
	if r0 == 10 goto exit_%=;			\
	r0 = *(u64 *)(r10 - 8);				\
	r0 += 1;					\
	*(u64 *)(r10 - 8) = r0;				\
	goto loop_%=;					\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 2 has trip count 3{{$}}")
__naked void meet_agrees(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r1 = 0;						\
1:							\
	if r1 == 2 goto 3f;				\
	if r0 == 7 goto 2f;				\
	r1 += 1;					\
	goto 1b;					\
2:							\
	r1 += 1;					\
	goto 1b;					\
3:							\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("xdp")
__success __retval(0)
__log_level(2)
__msg("loop at 1 has no trip count")
__naked void meet_disagrees(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:							\
	if r6 == 2 goto 3f;				\
	call %[bpf_get_prandom_u32];			\
	if r0 == 7 goto 1b;				\
	r6 += 1;					\
	goto 1b;					\
3:							\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/* A loop with no 32-bit insns can count down and store the carry */
#define CARRY_TEST(name, initial, minus_step, msg)				\
	COND_TEST(name, initial, 0, minus_step, msg,				\
		"1: r6 <<= 32; r6 >>= 32; r6 += r7;"				\
		"r2 = r6; r2 <<= 32; r2 >>= 32;"				\
		"r3 = 1; if r2 != r6 goto 3f; r3 = 0;"				\
		"3: if r3 != 0 goto 1b;")

CARRY_TEST(carry_step_1, 33, 0xffffffffULL, COUNT(34))
CARRY_TEST(carry_step_3, 100, 0xfffffffdULL, COUNT(34))
CARRY_TEST(carry_step_0, 33, 0x100000000ULL, NO_COUNT)

/* Or it counts up until there is a carry */
COND_TEST(carry_ends_loop, 0xffffffdeULL, 0, 1, COUNT(34),
	  "1: r6 <<= 32; r6 >>= 32; r6 += r7;"
	  "r2 = r6; r2 <<= 32; r2 >>= 32;"
	  "if r2 == r6 goto 1b;")

/* Two entries have two bounds. The @test of r6 and its low 32 bits is not true. */
#define OTHER_JUMP_TEST(name, initial, test)					\
SEC("xdp")									\
__success									\
__log_level(2)									\
ANY_COUNT									\
__naked void name(void)								\
{										\
	asm volatile (								\
	"call %[bpf_get_prandom_u32];"						\
	"r9 = 20; r5 = r10;"							\
	"if r0 > 5 goto 1f;"							\
	"r9 = 40; r5 = 0;"							\
"1:	r8 = 0; r4 = 0; r6 = " #initial " ll;"					\
"2:	r6 += -1; r7 = r6; r7 <<= 32; r7 >>= 32;"				\
	"if " test " goto 3f;"							\
	"r4 += r8; r8 += 1;"							\
	"if r8 != r9 goto 2b;"							\
"3:	if r5 == 0 goto 4f;"							\
	"*(u64 *)(r5 - 8) = r4;"						\
"4:	r0 = 0;"								\
	"exit;"									\
	:: __imm(bpf_get_prandom_u32) : __clobber_all);				\
}

OTHER_JUMP_TEST(low_half_wraps_with_carry, 0x20000000a, "r7 == r6")
OTHER_JUMP_TEST(low_half_is_not_above, 0x10000000a, "r7 > r6")

/* 'if (c) sum += a; else sum += b;': two loads, one way to compute the sum */
SEC("socket")
__success
__log_level(2)
__msg("loop at 3 has trip count 10{{$}}")
__naked void phi_operands_have_no_defs(void)
{
	asm volatile ("					\
	r9 = r1;					\
	r6 = 0;						\
	r7 = 0;						\
1:							\
	if r7 & 1 goto 2f;				\
	r2 = *(u32 *)(r9 + %[len]);			\
	r6 += r2;					\
	goto 3f;					\
2:							\
	r2 = *(u32 *)(r9 + %[mark]);			\
	r6 += r2;					\
3:							\
	r7 += 1;					\
	if r7 < 10 goto 1b;				\
	r0 = r6;					\
	exit;						\
"	:
	: __imm_const(len, offsetof(struct __sk_buff, len)),
	  __imm_const(mark, offsetof(struct __sk_buff, mark))
	: __clobber_all);
}

/* Both entry state values for r1 should be accounted for */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R0", 0, 10) RANGE_TOO("R1", 7, 42))
__naked void entry_state_join(void)
{
	asm volatile ("					\
	r0 = 0;						\
	r1 = 7;						\
1:	if r0 == 10 goto 2f;	/* r1 in [7,42] */	\
	r0 += 1; 					\
	r1 = 42;					\
	goto 1b;					\
2:	r0 = r1;					\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__log_level(2)
__msg("loop at 1 has trip count 2{{$}}")
__naked void expr_chain(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:							\
	if r6 == 2 goto 2f;				\
	r6 += 1;					\
	r6 <<= 16;					\
	r6 >>= 16;					\
	w6 += 1;					\
	r6 = -r6;					\
	w6 = -w6;					\
	r6 = bswap32 r6;				\
	r6 = bswap32 r6;				\
	goto 1b;					\
2:							\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

#define ALU_OP(insn) "r1 = r6; " insn "; r0 += r1;"

SEC("xdp")
__success
__log_level(2)
COUNT(2)
__naked void alu_ops_exprs(void)
{
	asm volatile (
	"r6 = 7;"
	"r7 = 2;"
	"r8 = 0;"
"1:"
	"r0 = 0;"
	ALU_OP("r1 += 2")
	ALU_OP("r1 += r7")
	ALU_OP("w1 += 2")
	ALU_OP("w1 += w7")
	ALU_OP("r1 -= 2")
	ALU_OP("r1 -= r7")
	ALU_OP("w1 -= 2")
	ALU_OP("w1 -= w7")
	ALU_OP("r1 += 2; r1 -= 2")
	ALU_OP("r1 *= 2")
	ALU_OP("r1 *= r7")
	ALU_OP("w1 *= 2")
	ALU_OP("w1 *= w7")
	ALU_OP("r1 /= 2")
	ALU_OP("r1 /= r7")
	ALU_OP("w1 /= 2")
	ALU_OP("w1 /= w7")
	ALU_OP("r1 s/= 2")
	ALU_OP("r1 s/= r7")
	ALU_OP("w1 s/= 2")
	ALU_OP("w1 s/= w7")
	ALU_OP("r1 %%= 2")
	ALU_OP("r1 %%= r7")
	ALU_OP("w1 %%= 2")
	ALU_OP("w1 %%= w7")
	ALU_OP("r1 s%%= 2")
	ALU_OP("r1 s%%= r7")
	ALU_OP("w1 s%%= 2")
	ALU_OP("w1 s%%= w7")
	ALU_OP("r1 |= 2")
	ALU_OP("r1 |= r7")
	ALU_OP("w1 |= 2")
	ALU_OP("w1 |= w7")
	ALU_OP("r1 &= 2")
	ALU_OP("r1 &= r7")
	ALU_OP("w1 &= 2")
	ALU_OP("w1 &= w7")
	ALU_OP("r1 ^= 2")
	ALU_OP("r1 ^= r7")
	ALU_OP("w1 ^= 2")
	ALU_OP("w1 ^= w7")
	ALU_OP("r1 <<= 2")
	ALU_OP("r1 <<= r7")
	ALU_OP("w1 <<= 2")
	ALU_OP("w1 <<= w7")
	ALU_OP("r1 >>= 2")
	ALU_OP("r1 >>= r7")
	ALU_OP("w1 >>= 2")
	ALU_OP("w1 >>= w7")
	ALU_OP("r1 s>>= 2")
	ALU_OP("r1 s>>= r7")
	ALU_OP("w1 s>>= 2")
	ALU_OP("w1 s>>= w7")
	ALU_OP("r1 = -r1")
	ALU_OP("w1 = -w1")
	ALU_OP("r1 = 42")
	ALU_OP("w1 = 42")
	ALU_OP("r1 = r7")
	ALU_OP("w1 = w7")
	ALU_OP("r1 = (s8)r6")
	ALU_OP("r1 = (s16)r6")
	ALU_OP("r1 = (s32)r6")
	ALU_OP("w1 = (s8)w6")
	ALU_OP("w1 = (s16)w6")
	ALU_OP("r1 = bswap16 r1")
	ALU_OP("r1 = bswap32 r1")
	ALU_OP("r1 = bswap64 r1")
	ALU_OP("r1 = le16 r1")
	ALU_OP("r1 = le32 r1")
	ALU_OP("r1 = le64 r1; r1 += 1")
	ALU_OP("r1 = be16 r1")
	ALU_OP("r1 = be32 r1")
	ALU_OP("r1 = be64 r1; r1 += 1")
	"r8 += 1;"
	"if r8 < 2 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

#undef ALU_OP

/* Reset the operands. Read the results, so they are live. */
#define ST_OP(stmt)							\
	"r0 = 0; r1 = 1; r2 = 2;"					\
	"*(u64 *)(r10 - 8) = -8;"					\
	stmt ";"							\
	"r0 += r1; r0 += r2;"						\
	"r3 = *(u64 *)(r10 - 8); r0 += r3;"

SEC("xdp")
__success
__log_level(2)
COUNT(2)
__naked void store_load_exprs(void)
{
	asm volatile (
	"r7 = 0;"
"1:"
	ST_OP("*(u64 *)(r10 - 8) = r1")
	ST_OP("*(u32 *)(r10 - 8) = r1")
	ST_OP("*(u16 *)(r10 - 8) = r1")
	ST_OP("*(u8 *)(r10 - 8) = r1")

	ST_OP("r1 = *(u64 *)(r10 - 8)")
	ST_OP("r1 = *(u32 *)(r10 - 8)")
	ST_OP("r1 = *(u16 *)(r10 - 8)")
	ST_OP("r1 = *(u8 *)(r10 - 8)")
	ST_OP("r1 = *(s32 *)(r10 - 8)")
	ST_OP("r1 = *(s16 *)(r10 - 8)")
	ST_OP("r1 = *(s8 *)(r10 - 8)")

	ST_OP(".8byte %[load_acquire8]")
	ST_OP(".8byte %[load_acquire16]")
	ST_OP(".8byte %[load_acquire32]")
	ST_OP(".8byte %[load_acquire64]")
	ST_OP(".8byte %[store_release8]")
	ST_OP(".8byte %[store_release16]")
	ST_OP(".8byte %[store_release32]")
	ST_OP(".8byte %[store_release64]")

	ST_OP(".8byte %[atomic_add64]")
	ST_OP(".8byte %[atomic_fetch_add64]")
	ST_OP(".8byte %[atomic_fetch_add32]")
	ST_OP(".8byte %[atomic_xchg64]")
	ST_OP(".8byte %[atomic_cmpxchg64]")

	ST_OP("*(u64 *)(r10 - 8) = 42")
	ST_OP("*(u8 *)(r10 - 7) = r0")

	ST_OP("r1 = r7; *(u16 *)(r10 - 8) = r1; r1 = *(s8 *)(r10 - 8)")
	ST_OP("r1 = r7; *(u8 *)(r10 - 8) = r1; r1 = *(u16 *)(r10 - 8)")

	"r7 += 1;"
	"if r7 < 2 goto 1b;"
	"r0 = 0;"
	"exit;"
	:
	: __imm_insn(atomic_add64,       BPF_ATOMIC_OP(BPF_DW, BPF_ADD,       BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(atomic_xchg64,      BPF_ATOMIC_OP(BPF_DW, BPF_XCHG,      BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(load_acquire8,      BPF_ATOMIC_OP(BPF_B,  BPF_LOAD_ACQ,  BPF_REG_1,  BPF_REG_10, -8)),
	  __imm_insn(load_acquire16,     BPF_ATOMIC_OP(BPF_H,  BPF_LOAD_ACQ,  BPF_REG_1,  BPF_REG_10, -8)),
	  __imm_insn(load_acquire32,     BPF_ATOMIC_OP(BPF_W,  BPF_LOAD_ACQ,  BPF_REG_1,  BPF_REG_10, -8)),
	  __imm_insn(load_acquire64,     BPF_ATOMIC_OP(BPF_DW, BPF_LOAD_ACQ,  BPF_REG_2,  BPF_REG_10, -8)),
	  __imm_insn(store_release8,     BPF_ATOMIC_OP(BPF_B,  BPF_STORE_REL, BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(store_release16,    BPF_ATOMIC_OP(BPF_H,  BPF_STORE_REL, BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(store_release32,    BPF_ATOMIC_OP(BPF_W,  BPF_STORE_REL, BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(store_release64,    BPF_ATOMIC_OP(BPF_DW, BPF_STORE_REL, BPF_REG_10, BPF_REG_1,  -8)),
	  __imm_insn(atomic_cmpxchg64,   BPF_ATOMIC_OP(BPF_DW, BPF_CMPXCHG,   BPF_REG_10, BPF_REG_2,  -8)),
	  __imm_insn(atomic_fetch_add32, BPF_ATOMIC_OP(BPF_W,  BPF_ADD | BPF_FETCH, BPF_REG_10, BPF_REG_1, -8)),
	  __imm_insn(atomic_fetch_add64, BPF_ATOMIC_OP(BPF_DW, BPF_ADD | BPF_FETCH, BPF_REG_10, BPF_REG_1, -8))
	: __clobber_all);
}

#undef ST_OP

SEC("xdp")
__success
__log_level(2)
__msg("loop at 1 has trip count 2{{$}}")
__naked void nested_loop1(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:							\
	if r6 == 2 goto 2f;				\
	r6 += 1;					\
	r7 = 0;						\
3:							\
	if r7 == 2 goto 4f;				\
	r7 += 1;					\
	goto 3b;					\
4:							\
	goto 1b;					\
2:							\
	r0 = r7;					\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("xdp")
__success
__msg("loop at 1")
__msg_next("  backedge from 4{{$}}")
__msg_next("  first exit to 7")
__msg_next("loop at 4, nested in 1")
__msg_next("  backedge from 6, latch at 4")
__msg_next("  first exit to 1")
__msg(RANGE("4", "R7", 0, 2))
__log_level(2)
__naked void nested_loop_hdr_backedge1(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:							\
	if r6 == 2 goto 3f;				\
	r6 += 1;					\
	r7 = 0;						\
2:							\
	  if r7 == 2 goto 1b;				\
	  r7 += 1;					\
	  goto 2b;					\
3:							\
	r0 = r7;					\
	exit;						\
"	::: __clobber_all);
}

/*
 * Outer loop {2, 3, 4, 5} contains inner loop {3, 4, 5}.
 * The outer loop's only backedge is 4 -> 2, and its latch is also at 4,
 * inside the inner loop. Outer loop's latch index is not computed in
 * such a case, as there is no trip count for such latches
 * at the moment.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 2{{$}}")
__msg_next("  backedge from 4{{$}}")
__msg_next("  first exit to 6")
__msg_next("loop at 3, nested in 2")
__msg_next("  backedge from 5, latch at 5")
__msg_next("  first exit to 2")
__msg("loop at 3 has trip count 2{{$}}")
__naked void nested_loop_hdr_backedge2(void)
{
	asm volatile ("					\
	r6 = 0;						\
	r7 = 0;						\
1:	r7 += 1;					\
2:	r6 += 1;					\
	if r7 == 2 goto 1b;				\
	if r6 < 2 goto 2b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * Logical nest: for (r6 = 0; r6 < 3; r6++)
 *                   for (r7 = 0; r7 < 4; r7++) r8++;
 * Both backedges target header 3, so the CFG has one loop. r6 advances only
 * on the outer backedge and r7 resets there; neither moves with the trip index.
 * r8 advances on both backedges and moves with the trip index.
 */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 3{{$}}")
__msg("loop at 3 has no trip count")
__naked void nested_loops_shared_header(void)
{
	asm volatile ("					\
	r6 = 0;						\
	r7 = 0;						\
	r8 = 0;						\
1:	r8 += 1;					\
	r7 += 1;					\
	if r7 < 4 goto 1b;				\
	r7 = 0;						\
	r6 += 1;					\
	if r6 < 3 goto 1b;				\
	r0 = r8;					\
	exit;						\
"	::: __clobber_all);
}

SEC("socket")
__success
__log_level(2)
__msg("loop at 5 has trip count 5{{$}}")
__msg("loop at 1 has trip count 10{{$}}")
__flag(BPF_F_TEST_STATE_FREQ)
__naked void nested_loops_outer_latch_true_branch_to_inner(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;		/* outer loop */	\
	r1 = 0;						\
	if r0 < 10 goto 2f;	/* outer latch true branch jumps into inner loop */ \
	goto 3f;					\
2:	  r1 += 1;		/* inner loop */	\
	  if r1 < 5 goto 2b;				\
	goto 1b;					\
3:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * Exact boundary hits for every continuation opcode.
 *
 * Example: pre_lt
 *
 *    u64 r6 = 1;
 *    while (r6 < 7) {               // r6 ∈ [1,3,5,7]
 *        r6 += 2;                   // r6 ∈ [3,5,7]
 *    }
 */
/*              name               op              initial          step             bound  expected message */
PRE__COND_TEST (pre_lt,            ">=",                 1,            2,                7, COUNT(4))
POST_COND_TEST (post_lt,           "<",                  1,            2,                7, COUNT(3))
PRE__COND_TEST (pre_le,            ">",                  1,            2,                7, COUNT(5))
POST_COND_TEST (post_le,           "<=",                 1,            2,                7, COUNT(4))
PRE__COND_TEST (pre_gt,            "<=",                 9,           -2,                3, COUNT(4))
POST_COND_TEST (post_gt,           ">",                  9,           -2,                3, COUNT(3))
PRE__COND_TEST (pre_ge,            "<",                  9,           -2,                3, COUNT(5))
POST_COND_TEST (post_ge,           ">=",                 9,           -2,                3, COUNT(4))
PRE__COND_TEST (pre_slt,           "s>=",               -5,            2,                1, COUNT(4))
POST_COND_TEST (post_slt,          "s<",                -5,            2,                1, COUNT(3))
PRE__COND_TEST (pre_sle,           "s>",                -5,            2,                1, COUNT(5))
POST_COND_TEST (post_sle,          "s<=",               -5,            2,                1, COUNT(4))
PRE__COND_TEST (pre_sgt,           "s<=",                5,           -2,               -1, COUNT(4))
POST_COND_TEST (post_sgt,          "s>",                 5,           -2,               -1, COUNT(3))
PRE__COND_TEST (pre_sge,           "s<",                 5,           -2,               -1, COUNT(5))
POST_COND_TEST (post_sge,          "s>=",                5,           -2,               -1, COUNT(4))
PRE__COND_TEST (pre_ne,            "==",                 1,            2,                7, COUNT(4))
POST_COND_TEST (post_ne,           "!=",                 1,            2,                7, COUNT(3))
PRE__COND_TEST (pre_ne_down,       "==",                 9,           -2,                3, COUNT(4))
POST_COND_TEST (post_ne_down,      "!=",                 9,           -2,                3, COUNT(3))

/*
 * Bounds between two consecutive counter values.
 *
 * Example: pre_lt_round
 *
 *    u64 r6 = 1;
 *    while (r6 < 8) {               // r6 ∈ [1,3,5,7,9]
 *        r6 += 2;                   // r6 ∈ [3,5,7,9]
 *    }
 */
PRE__COND_TEST (pre_lt_round,      ">=",                 1,            2,                8, COUNT(5))
PRE__COND_TEST (pre_le_round,      ">",                  1,            2,                8, COUNT(5))
PRE__COND_TEST (pre_gt_round,      "<=",                 9,           -2,                2, COUNT(5))
PRE__COND_TEST (pre_ge_round,      "<",                  9,           -2,                2, COUNT(5))
PRE__COND_TEST (pre_slt_round,     "s>=",               -5,            2,                2, COUNT(5))
PRE__COND_TEST (pre_sle_round,     "s>",                -5,            2,                2, COUNT(5))
PRE__COND_TEST (pre_sgt_round,     "s<=",                5,           -2,               -2, COUNT(5))
PRE__COND_TEST (pre_sge_round,     "s<",                 5,           -2,               -2, COUNT(5))

/*
 * Equality on the first non-strict comparison still takes a backedge.
 *
 * Example: pre_le_eq
 *
 *    u64 r6 = 7;
 *    while (r6 <= 7) {              // r6 ∈ [7,9]
 *        r6 += 2;                   // r6 ∈ [9]
 *    }
 */
PRE__COND_TEST (pre_le_eq,         ">",                  7,            2,                7, COUNT(2))
PRE__COND_TEST (pre_ge_eq,         "<",                  3,           -2,                3, COUNT(2))
PRE__COND_TEST (pre_sle_eq,        "s>",                 1,            2,                1, COUNT(2))
PRE__COND_TEST (pre_sge_eq,        "s<",                -1,           -2,               -1, COUNT(2))

/*
 * Unsigned order across the sign bit.
 *
 * Example: pre_lt_sign
 *
 *    u64 H = 1ULL << 63, r6 = H - 2;
 *    while (r6 < H + 1) {           // r6 ∈ [H-2,H-1,H,H+1]
 *        r6 += 1;                   // r6 ∈ [H-1,H,H+1]
 *    }
 */
PRE__COND_TEST (pre_lt_sign,       ">=",  ITER_S64_MAX - 1,            1, ITER_S64_MIN + 1, COUNT(4))
PRE__COND_TEST (pre_gt_sign,       "<=",  ITER_S64_MIN + 1,           -1, ITER_S64_MAX - 1, COUNT(4))

/*
 * The first latch comparison is false.
 *
 * Example: pre_lt_false
 *
 *    u64 r6 = 7;
 *    while (r6 < 7) {               // r6 ∈ [7]
 *        r6 += 2;                   // unreachable
 *    }
 */
PRE__COND_TEST (pre_lt_false,      ">=",                 7,            2,                7, ONCE)
PRE__COND_TEST (pre_le_false,      ">",                  8,            2,                7, ONCE)
PRE__COND_TEST (pre_gt_false,      "<=",                 3,           -2,                3, ONCE)
PRE__COND_TEST (pre_ge_false,      "<",                  2,           -2,                3, ONCE)
PRE__COND_TEST (pre_slt_false,     "s>=",                1,            2,                1, ONCE)
PRE__COND_TEST (pre_sle_false,     "s>",                 2,            2,                1, ONCE)
PRE__COND_TEST (pre_sgt_false,     "s<=",               -1,           -2,               -1, ONCE)
PRE__COND_TEST (pre_sge_false,     "s<",                -2,           -2,               -1, ONCE)
PRE__COND_TEST (pre_ne_false,      "==",                 7,            2,                7, ONCE)

/*
 * An unsigned counter goes down and leaves the range below 0.
 *
 * Example: pre_lt_dir
 *
 *    u64 r6 = 5, r9 = 0;
 *    while (++r9 <= 8 && r6 < 7) {  // r6 ∈ [5,3,1,U64_MAX]
 *        r6 -= 2;                   // r6 ∈ [3,1,U64_MAX]
 *    }
 *
 * From above S64_MAX it's a long way down.
 */
PRE__COND_TEST2(pre_lt_dir,        ">=",                 5,           -2,                7, COUNT(4))
PRE__COND_TEST2(pre_le_dir,        ">",                  5,           -2,                7, COUNT(4))
PRE__COND_TEST2(pre_lt_dir_high,   ">=",  ITER_S64_MIN + 5,           -2, ITER_S64_MIN + 7, NO_COUNT)

/*
 * The counter moves away from the exit.
 *
 * Example: pre_gt_dir
 *
 *    u64 r6 = 5, r9 = 0;
 *    while (++r9 < 8 && r6 > 3) {   // r6 ∈ [5,7,...,19]
 *        r6 += 2;                   // r6 ∈ [7,9,...,19]
 *    }
 */
PRE__COND_TEST2(pre_gt_dir,        "<=",                 5,            2,                3, NO_COUNT)
PRE__COND_TEST2(pre_ge_dir,        "<",                  5,            2,                3, NO_COUNT)
PRE__COND_TEST2(pre_slt_dir,       "s>=",               -1,           -2,                1, NO_COUNT)
PRE__COND_TEST2(pre_sle_dir,       "s>",                -1,           -2,                1, NO_COUNT)
PRE__COND_TEST2(pre_sgt_dir,       "s<=",                1,            2,               -1, NO_COUNT)
PRE__COND_TEST2(pre_sge_dir,       "s<",                 1,            2,               -1, NO_COUNT)

/*
 * The predicted exit would wrap the counter.
 *
 * Example: pre_lt_wrap
 *
 *    u64 M = U64_MAX, r6 = M - 1, r9 = 0;
 *    while (++r9 <= 8 && r6 < M) {  // r6 ∈ [M-1,0,2,...,14]
 *        r6 += 2;                   // r6 ∈ [0,2,...,14]
 *    }
 */
PRE__COND_TEST2(pre_lt_wrap,       ">=",  ITER_U64_MAX - 1,            2,     ITER_U64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_le_wrap,       ">",       ITER_U64_MAX,            1,     ITER_U64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_gt_wrap,       "<=",                 1,           -2,                0, NO_COUNT)
PRE__COND_TEST2(pre_ge_wrap,       "<",                  0,           -1,                0, NO_COUNT)
PRE__COND_TEST2(pre_slt_wrap,      "s>=", ITER_S64_MAX - 1,            2,     ITER_S64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_sle_wrap,      "s>",      ITER_S64_MAX,            1,     ITER_S64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_sgt_wrap,      "s<=", ITER_S64_MIN + 1,           -2,     ITER_S64_MIN, NO_COUNT)
PRE__COND_TEST2(pre_sge_wrap,      "s<",      ITER_S64_MIN,           -1,     ITER_S64_MIN, NO_COUNT)

/*
 * The non-strict count itself would overflow u64.
 *
 * Example: pre_le_count_ovf
 *
 *    u64 r6 = 0, r9 = 0;
 *    while (++r9 <= 8 && r6 <= U64_MAX) {  // r6 ∈ [0..8]
 *        r6 += 1;                         // r6 ∈ [1..8]
 *    }
 */
PRE__COND_TEST2(pre_le_count_ovf,  ">",                  0,            1,     ITER_U64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_ge_count_ovf,  "<",       ITER_U64_MAX,           -1,                0, NO_COUNT)
PRE__COND_TEST2(pre_sle_count_ovf, "s>",      ITER_S64_MIN,            1,     ITER_S64_MAX, NO_COUNT)
PRE__COND_TEST2(pre_sge_count_ovf, "s<",      ITER_S64_MAX,           -1,     ITER_S64_MIN, NO_COUNT)

/*
 * JNE divisibility and equality across unsigned wraparound.
 *
 * Example: pre_ne_rem
 *
 *    u64 r6 = 1, r9 = 0;
 *    while (++r9 <= 8 && r6 != 8) { // r6 ∈ [1,3,...,17]
 *        r6 += 2;                   // r6 ∈ [3,5,...,17]
 *    }
 */
PRE__COND_TEST2(pre_ne_rem,        "==",                 1,            2,                8, NO_COUNT)
PRE__COND_TEST2(pre_ne_rem_down,   "==",                 9,           -2,                2, NO_COUNT)
PRE__COND_TEST (pre_ne_wrap_up,    "==",  ITER_U64_MAX - 1,            2,                0, COUNT(2))
PRE__COND_TEST (pre_ne_wrap_down,  "==",                 1,           -2,     ITER_U64_MAX, COUNT(2))

/*
 * The largest trip index that gives a count is 2^32.
 *
 * Example: pre_lt_max_trips
 *
 *    u64 r6 = 0, r9 = 0;
 *    while (++r9 <= 8 && r6 < U32_MAX + 1) { // r6 ∈ [0..8]
 *        r6 += 1;                            // r6 ∈ [1..8]
 *    }
 */
PRE__COND_TEST2(pre_lt_u32_max,    ">=", 0, 1, ITER_U32_MAX,     COUNT(4294967296))
PRE__COND_TEST2(pre_lt_max_trips,  ">=", 0, 1, ITER_U32_MAX + 1, COUNT(4294967297))
PRE__COND_TEST2(pre_lt_too_long,   ">=", 0, 1, ITER_U32_MAX + 2, NO_COUNT)

/*
 * The extreme signed step values remain valid unsigned magnitudes.
 *
 * Example: pre_lt_step_max
 *
 *    u64 r6 = 0;
 *    while (r6 < S64_MAX) {         // r6 ∈ [0,S64_MAX]
 *        r6 += S64_MAX;             // r6 ∈ [S64_MAX]
 *    }
 */
PRE__COND_TEST (pre_lt_step_max,   ">=",                 0, ITER_S64_MAX,     ITER_S64_MAX, COUNT(2))
PRE__COND_TEST (pre_gt_step_min,   "<=",      ITER_S64_MIN, ITER_S64_MIN,                0, COUNT(2))
PRE__COND_TEST (pre_ne_step_min,   "==",                 0, ITER_S64_MIN,     ITER_S64_MIN, COUNT(2))

/*
 * A zero step cannot establish a finite iteration count.
 *
 * Example: pre_lt_zero_step
 *
 *    u64 r6 = 1, r9 = 0;
 *    while (++r9 <= 8 && r6 < 7) {  // r6 ∈ [1], nine header visits
 *        r6 += 0;                   // r6 ∈ [1]
 *    }
 */
PRE__COND_TEST2(pre_lt_zero_step,  ">=",                 1,            0,                7, NO_COUNT)

/*
 * Signed JMP32 comparisons sign-extend the initial value, bound and step.
 * Encode negative operands as positive u32 constants so the conversion matters.
 */
/*              name               op                 initial  step             bound  expected message */
POST_COND_TEST32(post32_slt,       "s<",                  -7u,    2,              -1u, ANY_COUNT)
POST_COND_TEST32(post32_sle,       "s<=",                 -7u,    2,              -1u, ANY_COUNT)
POST_COND_TEST32(post32_sgt,       "s>", (__u32)INT32_MIN + 6,  -2u, (__u32)INT32_MIN, NO_COUNT)
POST_COND_TEST32(post32_sge,       "s>=",                 -1u,  -2u,              -7u, NO_COUNT)

/*
 * For a JMP32 comparison the trip count comes from the low 32 bits of the
 * initial value, the bound and the step.
 * Hence pick negative 64-bit initial values and bounds, and encode negative
 * steps as positive u32 constants, so that the upper 32 bits differ.
 * post32_lt also checks that an exit exactly at U32_MAX is accepted.
 */
POST_COND_TEST32(post32_lt,        "<",                    -7,    2,               -1, ANY_COUNT)
POST_COND_TEST32(post32_le,        "<=",                   -9,    2,               -3, ANY_COUNT)
POST_COND_TEST32(post32_gt,        ">",                    -1,  -2u,               -7, NO_COUNT)
POST_COND_TEST32(post32_ge,        ">=",                   -1,  -2u,               -7, NO_COUNT)
POST_COND_TEST32(post32_ne,        "!=",                   -1,  -2u,               -7, NO_COUNT)
/* across 0: '!=' has no order. From 4 up to 1 goes all the way around. */
POST_COND_TEST32(post32_ne_to_m1,   "!=",                    3,  -1u,               -1, COUNT(4))
POST_COND_TEST32(post32_ne_to_0,    "!=",                   -4,    1,                0, ANY_COUNT)
POST_COND_TEST32(post32_ne_to_m1_2, "!=",                    3,  -2u,               -1, COUNT(2))
POST_COND_TEST32(post32_ne_miss,    "!=",                    4,  -2u,               -1, NO_COUNT)
POST_COND_TEST32(post32_ne_around,  "!=",                    4,    1,                1,
		 COUNT(4294967293))
/* The variable moves away from the bound and wraps: -6, -4, -2, 0. From -7 it steps over 0. */
POST_COND_TEST32(post32_ge_away,    ">=",                   -8,    2,                5, ANY_COUNT)
POST_COND_TEST32(post32_ge_away_miss, ">=",                 -7,    2,                1, NO_COUNT)
/* Only the jump has 32 bits. The upper half of r6 does not count. */
COND_TEST(post32_jump_wide, 1ULL << 32, 1, 5, COUNT(5),
	  "1: r8 = %[step] ll;" LIMIT_ITERATIONS "r6 += r8; if w6 < w7 goto 1b;")
/* Only the addition has 32 bits. No zero-extended number is above -42. */
COND_TEST(post32_zext_gt_wide, 14, -7, -42, ONCE,
	  "1: r8 = %[step] ll;" LIMIT_ITERATIONS "w6 += w8; if r6 > r7 goto 1b;")

/* An exit exactly at S32_MAX is accepted as well. */
POST_COND_TEST32(post32_slt_max,   "s<",        INT32_MAX - 6,    2,        INT32_MAX, COUNT(3))

/*
 * The first iteration fits in 32 bits, but the predicted exit overshoots the bound
 * by one and wraps.
 */
POST_COND_TEST32(post32_slt_wrap,  "s<",        INT32_MAX - 3,    2,        INT32_MAX, NO_COUNT)
POST_COND_TEST32(post32_sgt_wrap,  "s>", (__u32)INT32_MIN + 3,  -2u, (__u32)INT32_MIN, NO_COUNT)
POST_COND_TEST32(post32_lt_wrap,   "<",                    -4,    2,               -1, NO_COUNT)

/*
 * The first value of the counter or the bound of the loop is a range: the verifier sees only the
 * jumps that put r6 into [first_min, first_max] and r7 into [bound_min, bound_max]. An atomic add
 * hides what they are at run time: the two values that are the furthest apart.
 * r9 counts how many times the header is executed, and ends the loops that have no count.
 */
#define RANGE_TEST(name, sign, first_min, first_max, _step, bound_min, bound_max, loop, expect)	\
SEC("socket")											\
__success __log_level(2)									\
expect												\
__naked void name(void)										\
{												\
	asm volatile (										\
		"r1 = %[first] ll;"								\
		"*(u64 *)(r10 - 8) = 0;"							\
		"lock *(u64 *)(r10 - 8) += r1;"							\
		"r6 = *(u64 *)(r10 - 8);"							\
		"r1 = %[bound] ll;"								\
		"*(u64 *)(r10 - 8) = 0;"							\
		"lock *(u64 *)(r10 - 8) += r1;"							\
		"r7 = *(u64 *)(r10 - 8);"							\
		"r9 = 0;"									\
		"r1 = %[fmin] ll; if r6 " sign "< r1 goto 2f;"					\
		"r1 = %[fmax] ll; if r6 " sign "> r1 goto 2f;"					\
		"r1 = %[bmin] ll; if r7 " sign "< r1 goto 2f;"					\
		"r1 = %[bmax] ll; if r7 " sign "> r1 goto 2f;"					\
		loop										\
		"2: r0 = r9;"									\
		"exit;"										\
		:										\
		: __imm_const(first, (__s64)(_step) > 0 ? first_min : first_max),		\
		  __imm_const(bound, (__s64)(_step) > 0 ? bound_max : bound_min),		\
		  __imm_const(fmin, first_min), __imm_const(fmax, first_max),			\
		  __imm_const(bmin, bound_min), __imm_const(bmax, bound_max),			\
		  __imm_const(step, _step)							\
		: __clobber_all);								\
}

#define LOOP_HEAD	"1: r8 = %[step] ll;" LIMIT_ITERATIONS
#define PRE(exit_op)	LOOP_HEAD "if r6 " exit_op " r7 goto 2f; r6 += r8; goto 1b;"
#define POST(add, jump)	LOOP_HEAD add "; if " jump " goto 1b;"

/* 'count' is what the verifier has and what r9 is at run time. 'range' is r6 at the header. */
#define COUNTED(count, min, max)								\
	__retval(count) NO_GUARD __msg(RANGE("{{[0-9]+}}", "R6", min, max)) COUNT(count)

#define M64 ITER_U64_MAX
#define M32 ITER_U32_MAX
/*
 * Example: range_lt
 *
 *    u64 r6 = 1..4, r7 = 8..12;
 *    while (r6 < r7)                // r6 ∈ [1,3,...,11,13]
 *        r6 += 2;
 */
/*         name           sign  first     step   bound   loop         expected */
RANGE_TEST(range_lt,        "",  1,  4,     2,   8, 12,  PRE(">="),   COUNTED(7, 1, 13))
RANGE_TEST(range_le,        "",  0,  2,     2,   6,  9,  PRE(">"),    COUNTED(6, 0, 11))
RANGE_TEST(range_gt,        "", 10, 14,    -2,   3,  5,  PRE("<="),   COUNTED(7, 2, 14))
RANGE_TEST(range_ge,        "", 10, 14,    -2,   4,  5,  PRE("<"),    COUNTED(7, 2, 14))
RANGE_TEST(range_slt,      "s", -5,  5,     2,   5,  7,  PRE("s>="),  COUNTED(7, -5, 8))
RANGE_TEST(range_ne_up,     "",  0,  3,     1,   3,  6,  PRE("=="),   COUNTED(7, 0, 6))
RANGE_TEST(range_ne_down,   "",  8, 10,    -1,   4,  8,  PRE("=="),   COUNTED(7, 4, 10))
/* the order of unsigned numbers says nothing about -1..3, the order of signed numbers does */
RANGE_TEST(range_ne_signed, "s", -3, -1,    1,  -1,  3,  PRE("=="),   COUNTED(7, -3, 3))
/* The jump tests r6 after the addition. At the header r6 is a step behind. */
RANGE_TEST(range_post_lt,   "",  3, 10,     2,  14, 15,  POST("r6 += r8", "r6 < r7"),
	   COUNTED(6, 3, 14))
/* 32 bits. r6 is negative at the entry and zero extended after that. */
RANGE_TEST(range32_slt,    "s", -5,  5,     2,   7,  9,  POST("w6 += w8", "w6 s< w7"),
	   COUNTED(7, -5, 0xffffffff))
/* Only the jump has 32 bits. It bounds the low half of r6, 'first + step * count' the rest. */
RANGE_TEST(range32_jump,    "",  3, 10,     2,  13, 15,  POST("r6 += r8", "w6 < w7"),
	   COUNTED(6, 3, 14))
/* 'first + step' is -1..0 + 1: a range that crosses 0 is a range */
RANGE_TEST(range_post_lt_crosses_0, "s", -1, 0, 1,   5,  5,  POST("r6 += r8", "r6 < r7"),
	   COUNTED(6, -1, 4))
/* First values for which the latch is false at once are seen at the header too */
RANGE_TEST(range_first_after_bound, "", 0, 100, 1,   5,  5,  PRE(">="),   COUNTED(6, 0, 100))

#define COUNTED_2G(min, max)									\
	NO_GUARD __msg(RANGE("{{[0-9]+}}", "R6", min, max)) NO_GUARD				\
	__msg("loop at {{[0-9]+}} has trip count 2147483{{[0-9]+}}{{$}}") NO_GUARD
/* Too long to unroll: only the count ends the loop for the verifier */
RANGE_TEST(range_long,      "",  0,  0,     1,   0, 0x7fffffff,
	   "1: r8 = %[step] ll; if r6 >= r7 goto 2f; r6 += r8; goto 1b;", COUNTED_2G(0, 0x7fffffff))
/* 'first + step' wraps around for a part of the range: the loop starts anywhere */
RANGE_TEST(range_first_wraps_s64, "s", ITER_S64_MAX - 5, ITER_S64_MAX - 1, 2,
	   ITER_S64_MAX - 1, ITER_S64_MAX - 1, POST("r6 += r8", "r6 s< r7"), NO_COUNT)
RANGE_TEST(range_first_wraps_u32, "", 0, 3, -2, 5, 5, POST("w6 += w8", "w6 > w7"),
	   ANY_COUNT)
RANGE_TEST(range_first_wraps_s32, "", INT32_MAX - 5, INT32_MAX - 1, 2, INT32_MAX - 1, INT32_MAX - 1,
	   POST("w6 += w8", "w6 s< w7"), NO_COUNT)

/*
 * The value that ends the loop can wrap around.
 *
 * Example: range_lt_wrap
 *
 *    u64 M = U64_MAX, r6 = M-9..M-5, r7 = M-3..M;
 *    while (r6 < r7)                // M-1 < M, and the next value is 1
 *        r6 += 2;
 */
RANGE_TEST(range_lt_wrap,   "", M64 - 9, M64 - 5,  2, M64 - 3, M64,      PRE(">="), NO_COUNT)
RANGE_TEST(range_le_wrap,   "", M64 - 9, M64 - 5,  2, M64 - 3, M64 - 1,  PRE(">"),  NO_COUNT)
RANGE_TEST(range_gt_wrap,   "",       5,       9, -2,       0,       3,  PRE("<="), NO_COUNT)
RANGE_TEST(range_ge_wrap,   "",       5,       9, -2,       1,       3,  PRE("<"),  NO_COUNT)
/*
 * It is less than a step after the bound. How far depends on the first value:
 * M-26, M-25, M-24 end at M-2, M-1, M. M-23 wraps.
 */
RANGE_TEST(range_lt_near_max,      "", M64 - 26, M64 - 24, 8, M64 - 2, M64 - 2, PRE(">="),
	   COUNTED(4, -27, -1))
RANGE_TEST(range_lt_near_max_wrap, "", M64 - 26, M64 - 23, 8, M64 - 2, M64 - 2, PRE(">="), NO_COUNT)
/* a 32-bit addition wraps around at 2^32, also under a 64-bit jump */
RANGE_TEST(range32_add_wrap, "", M32 - 9, M32 - 5, 2, M32 - 3, M32,
	   POST("w6 += w8", "r6 < r7"), NO_COUNT)
RANGE_TEST(range32_ne_far,  "", M32 - 5, M32 - 3,  1, M32 - 1, M32 + 3,
	   POST("w6 += w8", "r6 != r7"), NO_COUNT)
/* the first jump tests what enters the loop, and that is not zero extended */
RANGE_TEST(range32_first_is_wide, "", 0, M32 + 9,  2,      15,      20,
	   LOOP_HEAD "if r6 >= r7 goto 2f; w6 += w8; goto 1b;", COUNT(11))
/* An unsigned counter goes down and leaves the range below 0. */
RANGE_TEST(range_lt_dir,    "",  3, 10,    -2,  15, 20,  PRE(">="),   COUNTED(7, -2, 10))
RANGE_TEST(range_le_dir,    "",  3, 10,    -2,  15, 20,  PRE(">"),    COUNTED(7, -2, 10))
/* 'for (i = n; i < 6; i--)': whatever n is */
RANGE_TEST(range_lt_dir_any_first, "", 0, M64, -1, 6, 6, PRE(">="),
	   __retval(1) NO_COUNT)
/* Up from 100 while it is '>= 100..103', until it wraps to 84: the smallest bound has the count */
RANGE_TEST(range32_ge_away, "", 100, 100, 0x0fffffff, 100, 103,
	   LOOP_HEAD "if w6 < w7 goto 2f; w6 += w8; goto 1b;", COUNT(17))
/* '>= 0' is always true, and so is '<= -1': -4..3 crosses 0 */
RANGE_TEST(range32_ge_min,  "",  5,  5,     1,   0,  3,  POST("w6 += w8", "w6 >= w7"), NO_COUNT)
RANGE_TEST(range32_le_max, "s",  0,  0,     2,  -4,  3,  POST("w6 += w8", "w6 <= w7"), NO_COUNT)
/*
 * A 64-bit jump tests a zero-extended variable: 's>' a negative bound and 's<' a bound above
 * U32_MAX are always true. Else it is an unsigned 32-bit jump: 0x7ffffff1 .. 0x80000010.
 */
RANGE_TEST(range32_zext_sgt_neg, "s", 100, 100, -1, -3, 4, POST("w6 += w8", "r6 s> r7"), NO_COUNT)
RANGE_TEST(range32_zext_slt_wide, "", M32 - 15, M32 - 15, 1, M32 - 5, M32 + 2,
	   POST("w6 += w8", "r6 s< r7"), NO_COUNT)
RANGE_TEST(range32_zext_slt_bit31, "", M32 / 2 - 15, M32 / 2 - 15, 1, M32 / 2 + 17, M32 / 2 + 17,
	   POST("w6 += w8", "r6 s< r7"), __msg("has trip count 32{{$}}"))
/* The counter moves away from the exit. */
RANGE_TEST(range_gt_dir,    "", 10, 20,     2,   3,  5,  PRE("<="),   NO_COUNT)
RANGE_TEST(range_ge_dir,    "", 10, 20,     2,   3,  5,  PRE("<"),    NO_COUNT)
/* '!=' can step over the bound, or start behind it. */
RANGE_TEST(range_ne_step2,  "",  0,  3,     2,   3,  8,  PRE("=="),   NO_COUNT)
RANGE_TEST(range_ne_step2_bounds, "", 0, 0, 2,   9, 10,  PRE("=="),   NO_COUNT)
RANGE_TEST(range_ne_behind, "",  0,  4,     1,   3,  8,  PRE("=="),   NO_COUNT)
/*
 * It does not step over the bound if the step divides the distance: initial value and bound are
 * congruent modulo the step. 'n * 24' is a multiple of 24. 8 divides the largest 'n * 12', 48,
 * and is less than 12, but steps over 12.
 */
RANGE_TEST(range_ne_mul24,  "",  0,  0,    24,   0,  5,  "r7 *= 24;" PRE("=="),
	   COUNTED(6, 0, 120))
RANGE_TEST(range_ne_mul12,  "",  0,  0,     8,   0,  4,  "r7 *= 12;" PRE("=="),   NO_COUNT)
RANGE_TEST(range_ne_first_mul12, "", 0, 4,  8,  96, 96,  "r6 *= 12;" PRE("=="),   NO_COUNT)
/* The sum of a multiple of 3 and 0..1 is no multiple of 3 */
RANGE_TEST(range_ne_mul3_plus_range, "", 0, 3, 3, 0,  1,  "r6 *= 3; r6 += r7; r7 = 12;" PRE("=="),
	   NO_COUNT)
/* S64_MAX - 9 + 3k and S64_MIN + 3k are 1 modulo 3. On the circle S64_MAX + 3 is S64_MIN + 2. */
RANGE_TEST(range_ne_mul3_crosses_s64, "", 0, 3, 3, 0, 1,
	   "r6 *= 3; if r7 == 0 goto 3f; r1 = 0x7ffffffffffffff6 ll; r6 += r1; goto 4f;"
	   "3: r1 = 0x8000000000000000 ll; r6 += r1; 4: r7 = 0x800000000000000b ll;" PRE("=="),
	   NO_COUNT)
/* 'while (i-- > 0) sum += a[i];' of u16 a[]: the compiler counts 2 * i down to 0 */
RANGE_TEST(range_ne_shl1_down, "", 1, 5,   -2,   0,  0,  "r6 <<= 1;" POST("r6 += r8", "r6 != r7"),
	   COUNTED(5, 2, 10))
/* 20 modulo 24 plus multiples of 8: the induction variable is 4 modulo gcd(24, 8) */
RANGE_TEST(range_ne_first_mul24, "", 1, 2,  8,  84, 84,  "r6 *= 24; r6 += 20;" PRE("=="),
	   __retval(6) __msg(RANGE("{{[0-9]+}}", "R6", 44, 84)) __msg("has trip count 6{{$}}"))
/* 9, 17, 25 go to 41: each overshoots 40 by 1, not by up to 7. At the header it is 8 less. */
RANGE_TEST(range_lt_overshoot, "", 0, 2,    8,  40, 40,
	   "r6 *= 8; r6 += 1;" POST("r6 += r8", "r6 < r7"), COUNTED(5, 1, 33))
/* -5, -2, 1, 4 cross 0, where the order of '<' begins: 0 is none of them. 1 goes to 22. */
RANGE_TEST(range_lt_overshoot_crosses_0, "", 0, 3, 3, 20, 20, "r6 *= 3; r6 += -5;" PRE(">="),
	   __retval(1) COUNT(10))
/* Known low bits are a congruence too: 1..40 with three zero bits is 8..40 */
RANGE_TEST(range_ne_align8, "",  0,  0,     8,   1, 43,
	   "r7 &= -8; if r7 == 0 goto 2f;" PRE("=="), __retval(6) COUNT(6))
/*
 * The low 32 bits of a multiple of 24 are one as long as it fits in 32 bits.
 * 24 * 0xaaaaaac is 0x100000020.
 */
RANGE_TEST(range32_ne_mul24, "", 0,  0,    24,   1,  5,
	   "r7 *= 24;" POST("w6 += w8", "w6 != w7"), COUNTED(5, 0, 96))
RANGE_TEST(range32_ne_mul24_wide, "", 0, 0, 24,  1, 1ULL << 30,
	   "r7 *= 24; if w7 > 96 goto 2f; if w7 < 24 goto 2f;" POST("w6 += w8", "w6 != w7"),
	   NO_COUNT)

/*
 *    char buf[8];
 *    for (int i = first; ...; i++)
 *        sum += buf[i - first];
 *
 * GCC adds in 32 bits and keeps the sign extension of the result: a sign-extended 32-bit induction
 * variable. r6 or fp-16 is i, r7 is first, r9 counts the iterations. r8 is 0, which the verifier
 * doesn't know. In place of an out-of-bounds access to buf r5 is read, which is not initialized.
 */
#define SEXT32_TEST(name, _first, loop, expect)							\
SEC("socket")											\
__log_level(2)											\
expect												\
__naked void name(void)										\
{												\
	asm volatile (										\
		"r6 = %[first] ll; r7 = r6; r8 = 0; r9 = 0;"					\
		"*(u64 *)(r10 - 8) = r8; lock *(u64 *)(r10 - 8) += r8; r8 = *(u64 *)(r10 - 8);"	\
		"*(u64 *)(r10 - 16) = r6;"							\
		loop										\
		"2: r0 = r9; exit;"								\
		:										\
		: __imm_const(first, _first)							\
		: __clobber_all);								\
}
#define BUF(i)		"r9 += 1; r2 = " i "; r2 -= r7; if r2 <= 7 goto +1; r0 = *(u64 *)(r5 + 0);"
#define OOB		__failure __msg("R5 !read_ok")
#define SEXT32_INC	"w1 = w6; w1 += 1; r6 = (s32)r1;"
#define SEXT32_LOOP(bound)	"1:" BUF("r6") SEXT32_INC "if w1 != " #bound " goto 1b;"

SEXT32_TEST(sext32_iv, -4, SEXT32_LOOP(4), __success __retval(8)
	    COUNT(8))
SEXT32_TEST(sext32_iv_oob, -4, SEXT32_LOOP(5), OOB)
/* i wraps from INT32_MAX to INT32_MIN. The latch tests 0x7ffffffd .. 0x80000004. */
SEXT32_TEST(sext32_iv_wraps, INT32_MAX - 3, SEXT32_LOOP(0x80000004),
	    OOB)
/* 'i < n' implies the unsigned range 1 .. 0x80000000. Its last value is negative in r6. */
SEXT32_TEST(sext32_iv_unsigned_bound, 0,
	    "r8 &= 1; r6 += r8; r4 = 0x80000001 ll;"
	    "1:" SEXT32_INC "if w1 < w4 goto 1b; if r6 s>= 0 goto 2f; r0 = *(u64 *)(r5 + 0);",
	    OOB)

/*
 *    for (long i = first; (u32)i < 128; i -= 1000)
 *
 * r6 is a 64-bit induction variable, the latch tests a zero-extended copy of it.
 * That bounds the low 32 bits of r6 only.
 */
#define IV64_TEST(name, first, loop, expect)	SEXT32_TEST(name, first, loop, expect)
#define HI32_IS_0	"r4 = r6; r4 >>= 32; if r4 == 0 goto +1; r0 = *(u64 *)(r5 + 0);"
#define ZEXT32_COPY	"w3 = w6;"
/* r6 is 0..3, then -1000..-997 */
IV64_TEST(zext32_copy_below_0, 0,
	  "r8 &= 3; r6 += r8; 1: if r6 <= 3 goto +1; r0 = *(u64 *)(r5 + 0);"
	  ZEXT32_COPY "if r3 >= 128 goto 2f; r6 += -1000; goto 1b;",
	  __msg(RANGE("{{[0-9]+}}", "R6", -1000, 3)) OOB)
/* A 32-bit induction variable is 0xfffffc18..0xfffffc1b then */
IV64_TEST(zext32_iv_below_0, 0,
	  "r8 &= 3; r6 += r8; 1:" HI32_IS_0
	  ZEXT32_COPY "if r3 >= 128 goto 2f; w6 += -1000; goto 1b;",
	  __success __retval(0) __msg("has trip count 2{{$}}"))
/* r6 gets to 0x100000009 */
IV64_TEST(zext32_copy_above_u32_max, 0xfffffff0ULL,
	  "r8 &= 15; r6 += r8; 1:" HI32_IS_0 "r6 += 1;" ZEXT32_COPY "if r3 < 10 goto 1b;",
	  __msg(RANGE("{{[0-9]+}}", "R6", 0xfffffff0, 0x100000000)) OOB)
IV64_TEST(zext32_copy_above_u32_max_const, 0xfffffffeULL,
	  "1:" HI32_IS_0 "r6 += 1;" ZEXT32_COPY "if r3 != 3 goto 1b;",
	  OOB)
/* The latch sees the low 32 bits of the step */
IV64_TEST(zext32_copy_wide_step, 0,
	  "r8 &= 1; r6 += r8; 1: if r6 <= 10 goto +1; r0 = *(u64 *)(r5 + 0);"
	  "r1 = 0x100000001 ll; r6 += r1;" ZEXT32_COPY "if r3 < 10 goto 1b;",
	  OOB)

/*
 * Two back edges:
 *
 *    do {
 *        add;
 *        if (!other) {
 *            if (jump1) continue;
 *            break;
 *        }
 *    } while (jump0);
 *
 * The verifier doesn't know which one is taken. 'r7 == 0' is false at run time: r7 is 0..1 and 1.
 */
#define BACKEDGES(add, other, jump1, jump0)							\
	"1:" LIMIT_ITERATIONS add ";"								\
	"if " other " goto 3f; if " jump1 " goto 1b; goto 2f; 3: if " jump0 " goto 1b;"
/* The loop can go on through the other back edge and get to a latch that was false */
#define AGAIN	NO_COUNT

/* The largest count. '!=' is false in one iteration: it has to be the last one. */
RANGE_TEST(backedges_ne_is_last, "", 0, 0, 1, 0, 1,
	   BACKEDGES("r6 += 1", "r7 == 0", "r6 != 6", "r6 < 3"), COUNTED(6, 0, 5))
/* The other back edge can step over 'r6 != 3'. Then 'r6 < 100' gives the count. */
#define AND_R8(add, count, jump0)								\
	"r8 = 0;" BACKEDGES(add "; r8 += 1", "r7 == 0", "r8 < " #count, jump0)
RANGE_TEST(backedges_ne_is_not_last, "", 0, 0, 1, 0, 1,
	   AND_R8("r6 += 1", 5, "r6 >= 100 goto 2f; if r6 != 3"), COUNT(100))
/*
 * w6 is 31, 23, 15, 7 in iterations 0..3, and M32 in iteration 4. 'w6 > 15' is false in iterations
 * 2 and 3.
 */
RANGE_TEST(backedges_end_then_wrap, "", 39, 39, 1, 0, 1,
	   AND_R8("w5 = -8; w6 += w5", 4, "w6 > 15"), __retval(4) NO_COUNT)
RANGE_TEST(backedges_wrap_then_end, "", 39, 39, 1, 0, 1,
	   AND_R8("w5 = -8; w6 += w5", 5, "w6 > 15"), AGAIN)
/* The same upwards. The largest first value wraps around first. */
RANGE_TEST(backedges_wrap_up_then_end, "", M32 - 55, M32 - 39, 1, 0, 1,
	   AND_R8("w6 += 8", 5, "w6 < -16"), AGAIN)
/*
 * w6 moves away from the bound: 'w6 < 0x38000000' is false in iterations 3..14, and true again in
 * iteration 15, in which '!=' is false.
 */
RANGE_TEST(backedges_away_then_again, "", 0x30000000, 0x30000000, 1, 0, 1,
	   BACKEDGES("w5 = -0x10000000; w6 += w5", "r7 == 0",
		     "w6 < 0x38000000", "w6 != 0x30000000"), AGAIN)
/* One latch bounds the low half of r6, the other r6. r6 fits in 32 bits, so both bound it. */
RANGE_TEST(backedges_low32_and_64, "", 0, 3, 1, 0, 1,
	   BACKEDGES("r6 += 1", "r7 == 0", "w6 < 5", "r6 < 7"),
	   __retval(5) __msg(RANGE("{{[0-9]+}}", "R6", 0, 6)) __msg("has trip count 7{{$}}"))
/* It's base + offset that wraps around when the variable is a pointer */
RANGE_TEST(backedges_pointer_wraps, "", 0, 0, 1, 0, 1, "r4 = r10; r4 += -8; r5 = r10; r5 += -512;"
	   AND_R8("r5 += 8", 100000000, "r5 < r4"), AGAIN)

/* The same test in front of each back edge: the first iteration in which it's false is the last */
#define TWO_TESTS(jump1, jump0)									\
	"r5 = 0; r8 = 0;" BACKEDGES("r5 += 1; r8 += 1", "r3 & 1", jump1, jump0)
RANGE_TEST(backedges_same_test,   "", 1, 6, 1, 1, 6, TWO_TESTS("r8 != r7", "r8 != r7"),
	   __retval(6) __msg("has trip count 6{{$}}"))
RANGE_TEST(backedges_other_bound, "", 1, 6, 1, 1, 6, TWO_TESTS("r8 != r7", "r8 != r6"), AGAIN)
RANGE_TEST(backedges_other_first, "", 1, 6, 1, 1, 6, TWO_TESTS("r8 != r7", "r5 != r7"), COUNT(6))
RANGE_TEST(backedges_other_op,    "", 1, 6, 1, 1, 6, TWO_TESTS("r8 != r7", "r8 < r7"),  COUNT(6))
RANGE_TEST(backedges_other_width, "", 1, 6, 1, 1, 6, TWO_TESTS("r8 != r7", "w8 != w7"), COUNT(6))

/* A back edge has no count */
RANGE_TEST(backedges_no_count, "", 0, 0, 1, 0, 1,
	   BACKEDGES("r6 += 1", "r7 == 0", "r6 < 3", "r7 == 0"), NO_COUNT)
/* More than 16 back edges */
#define X4(s)	s s s s
RANGE_TEST(backedges_17, "", 0, 0, 1, 0, 1,
	   "1:" LIMIT_ITERATIONS "if r6 >= 3 goto 2f; r6 += 1;" X4(X4("if r7 == 9 goto 1b;"))
	   "goto 1b;", COUNT(4))

/*
 * The first value is 0..3: 'first + step * count' is 0..8. At the header r6 is its first value or
 * what one of the three latches lets through.
 */
RANGE_TEST(backedges_first_is_a_range, "", 0, 3, 1, 0, 2,
	   "1:" LIMIT_ITERATIONS "r6 += 1; if r7 == 0 goto 3f; if r7 == 2 goto 4f;"
	   "if r6 < 3 goto 1b; goto 2f; 4: if r6 < 6 goto 1b; goto 2f; 3: if r6 < 4 goto 1b;",
	   COUNTED(6, 0, 5))
/* The latches test different variables: they tell nothing about r6 */
RANGE_TEST(backedges_two_variables, "", 0, 3, 1, 0, 1,
	   BACKEDGES("r6 += 1; r7 += 1", "r3 & 1", "r6 < 3", "r7 < 6"),
	   COUNT(6))
/* A bound of 3 and a bound of 5 are joined in front of the loop */
#define PRECISE_BOUND(reg)									\
	"r4 = 2; r5 = 2; " reg " = 5; if r7 == 0 goto +1; " reg " = 3; r0 = 0;"		\
	BACKEDGES("r6 += 1", "r3 & 1", "r6 < r4", "r6 < r5")
#define EXPLORED_ONCE	__msg("has trip count 5{{$}}")
RANGE_TEST(backedges_bound1_is_precise, "", 0, 0, 1, 0, 1, PRECISE_BOUND("r4"), EXPLORED_ONCE)
RANGE_TEST(backedges_bound0_is_precise, "", 0, 0, 1, 0, 1, PRECISE_BOUND("r5"), EXPLORED_ONCE)

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R0", 0, 9))
__msg("loop at 1 has trip count 10{{$}}")
__msg("processed 4 insns")
__naked void post_cond_jlt(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;					\
	if r0 < 10 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * r7 is 10 on one path to the loop and 4096 on the other.
 * Should trigger invalid stack read if the larger one counts.
 *
 *   r0 = 0;
 *   r6 = 0;
 *   r7 = bpf_get_prandom_u32() == 42 ? 10 : 4096;
 *   do {
 *           r0++;
 *           r6++;
 *           r3 = *(fp - r0);
 *   } while (r6 < r7);
 *   return r0;
 */
SEC("xdp")
__failure
__log_level(2)
__msg("invalid variable-offset read from stack R2")
__naked void mark_bound_precise(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r7 = 4096;					\
	if r0 != 42 goto 1f;				\
	r7 = 10;					\
1:	r0 = 0;						\
	r6 = 0;						\
2:	r0 += 1;					\
	r6 += 1;					\
	r2 = r0;					\
	r2 = -r2;					\
	r2 += r10;					\
	r3 = *(u8 *)(r2 + 0);				\
	if r6 < r7 goto 2b;				\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * r6 is 4086 on one path to the loop and 0 on the other.
 * Should trigger invalid stack read if the smaller one counts.
 *
 *   r0 = 0;
 *   r6 = bpf_get_prandom_u32() == 42 ? 4086 : 0;
 *   do {
 *           r0++;
 *           r6++;
 *           r3 = *(fp - r0);
 *   } while (r6 < 4096);
 *   return r0;
 */
SEC("xdp")
__failure
__log_level(2)
__msg("invalid variable-offset read from stack R2")
__naked void mark_base_precise(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r6 = 0;						\
	if r0 != 42 goto 1f;				\
	r6 = 4086;					\
1:	r0 = 0;						\
2:	r0 += 1;					\
	r6 += 1;					\
	r2 = r0;					\
	r2 = -r2;					\
	r2 += r10;					\
	r3 = *(u8 *)(r2 + 0);				\
	if r6 < 4096 goto 2b;				\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Spill size should be taken into account for the bound.
 *
 *   r0 = 256;
 *   *(u8 *)(r10 - 8) = r0;
 *   r0 = 0;
 *   do {
 *           r0++;
 *           r1 = *(u64 *)(r10 - 8);
 *           if (r0 & 0x200) break; // gives no trip count, limit main pass iterations.
 *   } while (r0 < r1);
 *   return r0;
 */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 3 has no trip count")
__naked void eval_expr_small_spill_bound(void)
{
	asm volatile ("					\
	r0 = 256;					\
	*(u8 *)(r10 - 8) = r0;				\
	r0 = 0;						\
1:	r0 += 1;					\
	r1 = *(u64 *)(r10 - 8);				\
	if r0 & 0x200 goto 2f;				\
	if r0 < r1 goto 1b;				\
2:	exit;						\
"	::: __clobber_all);
}

/* Even when the saved value fits, the upper bytes of the slot are unknown. */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 3 has no trip count")
__naked void eval_expr_small_spill_bound_fits(void)
{
	asm volatile ("					\
	r0 = 10;					\
	*(u8 *)(r10 - 8) = r0;				\
	r0 = 0;						\
1:	r0 += 1;					\
	r1 = *(u64 *)(r10 - 8);				\
	if r0 & 0x80 goto 2f;				\
	if r0 < r1 goto 1b;				\
2:	exit;						\
"	::: __clobber_all);
}

/*
 *   r0 = 255;
 *   *(u8 *)(r10 - 8) = r0;		// narrow spill
 *   do {
 *           r0 = *(u64 *)(r10 - 8);	// wide load, widening should bail out here.
 *           r0++;
 *           *(u64 *)(r10 - 8) = r0;
 *   } while (r0 < 265);
 *   return r0;
 */
SEC("xdp")
__success
__log_level(2)
/* whatever is in the other bytes of the slot */
NO_COUNT
__naked void no_widen_small_spill_counter(void)
{
	asm volatile ("					\
	r0 = 255;					\
	*(u8 *)(r10 - 8) = r0;				\
1:	r0 = *(u64 *)(r10 - 8);				\
	r0 += 1;					\
	*(u64 *)(r10 - 8) = r0;				\
	if r0 < 265 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/* Full-width counterpart: the counter can be widened from 5 to 14. */
SEC("xdp")
__success
__log_level(2)
__msg(RANGE("2", "fp-8", 5, 14))
__naked void widen_full_spill_counter(void)
{
	asm volatile ("					\
	r0 = 5;						\
	*(u64 *)(r10 - 8) = r0;				\
1:	r0 = *(u64 *)(r10 - 8);				\
	r0 += 1;					\
	*(u64 *)(r10 - 8) = r0;				\
	if r0 < 15 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("2", "fp-8", 5, 14))
__naked void widen_acquire_release_counter(void)
{
	asm volatile (
	"r0 = 5;"
	"*(u64 *)(r10 - 8) = r0;"
"1:"
	".8byte %[load_acquire];"
	"r0 += 1;"
	".8byte %[store_release];"
	"if r0 < 15 goto 1b;"
	"exit;"
	:
	: __imm_insn(load_acquire, BPF_ATOMIC_OP(BPF_DW, BPF_LOAD_ACQ, BPF_REG_0, BPF_REG_10, -8)),
	  __imm_insn(store_release, BPF_ATOMIC_OP(BPF_DW, BPF_STORE_REL, BPF_REG_10, BPF_REG_0, -8))
	: __clobber_all);
}

/*
 * r6 is r6 or *fp-8. The byte store leaves memory at zero,
 * but the spill metadata retains 256. r6 must not be [1,256],
 * which would exclude the zero loaded from memory.
 *
 *   r0 = 0;
 *   *(u64 *)(r10 - 8) = r0;
 *   r0 = 256;
 *   *(u8 *)(r10 - 8) = r0;		// narrow spill
 *   r6 = 1;
 *   r7 = 0;
 *   do {
 *           r0 = r6;
 *           r6 = *(u64 *)(r10 - 8);
 *           r7++;
 *   } while (r7 < 2);
 *   return r0;
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
__msg("to 6: R6=scalar(smax={{[^)]*}}var_off=(0x0; 0xffffffffffffff01)) ")
#else
__msg("to 6: R6=scalar() ")
#endif
COUNT(2)
__naked void widen_any_small_spill_leaf(void)
{
	asm volatile ("					\
	r0 = 0;						\
	*(u64 *)(r10 - 8) = r0;				\
	r0 = 256;					\
	*(u8 *)(r10 - 8) = r0;				\
	r6 = 1;						\
	r7 = 0;						\
1:	r0 = r6;					\
	r6 = *(u64 *)(r10 - 8);				\
	r7 += 1;					\
	if r7 < 2 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * fp-8 is not set at the entry and is 7 later. The join must allocate the slot.
 * The unallocated entry value makes the union an unknown scalar.
 *
 *   r6 = 0;
 *   do {
 *           if (r6 == 1)
 *                   *(u64 *)(r10 - 8) = 7;
 *           r0 = *(u64 *)(r10 - 8);
 *           r6++;
 *   } while (r6 < 3);
 *   return r0;
 */
SEC("xdp")
__success __retval(7)
__log_level(2)
__msg(RANGE("1", "R6", 0, 2))
__msg("3: (79) r0 = *(u64 *)(r10 -8)         ; R0=scalar() R10=fp0 loop_stack=1")
__naked void widen_any_unallocated_slot(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:	if r6 != 1 goto 2f;				\
	*(u64 *)(r10 - 8) = 7;				\
2:	r0 = *(u64 *)(r10 - 8);				\
	r6 += 1;					\
	if r6 < 3 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/* A spilled zero entry contributes zero to the union. */
SEC("xdp")
__success __retval(7)
__log_level(2)
__msg(RANGE("2", "fp-8", 0, 7))
__naked void widen_any_zero_spill(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r6 = 0;						\
1:	if r6 != 1 goto 2f;				\
	*(u64 *)(r10 - 8) = 7;				\
2:	r0 = *(u64 *)(r10 - 8);				\
	r6 += 1;					\
	if r6 < 3 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/* A byte store inside the slot leaves STACK_MISC and an unknown scalar value. */
SEC("xdp")
__success __retval(7)
__log_level(2)
__msg(RANGE("2", "R6", 0, 2))
__msg("3: (79) r1 = *(u64 *)(r10 -8)         ; R1=scalar() R10=fp0 fp-8=m???????")
__naked void widen_any_misc_slot(void)
{
	asm volatile ("					\
	*(u8 *)(r10 - 1) = 1;				\
	r6 = 0;						\
1:	if r6 != 1 goto 2f;				\
	r1 = *(u64 *)(r10 - 8);				\
	*(u64 *)(r10 - 8) = 7;				\
2:	r0 = *(u64 *)(r10 - 8);				\
	r6 += 1;					\
	if r6 < 3 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

__naked __noinline __used static int probe_read_stack(void)
{
	asm volatile (
	"r2 = 8;"
	"r3 = 0;"
	"call %[bpf_probe_read_kernel];"
	"exit;"
	:
	: __imm(bpf_probe_read_kernel)
	: __clobber_all);
}

/*
 * r3 = r8 + 4 is linked to r8 when it enters the loop. Widening drops the link. If
 * it leaves the 4 behind then r4 = r3 + 1 is taken for r3 - 3 when r3 is compared:
 * r4 <= 7 instead of r4 <= 11, and the read of r9 looks like dead code.
 */
SEC("socket")
__failure __msg("R9 !read_ok")
__naked void widened_reg_is_not_linked(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r8 = r0;"
	"r8 &= 0xff;"
	"r3 = r8;"
	"r3 += 4;"
	"r1 = 0;"
"1:"
	"r4 = r3;"
	"r4 += 1;"
	"if r3 > 10 goto 3f;"
	"if r4 <= 7 goto 2f;"
	"r0 = *(u64 *)(r9 + 0);"
"2:"
	"r3 += 1;"
	"r1 += 1;"
	"if r1 < 2 goto 1b;"
"3:"
	"r0 = r8;"
	"exit;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

extern int bpf_stream_print_stack(int stream_id) __weak __ksym;

/*
 * The verifier fills in r2, the implicit argument of the kfunc. The call clobbers r2 and nothing
 * sets it: if r2 is live at the head of the loop it has no formula.
 */
SEC("syscall")
__success __retval(0)
__log_level(2)
__msg("loop at 1 has trip count 4{{$}}")
__naked void kfunc_implicit_arg_in_a_loop(void)
{
	asm volatile (
	"r6 = 0;"
"1:"
	"r1 = 2;"
	"call %[bpf_stream_print_stack];"
	"r6 += 1;"
	"if r6 < 4 goto 1b;"
	"r0 = 0;"
	"exit;"
	:
	: __imm(bpf_stream_print_stack)
	: __clobber_all);
}

/* to retain debug info for BTF generation */
void kfunc_root(void)
{
	bpf_stream_print_stack(0);
}

/* An unbound STACK_MISC slot must not prevent widening. */
SEC("tracepoint")
__success
__log_level(2)
__msg(RANGE("4", "R6", 0, 9))
__naked void widen_subprog_probe_read(void)
{
	asm volatile (
	"r1 = r10;"
	"r1 += -8;"
	"call probe_read_stack;"
	"r6 = 0;"
"1:"
	"r0 = *(u64 *)(r10 - 8);"
	"r1 = r10;"
	"r1 += -8;"
	"call probe_read_stack;"
	"r6 += 1;"
	"if r6 < 10 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

/*
 * The address of a stack slot is passed as a number. The helper may read what is there. It doesn't
 * write, so the counter in the slot next to it is intact.
 */
SEC("tracepoint")
__success __log_level(2)
__msg("loop at 2 has trip count 10{{$}}")
__naked void stack_address_as_a_number(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	*(u64 *)(r10 - 16) = 0;				\
1:	r1 = r10;					\
	r1 += -24;					\
	r2 = 8;						\
	r3 = r10;					\
	r3 += -16;					\
	call %[bpf_probe_read_kernel];			\
	r1 = *(u64 *)(r10 - 8);				\
	r1 += 1;					\
	*(u64 *)(r10 - 8) = r1;				\
	if r1 < 10 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	:: __imm(bpf_probe_read_kernel) : __clobber_all);
}

/* An induction variable whose range overflows s64 is widened to the full range. */
SEC("socket")
__success
__log_level(2)
__msg(RANGE("4", "R1", 0, 9) "{{.*}}R6=scalar(var_off=(0x1; 0xfffffffffffffffe))")
__msg("loop at 4 has trip count 10{{$}}")
__flag(BPF_F_TEST_STATE_FREQ)
__naked void widen_overflowing_range(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r6 = r0;					\
	r6 |= 1;	/* not an unknown scalar, those need no widening */	\
	r1 = 0;						\
1:	r6 += 24;					\
	r1 += 1;					\
	if r1 < 10 goto 1b;				\
	r0 = r6;					\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * The bound slot is unallocated at the first loop header. The verifier must
 * treat it as an unknown scalar. JSET limits main-pass iterations.
 *
 *   r0 = 0;
 *   do {
 *           r0++;
 *           r1 = *(u64 *)(r10 - 8);
 *           if (r0 & 0x80) break;
 *   } while (r0 < r1);
 *   return 0;
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
__msg("loop at 1 has no trip count")
__naked void eval_expr_unallocated_stack_bound(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;					\
	r1 = *(u64 *)(r10 - 8);				\
	if r0 & 0x80 goto 2f;				\
	if r0 < r1 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

const volatile __u32 rodata_bound = 10;
volatile __u32 data_bound = 10;

/*
 * for (i = 0; i < bound; i++): the bound is loaded in each iteration. It gives the count when the
 * map is read-only. If not, the second jump does.
 */
#define BOUND_IN_MAP_TEST(name, bound, count)					\
SEC("socket")									\
__success __retval(10) __log_level(2)						\
__msg("loop at 3 has trip count " #count "{{$}}")		\
__naked void name(void)								\
{										\
	asm volatile (								\
	"r6 = 0;"								\
	"r7 = %[" #bound "] ll;"						\
"1:	r6 += 1;"								\
	"r1 = *(u32 *)(r7 + 0);"						\
	"if r6 >= r1 goto 2f;"							\
	"if r6 < 16 goto 1b;"							\
"2:	r0 = r6;"								\
	"exit;"									\
	:: __imm_addr(bound) : __clobber_all);					\
}

BOUND_IN_MAP_TEST(bound_in_rodata, rodata_bound, 10)
BOUND_IN_MAP_TEST(bound_in_data, data_bound, 16)

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("3", "R0", 2, 9))
__msg("3: R0=scalar(smin=umin=smin32=umin32=2,smax=umax=smax32=umax32=9,{{.*}})")
__msg("loop at 3 has trip count 8{{$}}")
__msg("processed 5 insns")
__naked void post_cond_jlt_with_base(void)
{
	asm volatile ("					\
	r7 = 10 ll;	/* ldimm64 for a twist */	\
	r0 = 2;						\
1:	r0 += 1;					\
	if r0 < r7 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 1 has trip count 4{{$}}")
__naked void latch_base_differs_from_step(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r1 = r0;					\
	r1 += 1;					\
	if r1 >= 10 goto 2f;				\
	r0 += 4;					\
	goto 1b;					\
2:	r0 = r1;					\
	exit;						\
"	::: __clobber_all);
}

/* Additions and subtractions of constants are one step. Two 64-bit shifts by 32 are (u32)r6. */
#define ONE_STEP_TEST(name, first, body, jump, ret)				\
SEC("socket")									\
__success __retval(ret) __log_level(2)						\
__msg("loop at 1 has trip count 8{{$}}")				\
__naked void name(void)								\
{										\
	asm volatile (								\
	"r6 = " #first ";"							\
"1:"	body									\
	"if r6 " jump " goto 1b;"						\
	"r0 = r6;"								\
	"exit;"									\
	::: __clobber_all);							\
}

ONE_STEP_TEST(add_add, 0, "r6 += 1; r6 += 1;", "< 16", 16)
ONE_STEP_TEST(sub, 16, "r6 -= 2;", "> 0", 0)
ONE_STEP_TEST(two_shifts_by_32, 0, "r6 += 2; r6 <<= 32; r6 >>= 32;", "< 16", 16)

/*
 * @shifts are not (u32)r7: a 32-bit shift by a register that has 32 in it shifts by 32 & 31 = 0.
 * If they are taken for (u32)r7 then r7 is in [first, first + 7] and the read of r9 is dead code.
 */
#define NO_ZEXT32_TEST(name, first, shifts)					\
SEC("socket")									\
__failure __msg("R9 !read_ok")							\
__naked void name(void)								\
{										\
	asm volatile (								\
	"r7 = " #first ";"							\
	"r8 = 0;"								\
"1:	r1 = r7;"								\
	"r1 -= " #first ";"							\
	"if r1 < 8 goto 2f;"							\
	"r0 = *(u64 *)(r9 + 0);"						\
"2:	r7 += 1;"								\
	shifts									\
	"r8 += 1;"								\
	"if r8 < 8 goto 1b;"							\
	"r0 = 0;"								\
	"exit;"									\
	::: __clobber_all);							\
}

NO_ZEXT32_TEST(rsh32_by_reg_32, 100, "r7 <<= 32; r2 = 32; w7 >>= w2;")
NO_ZEXT32_TEST(lsh32_by_reg_32, 100, "r2 = 32; w7 <<= w2; r7 >>= 32;")
NO_ZEXT32_TEST(lsh_by_16, 100, "r7 <<= 16; r7 >>= 32;")
NO_ZEXT32_TEST(rsh_by_33, 100, "r7 <<= 32; r7 >>= 33;")
NO_ZEXT32_TEST(arsh_by_32, 0x7ffffffe, "r7 <<= 32; r7 s>>= 32;")

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R0", 0, 10))
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=10,{{.*}})")
__msg("loop at 1 has trip count 11{{$}}")
__msg("processed 4 insns")
__naked void post_cond_jle(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;					\
	if r0 <= 10 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R0", 0, 9))
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=9,{{.*}})")
__msg("loop at 1 has trip count 10{{$}}")
__msg("processed 5 insns")
__naked void post_cond_jge(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;					\
	if r0 >= 10 goto 2f;				\
	goto 1b;					\
2:	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R0", 0, 10))
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=10,{{.*}})")
__msg("loop at 1 has trip count 11{{$}}")
__msg("processed 5 insns")
__naked void pre_cond_jge(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	if r0 >= 10 goto 2f;				\
	r0 += 1;					\
	goto 1b;					\
2:	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=2,{{.*}})")
__msg("1: (07) r0 += 1                       ; R0=scalar(smin=umin=smin32=umin32=1,smax=umax=smax32=umax32=3,{{.*}})")
__msg("2: (55) if r0 != 0x3 goto pc-2")
__msg("3: (95) exit")
__msg("processed 4 insns")
__naked void post_cond_jne(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	r0 += 1;					\
	if r0 != 3 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R0", 1, 3))
__msg("1: R0=scalar(smin=umin=smin32=umin32=1,smax=umax=smax32=umax32=3,var_off=(0x0; 0x3)) R10=fp0 loop_stack=1")
__msg("loop at 1 has trip count 3{{$}}")
__msg("processed 4 insns")
__naked void post_cond_jne_neg_step(void)
{
	asm volatile ("					\
	r0 = 3;						\
1:	r0 += -1;					\
	if r0 != 0 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * r1 and r3 are widened independently, so the r3 == 5 path reaches the back
 * edge with r3 past the last value it takes at the header.
 */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R1", 0, 4) RANGE_TOO("R3", 0, 4))
__msg("from 3 to 4: R1=4 R3=5")
__msg("from 6 to 2: pruned")
__msg("loop at 2 has trip count 5{{$}}")
__naked void clamp_dependent_overshoot(void)
{
	asm volatile ("					\
	r1 = 0;						\
	r3 = 0;						\
1:	r3 += 1;					\
	if r3 != 5 goto 2f;				\
	r2 = 0;						\
2:	r1 += 1;					\
	if r1 != 5 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/* Same with a 32-bit dependent register */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R1", 0, 4) RANGE_TOO("R3", 0, 4))
__msg("from 3 to 4: R1=4 R3=5")
__msg("from 6 to 2: pruned")
__msg("loop at 2 has trip count 5{{$}}")
__naked void clamp_dependent_overshoot32(void)
{
	asm volatile ("					\
	r1 = 0;						\
	w3 = 0;						\
1:	w3 += 1;					\
	if w3 != 5 goto 2f;				\
	r2 = 0;						\
2:	r1 += 1;					\
	if r1 != 5 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=3,{{.*}})")
__msg("1: (15) if r0 == 0x3 goto pc+2")
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=2,{{.*}})")
__msg("2: (07) r0 += 1                       ; R0=scalar(smin=umin=smin32=umin32=1,smax=umax=smax32=umax32=3,{{.*}})")
__msg("3: (05) goto pc-3")
/* the edge of may_goto that pass 0 takes does not go through the exit */
__msg("from 1 to 4: R0=3")
__msg("4: (95) exit")
__msg("processed 5 insns")
__naked void pre_cond_je1(void)
{
	asm volatile ("					\
	r0 = 0;						\
1:	if r0 == 3 goto 2f;				\
	r0 += 1;					\
	goto 1b;					\
2:	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("1: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=2,{{.*}})")
__msg("1: (04) w0 += 1                       ; R0=scalar(smin=umin=smin32=umin32=1,smax=umax=smax32=umax32=3,{{.*}})")
__msg("2: (56) if w0 != 0x3 goto pc-2")
__msg("3: (95) exit")
__msg("processed 4 insns")
__naked void post_cond_jne32(void)
{
	asm volatile ("					\
	w0 = 0;						\
1:	w0 += 1;					\
	if w0 != 3 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/* w0 ∈ {0xffffffff, 2, 5}, w0 % 3 ∈ {0, 2, 2} ⇒ step 3 can't be preserved */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("entering loop 1")
__msg(RANGE("1", "R0", 2, 0xffffffff))
__msg("1: R0=scalar(smin=umin=2,smax=umax=0xffffffff,smin32=-1,smax32=2,{{.*}})")
__msg("loop at 1 has trip count 2{{$}}")
__naked void post_cond_jne32_overflow(void)
{
	asm volatile ("					\
	w0 = 0xffffffff;				\
1:	w0 += 3;					\
	if w0 != 5 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * w0 ∈ {0, 3, ..., 0xffffffff, 2, 5}, w0 % 3 ∈ {0, 0, ..., 0, 2, 2}
 * ⇒ step 3 can't be preserved.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R0", 0, 0xffffffff))
__msg("loop at 2 has trip count 1431655767{{$}}")
__naked void post_cond_jne32_full_range(void)
{
	asm volatile ("					\
	w0 = 0;						\
	w1 = 0;						\
1:	w0 += 3;					\
	w1 += 1;					\
	if w1 != 1431655767 goto 1b;			\
	exit;						\
"	::: __clobber_all);
}

/* r0 ∈ {-6, 0xfffffff7, 0xfffffff4}, r0 % 3 ∈ {0, 1, 1} ⇒ step 3 can't be preserved. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("1", "R0", -6, 0xfffffff7))
__msg("loop at 1 has trip count 2{{$}}")
__naked void post_cond_jne32_base_mismatch(void)
{
	asm volatile ("					\
	r0 = -6;					\
1:	w0 += -3;					\
	if w0 != -12 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * r0 ∈ {0, 0xffffffff, 0xfffffffe},
 * ⇒ the 64-bit header bounds are [0, U32_MAX], 32-bit header bounds are [-1, 0].
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("1", "R0", 0, 0xffffffff))
__msg("loop at 1 has trip count 2{{$}}")
__naked void post_cond_jne32_neg_step(void)
{
	asm volatile ("					\
	w0 = 0;						\
1:	w0 += -1;					\
	if w0 != -2 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * r0 ∈ {S64_MIN + 1, 3, 5}, r0 % 2 ∈ {1, 1, 1}
 * ⇒ step 2 and base 1 can be preserved.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("2: R0=scalar(umin=3,umax=0x8000000000000001,")
__msg("loop at 2 has trip count 2{{$}}")
__naked void post_cond_jne32_signed_boundary(void)
{
	asm volatile ("					\
	r0 = %[initial] ll;				\
1:	w0 += 2;					\
	if w0 != 5 goto 1b;				\
	exit;						\
"	:
	: __imm_const(initial, ITER_S64_MIN + 1)
	: __clobber_all);
}

/* The pre-condition also visits the header with the terminating value 3. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("1", "R0", 0, 3))
__msg("loop at 1 has trip count 4{{$}}")
__msg("4: R0=3")
__naked void pre_cond_je32(void)
{
	asm volatile ("					\
	w0 = 0;						\
1:	if w0 == 3 goto 2f;				\
	w0 += 1;					\
	goto 1b;					\
2:	exit;						\
"	::: __clobber_all);
}

/* ALU32 keeps r0 in [0, U32_MAX], so the 64-bit comparison never becomes false. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 4 has no trip count")
__naked void post_cond_alu32_jmp64(void)
{
	asm volatile ("					\
	w0 = 0;						\
	r1 = 0x100000003 ll;				\
	r9 = 0;						\
1:	"
	LIMIT_ITERATIONS
	"w0 += 1;					\
	if r0 != r1 goto 1b;				\
2:	exit;						\
"	::: __clobber_all);
}

/* The signed 32-bit comparison is always true, even when r0 exceeds INT32_MAX. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 2 has no trip count")
__naked void post_cond_alu64_jmp32(void)
{
	asm volatile ("					\
	r0 = %[initial];				\
	r9 = 0;						\
1:	"
	LIMIT_ITERATIONS
	"r0 += 1;					\
	if w0 s<= %[bound] goto 1b;			\
2:	exit;						\
"	:
	: __imm_const(initial, INT32_MAX - 1),
	  __imm_const(bound, INT32_MAX)
	: __clobber_all);
}

/* ALU32 values above INT32_MAX remain positive in a signed 64-bit comparison. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("3", "R0", 0xfffffffc, 0xfffffffe))
__msg("loop at 3 has trip count 3{{$}}")
__naked void post_cond_alu32_jmp64_bounded(void)
{
	asm volatile ("					\
	w0 = -4;					\
	r1 = 0xffffffff ll;				\
1:	w0 += 1;					\
	if r0 s< r1 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

/* The negative 64-bit counter and its exit value fit in the signed 32-bit range. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("1", "R0", -6, -2))
__msg("loop at 1 has trip count 3{{$}}")
__naked void post_cond_alu64_jmp32_bounded(void)
{
	asm volatile ("					\
	r0 = -6;					\
1:	r0 += 2;					\
	if w0 s< 0 goto 1b;				\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 1 has trip count 3{{$}}")
__naked void one_backedge_two_exits(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:	call %[bpf_get_prandom_u32];			\
	if r0 == 0 goto 2f;				\
	r6 += 1;					\
	if r6 != 3 goto 1b;				\
2:	r0 = r6;					\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

__naked __noinline __used static int returns_zero(void)
{
	asm volatile ("					\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * A loop that the compiler unrolls in part has an exit for every 'break' and 'return' in every
 * copy of its body. How many there are says nothing about the number of iterations.
 * Only the first exit is kept.
 */
SEC("xdp")
__success __log_level(2)
__msg("loop at 2 has trip count 4{{$}}")
__naked void loop_around_301_exits(void)
{
	asm volatile ("					\
	r7 = 0;						\
3:	r6 = 0;						\
1:	call returns_zero;				\
	.rept 300;					\
	if r0 == 7 goto 2f;				\
	.endr;						\
	r6 += 1;					\
	if r6 != 4 goto 1b;				\
	r7 += 1;					\
	if r7 != 4 goto 3b;				\
2:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("11: R0=scalar(smin=smin32=0,smax=umax=smax32=umax32=7,var_off=(0x0; 0x7)) R1=scalar(smin=smin32=0,smax=umax=smax32=umax32=14,var_off=(0x0; 0xe),step=0+2)")
__msg("16: (a5) if r0 < 0x8 goto pc-6")
/* second iteration */
/* iteration convergence */
__not_msg("{{^}}11:")
/* loop exit */
__msg("exiting loop 11")
__msg("17: (95) exit")
__naked void correlated_regs(void)
{
	asm volatile ("					\
	r1 = 0;						\
	*(u64*)(r10 - 8) = r1;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r0 = 0;						\
	r1 = 0;						\
1:	r2 = r6;					\
	r2 += r1;					\
	*(u8 *)(r2 + 0) = 1;				\
	r0 += 1;					\
	r1 += 2;					\
	if r0 < 8 goto 1b;				\
2:	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(map)
	: __clobber_all);
}

/*
 * k = 0
 * for (i = 0; i < 4; i++):
 *   for (j = 0; j < 4; j++):
 *     k += 1
 *     k <<= 1   // not linear
 *     k >>= 1
 * map[k] = 1    // k has to be known
 */
SEC("xdp")
__success
__log_level(2)
__msg("19: (72) *(u8 *)(r4 +0) = 1           ; R4=map_value(id={{.*}},map=map,ks=4,vs=1024,imm=16)")
__not_msg("19: ")
__msg("processed 57 insns")
__naked void nested_loops_precise_var1(void)
{
	asm volatile ("					\
	*(u64*)(r10 - 8) = 0;				\
	r1 = %[map] ll;					\
	r2 = r10;					\
	r2 += -8;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 3f;				\
	r1 = 0;						\
	r3 = 0;						\
	/* outer loop */				\
1:	r2 = 0;						\
	/* inner loop */				\
2:	r2 += 1;					\
	r3 += 1;					\
	r3 <<= 1;					\
	r3 >>= 1;					\
	if r2 < 4 goto 2b;				\
	r1 += 1;					\
	if r1 < 4 goto 1b;				\
	r4 = r0;					\
	r4 += r3;					\
	*(u8 *)(r4 + 0) = 1;				\
	r0 = 0;						\
3:	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 6 has trip count 100{{$}}")
__msg("loop at 4 has trip count 100{{$}}")
__msg("loop at 2 has trip count 100{{$}}")
__msg("processed 14 insns")
__naked void nested_loop_with_two_exits(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r6 = 0;						\
1:	r6 += 1;					\
	r7 = 0;						\
2:	r7 += 1;					\
	r8 = 0;						\
3:	r8 += 1;					\
	call %[bpf_get_prandom_u32];			\
	if r0 == 42 goto +1;				\
	goto 4f;					\
	if r8 < 100 goto 3b;				\
	if r7 < 100 goto 2b;				\
4:	if r6 < 100 goto 1b;				\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 4 has trip count 10{{$}}")
__naked void exit_loop_into_loop_header(void)
{
	asm volatile ("					\
	r1 = 0;						\
	r2 = 0;						\
loop_a_%=:						\
	r1 += 1;					\
	if r1 < 10 goto loop_a_%=;			\
loop_b_%=:						\
	r2 += 1;					\
	if r2 < 10 goto loop_b_%=;			\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * This exercises verifier.c:loop_stack_{pop,push}() implementation,
 * at 'goto d' loops 'b' and 'a' have to be popped from stack,
 * while loops 'c' and 'd' have to be pushed to stack.
 *
 *   loop a:                  // header 5
 *     loop b:                // header 6
 *       if (rand) goto d;    // 8 -> 12, side entry into inner loop d
 *       ...
 *   loop c:                  // header 11
 *     loop d:                // header 12
 *       ...
 */
SEC("xdp")
__log_level(2)
__msg("loop at 5")
__msg("loop at 6, nested in 5")
__msg("loop at 11, irreducible")
__msg("loop at 12, nested in 11")
NO_GUARD
__msg("loop at 12 has trip count 3{{$}}")
NO_GUARD
__msg("loop at 11 has trip count 4{{$}}")
NO_GUARD
__naked void enter_nested_loop_from_side(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r6 = 0;						\
	r7 = 0;						\
	r8 = 0;						\
	r9 = 0;						\
a_%=:	r6 += 1;					\
b_%=:	r7 += 1;					\
	call %[bpf_get_prandom_u32];			\
	if r0 == 5 goto d_%=;				\
	if r7 < 3 goto b_%=;				\
	if r6 < 3 goto a_%=;				\
c_%=:	r8 += 1;					\
d_%=:	r9 += 1;					\
	if r9 < 3 goto d_%=;				\
	if r8 < 3 goto c_%=;				\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Loop A (counter in r6) contains irreducible loop B (header 5),
 * which contains C (counter in r9).
 * Entering B at 'body' saves and restores r6, making it appear invariant.
 * Entering B at 'alternate' skips the save and modifies r6 instead.
 * Hence A must not have an equation for r6.
 * r9 in C still moves with the trip index.
 *
 *  0: r6 = 0;
 *     do {                              // A
 *  1:     r6++;
 *  2:     r0 = bpf_get_prandom_u32();
 *  3:     r7 = 0;
 *  4:     if (r0 > 5) goto alternate;
 *  5: B:  r8 = r6;                      // B
 *  6:     goto body;
 *  7: alternate:
 *         r8 = r6;
 *  8:     r8++;
 *  9: body:
 *         r6 = r8;
 * 10:     r9 = 0;
 *         do {                          // C
 * 11:         r9++;
 * 12:     } while (r9 < 3);
 * 13:     r7++;
 * 14:     if (r7 < 4) goto B;
 * 15: } while (r6 < 4);
 * 16: r0 = 0;
 * 17: return r0;
 */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 1{{$}}")
__msg("loop at 5, nested in 1, irreducible")
__msg("loop at 11, nested in 5")
__msg(RANGE("11", "R9", 0, 2))
__naked void nested_irreducible_loop(void)
{
	asm volatile ("					\
	r6 = 0;						\
a_%=:	r6 += 1;					\
	call %[bpf_get_prandom_u32];			\
	r7 = 0;						\
	if r0 > 5 goto alternate_%=;			\
b_%=:	r8 = r6;					\
	goto body_%=;					\
alternate_%=:						\
	r8 = r6;					\
	r8 += 1;					\
body_%=:						\
	r6 = r8;					\
	r9 = 0;						\
c_%=:	r9 += 1;					\
	if r9 < 3 goto c_%=;				\
	r7 += 1;					\
	if r7 < 4 goto b_%=;				\
	if r6 < 4 goto a_%=;				\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Loop A (counter in r6) contains irreducible loop B.
 * Loop B has an exit edge from A.
 *
 *	  r6 = 0;
 *	  do {					// A
 *	     r6++;
 *	     r0 = bpf_get_prandom_u32();
 *	     r7 = 0;
 *	     if (r0 > 5) goto alternate;
 *	     do {				// B
 *	       r7++;
 * alt:	       r0 = bpf_get_prandom_u32();
 * l1:	       if (r0 == 42)
 *		 goto exit;
 *	       r7++;
 *	     } while (r7 < 4);
 *	  } while (r6 < 4);
 *	  r0 = 0;
 * exit:  return r0;
 */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 1 has trip count 4{{$}}")
__naked void nested_irreducible_loop2(void)
{
	asm volatile ("					\
	r6 = 0;						\
a_%=:	r6 += 1;					\
	call %[bpf_get_prandom_u32];			\
	r7 = 0;						\
	if r0 > 5 goto alternate_%=;			\
b_%=:	r7 += 1;					\
alternate_%=:						\
	call %[bpf_get_prandom_u32];			\
	if r0 == 42 goto exit_%=;			\
	r7 += 1;					\
	if r7 < 4 goto b_%=;				\
	if r6 < 4 goto a_%=;				\
	r0 = 0;						\
exit_%=:exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Induction variable seeded from a non-constant value. r7 enters the loop as a
 * range aligned to 2 (prandom & 0x6 -> {0,2,4,6}) and is incremented by a
 * non-power-of-2 slope of 6. Since the entry value is not a single point, only
 * the power-of-two alignment shared by the entry value and the slope can be
 * guaranteed, so the widened step is 2.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("4", "R7", 0, 18))
__msg("R7=scalar(smin=smin32=0,smax=umax=smax32=umax32=18,var_off=(0x0; 0x1e))")
__naked void widen_nonconst_base(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r7 = r0;					\
	r7 &= 0x6;					\
	r6 = 0;						\
1:	r7 += 6;					\
	r6 += 1;					\
	if r6 < 3 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * After excluding zero from {0,4,8,12}, the interval starts at 1 while the
 * values remain multiples of 4. Widening over three iterations must preserve
 * base 0 and include 20.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("5: R7=scalar({{.*}}smax=umax=smax32=umax32=20,var_off=(0x0; 0x1c))")
__msg("loop at 5 has trip count 3{{$}}")
__naked void widen_nonconst_base_refined(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r7 = r0;					\
	r7 &= 0xc;					\
	if r7 < 1 goto 2f;				\
	r8 = 0;						\
1:	r7 += 4;					\
	r8 += 1;					\
	if r8 < 3 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Two nested loops with (1) exiting directly to (2):
 *
 *   for (r6 = 0; r6 < 4; r6++) {
 *     r7 = 0;
 *     for (; r7 <  3; r7++) {}   // (1)
 *     for (; r7 != 0; r7--) {}   // (2)
 *   }
 */
SEC("xdp")
__success
__log_level(2)
__msg(RANGE("1", "R6", 0, 3))
__msg(RANGE("2", "R7", 0, 2))
__msg("exiting loop 2")
__msg("entering loop 4")
__msg(RANGE("4", "R7", 1, 3))
__naked void sibling_inner_loops(void)
{
	asm volatile ("					\
	r6 = 0;						\
1:	r7 = 0;						\
2:	r7 += 1;					\
	if r7 < 3 goto 2b;				\
3:	r7 += -1;					\
	if r7 != 0 goto 3b;				\
	r6 += 1;					\
	if r6 < 4 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

SEC("socket")
__success
__log_level(2)
/* whatever is in the slot */
NO_COUNT
__naked void uninit_slot_counter(void)
{
	asm volatile ("					\
1:	r0 = *(u64 *)(r10 - 8);				\
	r0 += 1;					\
	*(u64 *)(r10 - 8) = r0;				\
	if r0 < 10 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * The assignment happens only on the second iteration:
 *
 *   r7 = 5;
 *   for (r6 = 0; r6 < 3; r6++)
 *           if (r6 == 1)
 *                   r7 = 10;
 *   if (r7 != 10)
 *           invalid_stack_read();
 *
 * R7 is always 10 at the real exit. Widening loses the correlation between
 * R6 and R7, leaving R7 in [5, 10] both at the loop header and after the loop.
 * Pass 0 does not prove the read. A later pass peels the trips and does not get to it.
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
__msg("2: {{.*}}R7=scalar(smin=umin=smin32=umin32=5,smax=umax=smax32=umax32=10,var_off=(0x0; 0xf)")
__msg("7: R7=scalar(smin=umin=smin32=umin32=5,smax=umax=smax32=umax32=10,var_off=(0x0; 0xf)")
__msg("invalid read from stack R10 off=0 size=8")
__naked void conditional_assignment_on_second_iteration(void)
{
	asm volatile ("					\
	r7 = 5;						\
	r6 = 0;						\
1:	if r6 >= 3 goto 3f;				\
	if r6 != 1 goto 2f;				\
	r7 = 10;					\
2:	r6 += 1;					\
	goto 1b;					\
3:	if r7 == 10 goto 4f;				\
	r0 = *(u64 *)(r10 + 0);				\
4:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * The latch bound is r7 or 100, so it is not invariant:
 *
 *   u64 i = 0, n = 3;
 *   for (;;) {
 *           ++i;
 *           if (i >= n)
 *                   break;
 *           if (i == 1)
 *                   n = 100;
 *   }
 */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 2 has trip count 100{{$}}")
__naked void changing_latch_bound(void)
{
	asm volatile ("					\
	r6 = 0;						\
	r7 = 3;						\
loop_%=:						\
	r6 += 1;					\
	if r6 >= r7 goto exit_%=;			\
	if r6 != 1 goto next_%=;			\
	r7 = 100;					\
next_%=:						\
	goto loop_%=;					\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * Join two stack pointer offsets, r7 and r8. The loop does not change r8.
 * The joined range [-16, -8] still points to initialized stack memory,
 * so dereferencing r7 after the loop is safe.
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
__msg(RANGE("7", "R7", -16, -8))
__msg("7: {{.*}}R7=fp(smin=smin32=-16,smax=smax32=-8,")
__msg("12: R7=fp(smin=smin32=-16,smax=smax32=-8,")
__naked void conditional_stack_pointer_assignment(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 16) = 0;				\
	*(u64 *)(r10 - 8) = 0;				\
	r7 = r10;					\
	r7 += -16;					\
	r8 = r10;					\
	r8 += -8;					\
	r6 = 0;						\
1:	if r6 >= 3 goto 3f;				\
	if r6 != 1 goto 2f;				\
	r7 = r8;					\
2:	r6 += 1;					\
	goto 1b;					\
3:	r0 = *(u64 *)(r7 + 0);				\
	exit;						\
"	::: __clobber_all);
}

/*
 * Both choices are valid, but combining their offsets while retaining
 * small_map's metadata would invent small_map + 32, outside its value.
 *
 *   r6 = lookup(small_map, 0);
 *   r7 = lookup(map, 0) + 32;
 *   for (r8 = 0; r8 < 3; r8++) {
 *           if (r8 == 1)
 *                   r6 = r7;
 *           r0 = *(u32 *)(r6 + 0);
 *   }
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
__msg("loop at 17 has trip count 3{{$}}")
__naked void no_widen_any_map_origin(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[small_map] ll;				\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 3f;				\
	r6 = r0;					\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 3f;				\
	r7 = r0;					\
	r7 += 32;					\
	r8 = 0;						\
1:	if r8 != 1 goto 2f;				\
	r6 = r7;					\
2:	r0 = *(u32 *)(r6 + 0);				\
	r8 += 1;					\
	if r8 < 3 goto 1b;				\
3:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(small_map), __imm_addr(map)
	: __clobber_all);
}

__naked __noinline __used static int any_stack_origin_callee(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r6 = r1;					\
	r7 = r10;					\
	r7 += -8;					\
	r8 = 0;						\
1:	if r8 != 1 goto 2f;				\
	r6 = r7;					\
2:	r8 += 1;					\
	if r8 < 3 goto 1b;				\
	r0 = *(u64 *)(r6 + 0);				\
	exit;						\
"	::: __clobber_all);
}

/*
 * The callee chooses between caller fp-16 and its own fp-8:
 *
 *   r6 = r1;
 *   r7 = fp - 8;
 *   for (r8 = 0; r8 < 3; r8++)
 *           if (r8 == 1)
 *                   r6 = r7;
 *   return *(u64 *)r6;
 *
 * Both locations hold zero. Their offsets belong to different frames
 * and cannot be combined into one stack pointer.
 */
SEC("xdp")
__success __retval(0)
__log_level(2)
__not_msg("has no trip count")
__naked void no_widen_any_stack_origin(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 16) = 0;				\
	r1 = r10;					\
	r1 += -16;					\
	call any_stack_origin_callee;			\
	exit;						\
"	::: __clobber_all);
}

__naked __noinline __used static int scrub_slot_callee(void)
{
	asm volatile ("					\
	*(u32 *)(r1 + 4) = 1;				\
	call %[bpf_get_prandom_u32];			\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * The callee turns the caller's fp-4 from zero into misc, so the states at the call site
 * differ between the first and the second iteration, while the states inside
 * the callee are identical. Verification fails with an infinite loop error if
 * states.c:current_loop() does not search upper frames for active loops.
 */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("3", "R6", 0, 9))
COUNT(10)
__naked void clamp_callee_state_pruning(void)
{
	asm volatile ("					\
	r1 = 0;						\
	*(u32 *)(r10 - 4) = r1;				\
	r6 = 0;						\
1:	r1 = r10;					\
	r1 += -8;					\
	call scrub_slot_callee;				\
	r6 += 1;					\
	if r6 < 10 goto 1b;				\
	r0 = *(u32 *)(r10 - 4);				\
	exit;						\
"	::: __clobber_all);
}

/*
 * The inner loop turns the byte at fp-4 from zero into misc. On the next outer
 * iteration, the states inside the inner loop match its first invocation.
 */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("3", "R6", 0, 9))
__msg(RANGE("4", "R7", 0, 2))
__naked void clamp_nested_loop_state_pruning(void)
{
	asm volatile ("					\
	r1 = 0;						\
	*(u16 *)(r10 - 4) = r1;				\
	r6 = 0;						\
1:	r7 = 0;						\
2:	*(u8 *)(r10 - 4) = 1;				\
	r7 += 1;					\
	if r7 < 3 goto 2b;				\
	r6 += 1;					\
	if r6 < 10 goto 1b;				\
	r0 = *(u16 *)(r10 - 4);				\
	exit;						\
"	::: __clobber_all);
}

/*
 * Same as above, but the inner loop has no linear counter
 * with a precise r7. The states at its header still match between the outer
 * iterations and must not be reported as an infinite loop: the path between
 * them crosses the back edge of the terminating outer loop.
 */
SEC("socket")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("3", "R6", 0, 9))
__msg("loop at 5 has trip count 2{{$}}")
__naked void clamp_nested_unrolled_loop_state_pruning(void)
{
	asm volatile ("					\
	w1 = 1;						\
	*(u32 *)(r10 - 8) = r1;				\
	r6 = 0;						\
1:	*(u32 *)(r10 - 4) = 1;				\
	r7 = 1;						\
2:	r7 *= 2;					\
	if r7 < 4 goto 2b;				\
	r6 += 1;					\
	if r6 < 10 goto 1b;				\
	r0 = *(u32 *)(r10 - 8);				\
	exit;						\
"	::: __clobber_all);
}

/*
 * A number in a part of the stack slot fp-8. It does not take the trip count from the loop.
 */
#define PARTIAL_SPILL_TEST(name, sz, count, expect, first, body)			\
SEC("socket")									\
__success __log_level(2)							\
expect COUNT(count)								\
__naked void name(void)								\
{										\
	asm volatile (								\
	"call %[bpf_get_prandom_u32];"						\
	"w0 = w0;"								\
	"r1 = 0;"								\
	"r6 = 0;"								\
	first									\
"1:"	body									\
	"r6 += 1;"								\
	"if r6 < " #count " goto 1b;"						\
	"r0 = *(" #sz " *)(r10 - 8);"						\
	"exit;"									\
	:: __imm(bpf_get_prandom_u32) : __clobber_all);				\
}

#define SPILL32_0	"*(u32 *)(r10 - 8) = r1;"
#define SPILL32_INC	"r1 = *(u32 *)(r10 - 8); w1 += 1; *(u32 *)(r10 - 8) = r1;"
#define NOT_UNROLLED	__msg(RANGE("{{[0-9]+}}", "R6", 0, 0xf423f))

/* 'if (...) cnt++' */
PARTIAL_SPILL_TEST(partial_spill32_inc, u32, 10, ONCE,
	SPILL32_0, "if r6 & 1 goto 2f;" SPILL32_INC "2:")
PARTIAL_SPILL_TEST(partial_spill16_inc, u16, 10, ONCE,
	"*(u16 *)(r10 - 8) = r1;", "r1 = *(u16 *)(r10 - 8); w1 += 1; *(u16 *)(r10 - 8) = r1;")
/* A loop in the loop does it */
PARTIAL_SPILL_TEST(partial_spill32_inc_in_nested_loop, u32, 10, ONCE,
	SPILL32_0, "r7 = 0; 2:" SPILL32_INC "r7 += 1; if r7 < 3 goto 2b;")
/* Two slots feed each other */
PARTIAL_SPILL_TEST(partial_spill32_two_slots, u32, 10, ONCE,
	SPILL32_0 "*(u32 *)(r10 - 16) = r1;",
	"r2 = *(u32 *)(r10 - 16);" SPILL32_INC "*(u32 *)(r10 - 16) = r1; *(u32 *)(r10 - 8) = r2;")
/* 'if (...) found = 1' */
PARTIAL_SPILL_TEST(partial_spill32_flag, u32, 1000000, NOT_UNROLLED,
	SPILL32_0, "if r6 != 77 goto 2f; r1 = 1; *(u32 *)(r10 - 8) = r1; 2:")
/* 'prev = last; last = i' */
PARTIAL_SPILL_TEST(partial_spill32_copy_of_counter, u32, 1000000, NOT_UNROLLED,
	SPILL32_0, "r7 = *(u32 *)(r10 - 8); *(u32 *)(r10 - 8) = r6;")
/* A copy of a partial spill that the loop does not change */
PARTIAL_SPILL_TEST(partial_spill32_copy_of_invariant, u32, 1000000, NOT_UNROLLED,
	SPILL32_0 "r1 = 5; *(u32 *)(r10 - 16) = r1;",
	"r7 = *(u32 *)(r10 - 8); r1 = *(u32 *)(r10 - 16); *(u32 *)(r10 - 8) = r1;")
/* The loop writes the partial spill before it reads it. Only the other half of the slot is live. */
PARTIAL_SPILL_TEST(partial_spill32_dead_at_the_head, u32, 1000000, NOT_UNROLLED,
	SPILL32_0, "call %[bpf_get_prandom_u32]; *(u32 *)(r10 - 8) = r0; r1 = *(u32 *)(r10 - 4);")
/* Nothing is known about the 32 bits in the partial spill: they are their own widening */
PARTIAL_SPILL_TEST(partial_spill32_unknown, u32, 1000000, NOT_UNROLLED,
	"*(u32 *)(r10 - 8) = r0;", SPILL32_INC)

/*
 * 'u32 i' in fp-8 is a counter: SPILL32_INC is 'i++'. It has a formula. The rows are those of
 * RANGE_TEST: r6 is the first value, r7 is the bound, r9 is the number of iterations.
 */
#define SPILL32_LOOP(body)	"*(u32 *)(r10 - 8) = r6; 1:" LIMIT_ITERATIONS body
#define SPILL32_LOAD		"r1 = *(u32 *)(r10 - 8);"
#define SPILL32_COUNTED(count, min, max)							\
	__retval(count) NO_GUARD __msg(RANGE("{{[0-9]+}}", "fp-8", min, max)) COUNT(count)

/* On big-endian '*(u32 *)(r10 - 8)' is the high half of the slot: there is no formula for it. */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
/* Only the low half of the register that is stored at first gets to the slot */
RANGE_TEST(spill32_inc, "", 7ULL << 32, 7ULL << 32, 1, 5, 5,
	   SPILL32_LOOP(SPILL32_INC "if r1 != r7 goto 1b;"),
	   __retval(5) COUNT(5))
/* The jump tests a second load of the counter */
RANGE_TEST(spill32_second_load, "", 0, 0, 1, 5, 5,
	   SPILL32_LOOP(SPILL32_INC SPILL32_LOAD "if w1 != w7 goto 1b;"),
	   SPILL32_COUNTED(5, 0, 4))
/* What a compiler makes without 32-bit insns */
RANGE_TEST(spill32_add64, "", 0, 0, 1, 5, 5,
	   SPILL32_LOOP(SPILL32_LOAD "r1 += 1; *(u32 *)(r10 - 8) = r1; r1 <<= 32; r1 >>= 32;"
			"if r1 != r7 goto 1b;"), SPILL32_COUNTED(5, 0, 4))
/* 'first + step * count' is 0..8. The latch lets 5 through. */
RANGE_TEST(spill32_first_is_a_range, "", 0, 3, 1, 6, 6,
	   SPILL32_LOOP(SPILL32_INC "if w1 < w7 goto 1b;"), SPILL32_COUNTED(6, 0, 5))
RANGE_TEST(spill32_first_is_a_range_pre, "", 0, 3, 1, 6, 6,
	   SPILL32_LOOP(SPILL32_LOAD "if r1 >= r7 goto 2f;" SPILL32_INC "goto 1b;"),
	   SPILL32_COUNTED(7, 0, 6))
/* 2 and 0 in the slot are joined in front of the loop */
RANGE_TEST(spill32_first_is_precise, "", 0, 0, 1, 0, 1,
	   "if r7 == 0 goto +1; r6 = 2;" SPILL32_LOOP(SPILL32_INC "if w1 != 5 goto 1b;"),
	   __msg("has trip count 5{{$}}"))
/* The slot holds 64 bits when the loop starts. Nothing reads the high half: it's dead. */
RANGE_TEST(spill32_first_is_64bit, "", 0, 0, 1, 5, 5,
	   "*(u64 *)(r10 - 8) = r6; 1:" LIMIT_ITERATIONS SPILL32_INC "if w1 != w7 goto 1b;",
	   SPILL32_COUNTED(5, 0, 4))
/* A 64-bit spill of i. Its upper 32 bits are dead: the low 32 bits are the induction variable. */
#define SEXT32_SPILL_LOOP(bound)								\
	"1:" BUF("*(u32 *)(r10 - 16)") "w1 = *(u32 *)(r10 - 16); w1 += 1; r3 = (s32)r1;"	\
	"*(u64 *)(r10 - 16) = r3; if w1 != " #bound " goto 1b;"
SEXT32_TEST(sext32_iv_hi32_dead, 0, SEXT32_SPILL_LOOP(8), __success __retval(8)
	    __msg(RANGE("{{[0-9]+}}", "fp-16", 0, 7)) __msg("has trip count 8{{$}}"))
SEXT32_TEST(sext32_iv_hi32_dead_oob, 0, SEXT32_SPILL_LOOP(9), OOB)
/* The iv makes the address of a spill. Nothing reads the spill, so no check fails. */
PARTIAL_SPILL_TEST(spill32_is_a_stack_offset, u32, 4,
	__msg(RANGE("{{[0-9]+}}", "fp-8", 0, 24)),
	SPILL32_0, SPILL32_LOAD "r2 = r10; r2 += -48; r2 += r1; *(u64 *)(r2 + 0) = r6;"
	"w1 += 8; *(u32 *)(r10 - 8) = r1;")
/* But there is no exact address to lose when nothing is known about the number */
PARTIAL_SPILL_TEST(spill32_unknown_is_a_stack_offset, u32, 1000000,
	__msg(RANGE("{{[0-9]+}}", "fp-8", 0, 0xffffffff)),
	"*(u32 *)(r10 - 8) = r0;", SPILL32_LOAD "r2 = r1; r2 &= 24; r3 = r10; r3 += -48; r3 += r2;"
	"*(u64 *)(r3 + 0) = r6; w1 += 8; *(u32 *)(r10 - 8) = r1;")
#endif

/* A step above S16_MAX has no range, as with a register */
PARTIAL_SPILL_TEST(spill32_large_step, u32, 4, ONCE,
	SPILL32_0, SPILL32_LOAD "w1 += 0x8000; *(u32 *)(r10 - 8) = r1;")
/* No formula: the load extends the sign, */
RANGE_TEST(spill32_sext_load, "", 0, 0, 1, 5, 5,
	   SPILL32_LOOP(SPILL32_INC "r1 = *(s32 *)(r10 - 8); if r1 != r7 goto 1b;"), COUNT(5))
/* the sum is made from a different slot. */
RANGE_TEST(spill32_other_slot, "", 0, 0, 1, 5, 5,
	   "*(u32 *)(r10 - 16) = r6;"
	   SPILL32_LOOP(SPILL32_LOAD "if w1 == w7 goto 2f; r1 = *(u32 *)(r10 - 16); w1 += 1;"
			"*(u32 *)(r10 - 8) = r1; goto 1b;"), NO_COUNT)

/*
 * r7 starts as 1 + 6*k and invariant r8 as 1 + 9*k (0 <= k <= 3).
 * The join of r7 and r8 must preserve base 1 and step gcd(6, 9) = 3.
 */
SEC("xdp")
__success __retval(1)
__log_level(2)
__msg("r7 += 1 {{.*}}step=1+6)")
__msg("r8 += 1 {{.*}}step=1+9)")
__msg(RANGE("9", "R7", 1, 28))
__msg("9: {{.*}}R7=scalar({{.*}},step=1+3)")
__msg("14: R7=scalar({{.*}},step=1+3)")
__naked void conditional_scalar_assignment_gcd(void)
{
	asm volatile ("					\
	call %[bpf_get_prandom_u32];			\
	r0 &= 3;					\
	r7 = r0;					\
	r7 *= 6;					\
	r7 += 1;					\
	r8 = r0;					\
	r8 *= 9;					\
	r8 += 1;					\
	r6 = 0;						\
1:	if r6 >= 3 goto 3f;				\
	if r6 != 1 goto 2f;				\
	r7 = r8;					\
2:	r6 += 1;					\
	goto 1b;					\
3:	r0 = r7;					\
	r0 %%= 3;					\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Registers that have no linear formula, and the state that enters the loop stands for all
 * iterations all the same. r7 is what @init makes of an unknown number, r8 is unknown.
 */
#define NOT_LINEAR_TEST(name, init, op, expect)					\
SEC("socket")									\
__success __log_level(2)							\
expect										\
__naked void name(void)								\
{										\
	asm volatile (								\
	"call %[bpf_get_prandom_u32];"						\
	"r8 = r0;"								\
	"call %[bpf_get_prandom_u32];"						\
	"r7 = r0;"								\
	init									\
	"r6 = 0;"								\
"1:"	op									\
	"r6 += 1;"								\
	"if r6 < 8 goto 1b;"							\
	"r0 = r7;"								\
	"r0 &= 1;"								\
	"exit;"									\
	:: __imm(bpf_get_prandom_u32) : __clobber_all);				\
}

/* [0, max] that loses bits is in [0, max], and a bit that is 0 stays 0 */
#define LOSES_BITS(max)	NO_GUARD __msg("R7=scalar({{.*}}var_off=(0x0; " #max "))") COUNT(8)

NOT_LINEAR_TEST(and_clears_a_bit, "r7 &= 255;", "r1 = 1; r1 <<= r6; r1 ^= -1; r7 &= r1;",
		LOSES_BITS(0xff))
NOT_LINEAR_TEST(and_on_the_right, "r7 &= 255;", "r1 = r8; r1 &= r7; r7 = r1;", LOSES_BITS(0xff))
NOT_LINEAR_TEST(and_0_or_64, "r7 &= 64;", "r7 &= r8;", LOSES_BITS(0x40))
NOT_LINEAR_TEST(zext32_or_nothing, "r7 >>= 8;", "if r8 == 0 goto +1; w7 = w7;",
		LOSES_BITS(0xffffffffffffff))
/* bit 6 stays */
NOT_LINEAR_TEST(and_64_to_127, "r7 &= 63; r7 |= 64;", "r7 &= 127;", __msg(RANGE("{{[0-9]+}}", "R7", 64, 127)))
/* '>>' does not make a number greater */
NOT_LINEAR_TEST(rsh_on_one_path, "r7 &= 255;", "if r8 == 0 goto +1; r7 >>= 1;",
		LOSES_BITS(0xff))
NOT_LINEAR_TEST(rsh_then_and, "r7 &= 255;", "r7 >>= 1; r7 &= r8;", LOSES_BITS(0xff))
NOT_LINEAR_TEST(lsh_grows, "r7 &= 15;", "r7 <<= 1;", __msg("R7=scalar() "))

/* bpf_compute_const_regs() knows that r7 is the same constant in each iteration */
#define NOT_CHANGED	__msg(RANGE("{{[0-9]+}}", "R6", 0, 7))
NOT_LINEAR_TEST(same_constant, "r7 = 17;", "r7 &= 31;", NOT_CHANGED)
NOT_LINEAR_TEST(same_wide_constant, "r7 = 0xffffffff00000011 ll;", "r7 &= -239;", NOT_CHANGED)

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, char[64]);
} map64 SEC(".maps");

/*
 * A conditional jump refines the registers and stack slots that are linked to what it tests.
 * r6: 64 bytes. r7: a scalar below 256. r8: an unbounded scalar. r9: the context.
 * The test leaves an address in r1.
 */
#define LINKED_SEC(sec, name, expect, body)					\
SEC(sec) expect									\
__naked void name(void)								\
{										\
	asm volatile (								\
	"r9 = r1; r1 = 0; *(u32 *)(r10 - 4) = r1; r2 = r10; r2 += -4; r1 = %[map64] ll;"	\
	"call %[bpf_map_lookup_elem]; if r0 == 0 goto out_%=; r6 = r0;"		\
	"call %[bpf_get_prandom_u32]; r7 = r0; r7 &= 255;"			\
	"call %[bpf_ktime_get_ns]; r8 = r0;"					\
	body									\
	"r0 = *(u8 *)(r1 + 0);"							\
	"out_%=: r0 = 0; exit;"							\
	:									\
	: __imm(bpf_map_lookup_elem), __imm(bpf_get_prandom_u32), __imm(bpf_ktime_get_ns),	\
	  __imm(bpf_dynptr_from_skb), __imm(bpf_dynptr_slice_rdwr),		\
	  __imm(bpf_ringbuf_reserve), __imm(bpf_ringbuf_discard), __imm(bpf_loop),	\
	  __imm_addr(map64), __imm_addr(ringbuf)				\
	: __clobber_all);							\
}
#define LINKED(name, expect, body)	LINKED_SEC("socket", name, expect, body)

#define VALID	__success __retval(0)
#define MAP_OOB	__failure __msg("invalid access to map value")
#define UNBOUND	__failure __msg("unbounded min value")
#define OUTSIDE	__failure __msg("value is outside of the allowed memory range")

/* r3 is the address in r1 as a scalar. It does not bound the offset of r1. */
LINKED(pointer_is_not_scalar, __failure,
	"r7 &= 127; r1 = r6; r1 += r7; r3 = r1; r3 = le64 r3; if r3 < 64 goto out_%=; r1 += -64;")

/*
 *	p = buf + i; if (i > 63) return 0; c = *p;
 * The jump bounds i. r1 is r6 + r7 and r6 is live: r1 is recomputed.
 */
#define USE_R6	"r0 = *(u8 *)(r6 + 0);"

LINKED(index_tested_after_the_add, VALID, "r1 = r6; r1 += r7; if r7 > 63 goto out_%=;" USE_R6)
LINKED(low_32_bits_of_the_index_tested, __failure __msg("R1 unbounded memory access"),
	"r2 = 0x1000000ff ll; r2 &= r8; r1 = r6; r1 += r2; w3 = w2; if r3 > 63 goto out_%=;" USE_R6)
/*
 * A dynptr at r10 - 16. r7 is r10 - 32, r1 is r7 + r8, the jump makes r8 a constant.
 * 'r1 += r8' refuses 0x100000010: r1 is left as it is. As an int r10 + 0xfffffff0 is r10 - 16.
 */
#define DYNPTR_AT(index)							\
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"	\
	"r8 >>= 1; r7 = r10; r7 += -32; r1 = r7; r1 += r8; r2 = " index " ll;"	\
	"if r8 != r2 goto out_%=; r2 = 0; r3 = r7; r4 = 0; call %[bpf_dynptr_slice_rdwr]; r1 = r6;"

LINKED_SEC("tc", index_is_constant, VALID, DYNPTR_AT("16"))
LINKED_SEC("tc", index_is_constant_that_the_add_refuses,
	__failure __msg("dynptr has to be at a constant offset"), DYNPTR_AT("0x100000010"))
/* r7 is -2 or 5. Its low 2 bits are not 3: the path is infeasible, and r6 + r7 + 2 is empty. */
LINKED(index_is_empty, VALID __flag(BPF_F_TEST_REG_INVARIANTS),
	"r7 &= 1; r7 *= 7; r7 += -2; r1 = r6; r1 += r7; r1 += 2; if r7 & 1 goto l_%=; goto out_%=;"
	"l_%=: if r7 & 2 goto m_%=; goto out_%=; m_%=: r1 += 1;" USE_R6)

/*
 *	n = hdr.len; m = n + 1; if ((u32)(n - 1) > 61) return 0; c = buf[m];
 * n is a u16. r3 and r4 are r2 + a constant modulo 2^32, and the slot + a constant modulo 2^16.
 * r3 does not fit in a u16.
 */
#define U16_FILL(m)								\
	"*(u64 *)(r10 - 8) = r8; r2 = *(u16 *)(r10 - 8); r3 = " m "; r3 += 1; w4 = w2;"	\
	"w4 += -1; if r4 > 61 goto out_%=; r1 = r6; r1 += r3;"

LINKED(outermost_common_base, VALID, U16_FILL("r2"))
LINKED(innermost_common_base, UNBOUND, U16_FILL("r8"))
/*
 *	u8 n; .. if (n > 3) return 0; c = buf[n * 16];
 * n is in a 64-bit register, the compiler tests a masked copy. r2 is (u8)r8. If r8 fits in a u8 too
 * the jump bounds it.
 */
#define MASKED_COPY(shift)							\
	"r8 >>= " shift "; r2 = r8; r2 &= 255; if r2 > 3 goto out_%=; r8 <<= 4; r1 = r6; r1 += r8;"

LINKED(masked_copy_tested, VALID, MASKED_COPY("56"))
LINKED(masked_copy_tested_256_is_0, MAP_OOB, MASKED_COPY("55"))
/*
 *	p = &hdr[n]; if (n >= 4) return 0; c = p->type;
 * sizeof(hdr[0]) is 20, n is a u8 in a slot, hdr is live in a slot. The jump bounds r2. The
 * expression of r1, *fp-16 + (u8)*fp-24 * 20, is evaluated in the state after the jump.
 */
#define HDR(cnt)								\
	"*(u64 *)(r10 - 16) = r6; *(u64 *)(r10 - 24) = r8; r2 = *(u64 *)(r10 - 24); r2 &= 255;"	\
	"r3 = r2; r3 *= 20; r1 = *(u64 *)(r10 - 16); r1 += r3; r3 = " cnt ";"	\
	"if r3 > r2 goto l_%=; goto out_%=; l_%=: r0 = *(u64 *)(r10 - 16);"

LINKED(scaled_index_tested_after_the_add, VALID, HDR("4"))
LINKED(scaled_index_tested_after_the_add_oob, MAP_OOB, HDR("5"))
/* both branches evaluate in their own state: r7 is 8 or more in the one, less in the other */
LINKED(scaled_index_in_the_other_branch, MAP_OOB,
	"r2 = r7; r2 *= 8; r1 = r6; r1 += r2; if r7 > 7 goto l_%=; goto out_%=; l_%=:" USE_R6)
LINKED(scaled_index_is_32bit, VALID,
	"w2 = w7; w2 *= 16; r1 = r6; r1 += r2; if r7 > 3 goto out_%=;" USE_R6)
/* w2 wraps: r8 is 0x10000003 */
LINKED(scaled_index_is_32bit_and_wraps, __failure,
	"r8 >>= 32; w2 = w8; w2 *= 16; r3 = r8; r3 *= 16; if r2 > 48 goto out_%=;"
	"r1 = r6; r1 += r3;")
LINKED(scalar_is_evaluated, VALID,
	"r3 = r7; r3 *= 8; r2 = 63; r2 -= r3; if r7 > 7 goto out_%=; r1 = r6; r1 += r2;")
LINKED(scalar_is_evaluated_oob, __failure,
	"r3 = r7; r3 *= 8; r2 = 63; r2 -= r3; if r7 > 8 goto out_%=; r1 = r6; r1 += r2;")
/* the operand r8 + 1 is dead, its leader is r8 */
LINKED(leader_plus_constant, VALID,
	"r4 = r8; r4 += 1; r2 = r4; r2 *= 8; r4 = 0; if r8 > 6 goto out_%=; r1 = r6; r1 += r2;")
LINKED(leader_plus_constant_oob, MAP_OOB,
	"r4 = r8; r4 += 1; r2 = r4; r2 *= 8; r4 = 0; if r8 > 7 goto out_%=; r1 = r6; r1 += r2;")
LINKED(shifted_index, VALID,
	"r2 = r8; r2 >>= 2; r1 = r6; r1 += r2; if r8 > 255 goto out_%=;" USE_R6)
/* r8 is dead at the jump. Its leader r3 holds 32 or 8 bits of it: r8 is 1 << 32, 1 << 8 */
LINKED(remainder_of_low_32_bits, MAP_OOB,
	"w3 = w8; r2 = r8; r2 %%= 100; r8 = 0; if r3 > 63 goto out_%=; r1 = r6; r1 += r2;")
/* r8 >> 32 has a leader and no value */
LINKED(operand_has_a_leader_but_no_value, __failure __msg("R1 unbounded memory access"),
	"w3 = w8; r2 = r8; r2 >>= 32; r2 += r7; r8 = 0; if r7 != 0 goto out_%=;"
	"r1 = r6; r1 += r2; r0 = r3;")
/* the bound is filled from 8 bytes: a 32-bit spill below 4 bytes that nobody knows */
LINKED(bound_of_loop_above_a_32bit_spill, MAP_OOB,
	"*(u64 *)(r10 - 16) = r8; r3 = 5; *(u32 *)(r10 - 16) = r3; r1 = 0;"
	"l_%=: r2 = *(u64 *)(r10 - 16); r1 += 1; if r1 < r2 goto l_%=; r1 *= 12; r1 += r6;")
LINKED(zero_extension_of_low_8_bits, MAP_OOB,
	"r3 = r8; r3 &= 0xff; r2 = r8; r2 &= 0xffff; r2 *= 8; r8 = 0; if r3 > 7 goto out_%=;"
	"r1 = r6; r1 += r2;")
/* Two slots have the expression (spill32 r8). Their upper halves differ: r3 is 1 << 32 */
LINKED(two_partial_spills_of_one_value, __failure,
	"r4 = 0; *(u64 *)(r10 - 16) = r4; *(u32 *)(r10 - 16) = r8; r4 = 0x100000000 ll;"
	"*(u64 *)(r10 - 24) = r4; *(u32 *)(r10 - 24) = r8; r2 = *(u64 *)(r10 - 16);"
	"r3 = *(u64 *)(r10 - 24); if r2 > 63 goto out_%=; r1 = r6; r1 += r3;")
/* r3 is r6 + 0, 8 .. 56. r3 + r8 is not a multiple of 8: 8 bytes at 63 */
LINKED(step_of_the_address_base, MAP_OOB,
	"r2 = r7; r2 &= 7; r2 <<= 3; r3 = r6; r3 += r2; r8 >>= 32; r1 = r3; r1 += r8;"
	"if r8 > 7 goto out_%=; r0 = *(u64 *)(r1 + 0); r0 = *(u8 *)(r3 + 0);")
/* The divisor is a range that has 0: the quotient is not known, whatever the jump tells */
LINKED(dividend_tested, VALID,
	"r3 = r7; r2 = r8; r2 s/= r3; if r8 > 7 goto out_%=; r2 &= 63; r1 = r6; r1 += r2; r0 = r3;")
/* r7 is another value at the jump than in r9 */
LINKED(operand_is_overwritten, MAP_OOB,
	"r9 = r7; r9 *= 8; call %[bpf_get_prandom_u32]; r7 = r0; r7 &= 255;"
	"if r7 > 7 goto out_%=; r1 = r6; r1 += r9;")
/* r7 is 0..63, so 63 - r7 is 0..63 */
LINKED(pointer_minus_index, VALID,
	"r1 = r6; r1 += 63; r1 -= r7; if r7 > 63 goto out_%=;" USE_R6)
LINKED(pointer_minus_index_oob, __failure __msg("R1 min value is"),
	"r1 = r6; r1 += 63; r1 -= r7; if r7 > 64 goto out_%=;" USE_R6)
/* r3 is an address as a scalar. r6 + r7 * 2 has the offset [0, 14]: that is not the range of r3 */
LINKED(offset_of_pointer_is_not_scalar, UNBOUND,
	"r2 = r7; r2 *= 2; r5 = r6; r5 += r2; r3 = r5; r3 = le64 r3; if r7 > 7 goto out_%=;"
	"r1 = r6; r1 += r3;")
LINKED(product_of_pointer, UNBOUND,
	"r5 = r6; r5 += r7; r3 = r5; r3 = le64 r3; r3 *= 2; if r7 > 7 goto out_%=;"
	"r1 = r6; r1 += r3;")
/* As index_is_constant_that_the_add_refuses: r7 + r8 * 16 is r10 - 32 + 0x100000010 */
LINKED_SEC("tc", scaled_index_that_the_add_refuses,
	__failure __msg("dynptr has to be at a constant offset"),
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"
	"r8 >>= 8; r7 = r10; r7 += -32; r3 = r8; r3 *= 16; r1 = r7; r1 += r3; r2 = 0x10000001 ll;"
	"if r8 != r2 goto out_%=; r2 = 0; r3 = r7; r4 = 0; call %[bpf_dynptr_slice_rdwr]; r1 = r6;")

/*
 *	static void clamp(struct buf *b) { if (b->len > 63) b->len = 0; }
 *	clamp(&b); c = b.data[b.len];
 * The callee tests memory of its caller: the slot is refined. Not if it may have been written since
 * the load. r1 and r4 point to b.len, r2 is not bounded.
 */
#define CLAMP(name, before_the_jump)						\
static __naked __noinline __used void name(void)				\
{										\
	asm volatile (								\
	"r3 = *(u64 *)(r1 + 0);" before_the_jump				\
	"if r3 <= 63 goto +2; r3 = 0; *(u64 *)(r1 + 0) = r3; r0 = 0; exit;"	\
	::: __clobber_all);							\
}
#define CALL_R2(set_r2, callee)							\
	"*(u64 *)(r10 - 16) = r8; r1 = r10; r1 += -16; r4 = r1;" set_r2		\
	"call " #callee "; r2 = *(u64 *)(r10 - 16); r1 = r6; r1 += r2;"
#define CALL(callee)	CALL_R2("r2 = r8; r2 >>= 1;", callee)

CLAMP(clamp, "")
LINKED(callee_tests_memory_of_caller, VALID, CALL(clamp))
CLAMP(store_and_clamp, "*(u64 *)(r1 + 0) = r2;")
/* It tests r8 and stores r8 / 2. If r8 is 0..63 then r8 / 2 is 0..31. Else it stores 0. */
LINKED(callee_writes_memory_of_caller, VALID, CALL(store_and_clamp))
LINKED(callee_writes_memory_of_caller_oob, MAP_OOB, CALL_R2("r2 = r7;", store_and_clamp))
/* a store defines the memory */
CLAMP(store_and_test, "r3 = r2; *(u64 *)(r1 + 0) = r3;")
LINKED(callee_tests_what_it_stored, VALID, CALL(store_and_test))
/* the same address base, no overlap */
CLAMP(store_next_and_clamp, "*(u64 *)(r1 + 8) = r2;")
LINKED(callee_writes_next_field, VALID, CALL(store_next_and_clamp))
/* another address base can be another name of the memory */
CLAMP(store_alias_and_clamp, "*(u64 *)(r4 + 0) = r2;")
LINKED(callee_writes_through_alias, VALID, CALL(store_alias_and_clamp))
LINKED(callee_writes_through_alias_oob, MAP_OOB, CALL_R2("r2 = r7;", store_alias_and_clamp))
static __naked __noinline __used void clamp_through_r0(void)
{
	asm volatile (
	"r0 = r1; r1 = 0; r3 = *(u64 *)(r0 + 0);"
	"if r3 <= 63 goto +2; r3 = 0; *(u64 *)(r0 + 0) = r3; r0 = 0; exit;"
	::: __clobber_all);
}
LINKED(callee_has_the_address_in_r0, VALID, CALL(clamp_through_r0))

/*
 *	struct { char *buf; u64 len; } c = { buf, 0 };		bpf_loop(100, append, &c, 0);
 *	append: if (c->len > 63) return 1; bpf_get_prandom_u32(); c->buf[c->len]; c->len++;
 * The compiler loads c->len again after a call. c is on the stack of the caller, where len grows
 * until it is widened. The jump refines that slot: it still holds what the tested register was
 * loaded from.
 */
#define APPEND(name, before_the_jump)						\
static __naked __used void name(void)						\
{										\
	asm volatile (								\
	"r6 = r2; r1 = *(u64 *)(r6 + 8);" before_the_jump			\
	"if r1 > 63 goto l_%=;"							\
	"call %[bpf_get_prandom_u32];"						\
	"r2 = *(u64 *)(r6 + 8); r1 = *(u64 *)(r6 + 0); r1 += r2; r0 = *(u8 *)(r1 + 0);"	\
	"r2 += 1; *(u64 *)(r6 + 8) = r2; r0 = 0; exit;"				\
	"l_%=: r0 = 1; exit;"							\
	:: __imm(bpf_get_prandom_u32) : __clobber_all);				\
}
#define CALL_APPEND(name)							\
	"*(u64 *)(r10 - 16) = r6; r1 = 0; *(u64 *)(r10 - 8) = r1;"		\
	"r1 = 100; r2 = " #name " ll; r3 = r10; r3 += -16; r4 = 0; call %[bpf_loop]; r1 = r6;"

APPEND(append, "")
LINKED(callback_tests_slot_of_caller, VALID, CALL_APPEND(append))
/* The slot is written between the load and the jump: len is 0 1 3 7 15 31 63, the slot 126 */
APPEND(append_stale, "r2 = r1; r2 <<= 1; *(u64 *)(r6 + 8) = r2;")
LINKED(callback_tests_stale_copy_of_slot, MAP_OOB, CALL_APPEND(append_stale))

/*
 *	p = buf; i = 0; do { if (i > 62) break; i = *(u16 *)p; p = buf + i; } while (i);
 * r1 == r6 + r2 at the header in every iteration: it holds at loop entry, the backedge preserves it
 */
#define LOOP(add)								\
	"l_%=: if r2 > 62 goto out_%=; r2 = *(u16 *)(r1 + 0);" add		\
	"if r2 != 0 goto l_%=; r1 = r6;"

LINKED(base_plus_index_at_loop_header, VALID, "r1 = r6; r2 = 0;" LOOP("r1 = r6; r1 += r2;"))
LINKED(base_plus_index_at_loop_entry_only, MAP_OOB,
	"r1 = r6; r2 = 0;" LOOP("r1 = r6; r1 += r2; r2 >>= 1;"))
LINKED(base_plus_index_on_backedge_only, MAP_OOB,
	"r1 = r6; r1 += r7; r2 = r8; r2 &= 255;" LOOP("r1 = r6; r1 += r2;"))

LINKED(sign_extension_that_fits, VALID, "r2 = (s8)r8; if r8 > 63 goto out_%=; r1 = r6; r1 += r2;")

/* 'int n' in three registers. 'if w3 s> 63' refines only 32-bit ranges: those of the copies too. */
LINKED(copies_get_the_32_bit_range, VALID,
	"w2 = w8; r3 = r2; r4 = r2; if w3 s> 63 goto out_%=; if w4 s< 0 goto out_%=;"
	"r1 = r6; r1 += r2;")

/* The low 3 bits of r8 are 5: [-2, 1] is empty, the last jump is not taken. It refines r2 too. */
LINKED(copy_refined_by_jump_with_dead_branch, VALID,
	"r8 <<= 3; r8 += 5; r2 = r8; if r8 s> 63 goto out_%=; if r8 s< -2 goto out_%=;"
	"if r8 s<= 1 goto out_%=; r1 = r6; r1 += r2;")

/* A copy on each of two paths: r2 and r3 are phis with the same operands, up to a constant */
#define TWO_PATHS(a, b)								\
	"if r7 > 9 goto l_%=; r2 = r8; " a " goto m_%=; l_%=: r2 = r8; r2 >>= 1; " b	\
	"m_%=: if r2 > 62 goto out_%=; r1 = r6; r1 += r3;"

LINKED(congruent_phis, VALID, TWO_PATHS("r3 = r2; r3 += 1;", "r3 = r2; r3 += 1;"))
LINKED(phis_with_other_delta_on_one_path, MAP_OOB,
       TWO_PATHS("r3 = r2; r3 += 1;", "r3 = r2; r3 += 2;"))
/* One of three edges brings unrelated values */
LINKED(phis_not_linked_on_one_of_three_edges, __failure __msg("R1 unbounded memory access"),
	"r3 = r8; r3 >>= 2; r2 = 0; if r7 == 20 goto m_%=;"
	TWO_PATHS("r3 = r2; r3 += 1;", "r3 = r2; r3 += 1;"))
/* (zext32 x) on both paths: linked in 64 bits */
LINKED(congruent_phis_of_zext32, VALID,
	"if r7 > 9 goto l_%=; w2 = w8; r3 = r2; goto m_%=; l_%=: r2 = r8; r2 >>= 1; w2 = w2;"
	"r3 = r2; m_%=: r3 += 1; if r2 > 62 goto out_%=; r1 = r6; r1 += r3;")

/* The low 3 bits of r3 are 5. It is r8 + 5 once r8 fits in s8: no overlap with [-2, 1]. */
LINKED(empty_intersection, VALID __flag(BPF_F_TEST_REG_INVARIANTS),
	"r3 = (s8)r8; if r3 & 7 goto out_%=; r3 += 5; if r3 s> 100 goto out_%=;"
	"if r3 s< -100 goto out_%=; if r8 s< -7 goto out_%=; if r8 s> -4 goto out_%=;"
	"r3 += 3; r1 = r6;")

/* r2 is even. It is r8 once r8 fits in s8. r8 is odd after the last jump: var_off don't overlap. */
LINKED(var_off_dont_overlap, VALID,
	"r2 = (s8)r8; if r2 & 1 goto out_%=; if r2 s> 100 goto out_%=; if r2 s< -100 goto out_%=;"
	"if r8 > 5 goto out_%=; if r8 & 1 goto l_%=; goto out_%=;"
	"l_%=: r2 &= 1; r2 <<= 6; r1 = r6; r1 += r2;")

/* The low bytes of the spill to r10 - 16 come first or last */
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define FIRST_BYTES_ARE_LOW	VALID
#else
#define FIRST_BYTES_ARE_LOW	__failure __msg("R1 unbounded memory access")
#endif

/* r2 is the low 32 bits of the slot. The 32-bit spill is in its first half-slot. */
LINKED(spill_32_bits_fill_64_take_low_half, FIRST_BYTES_ARE_LOW,
	"*(u64 *)(r10 - 16) = r7; *(u32 *)(r10 - 16) = r8; r2 = *(u64 *)(r10 - 16); w2 = w2;"
	"w3 = w8; if r2 > 63 goto out_%=; r1 = r6; r1 += r3;")
/* The slot is a phi: two paths spill distinct values to its first half-slot */
LINKED(spill_32_bits_on_two_paths_fill_64_take_low_half, FIRST_BYTES_ARE_LOW,
	"*(u64 *)(r10 - 16) = r7; *(u32 *)(r10 - 16) = r8; if r7 > 9 goto l_%=;"
	"r3 = r8; r3 >>= 1; *(u32 *)(r10 - 16) = r3;"
	"l_%=: r2 = *(u64 *)(r10 - 16); w2 = w2; if r2 > 63 goto out_%=;"
	"r3 = *(u32 *)(r10 - 16); r1 = r6; r1 += r3;")
/* The half-slot at r10 - 12 is dead: at the second jump the state has a 32-bit spill */
LINKED(spill_64_bits_fill_32, FIRST_BYTES_ARE_LOW,
	"*(u64 *)(r10 - 16) = r8; if r8 s> 63 goto out_%=; if r8 s< 0 goto out_%=;"
	"r2 = *(u32 *)(r10 - 16); r1 = r6; r1 += r2;")

/* r0 is r10 - 24 when the first 8 bytes of the packet are not in one piece */
LINKED_SEC("tc", slot_written_through_a_slice, UNBOUND,
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"
	"r1 = r10; r1 += -16; r2 = 0; r3 = r10; r3 += -24; r4 = 8;"
	"call %[bpf_dynptr_slice_rdwr]; if r0 == 0 goto out_%=;"
	"r3 = *(u64 *)(r10 - 24); *(u64 *)(r0 + 0) = r8; r2 = *(u64 *)(r10 - 24);"
	"if r3 > 63 goto out_%=; r1 = r6; r1 += r2;")
/* One fill reads one value: r2 is a copy of r3, whatever is stored through the slice */
LINKED_SEC("tc", copy_of_a_fill_from_a_slice_buffer, VALID,
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"
	"r1 = r10; r1 += -16; r2 = 0; r3 = r10; r3 += -24; r4 = 8;"
	"call %[bpf_dynptr_slice_rdwr]; if r0 == 0 goto out_%=;"
	"r3 = *(u64 *)(r10 - 24); r2 = r3; *(u64 *)(r0 + 0) = r8;"
	"if r3 > 63 goto out_%=; r1 = r6; r1 += r2;")

/* The buffer is r10 - 32 or r10 - 48, a range in the state. The call does not write to r10 - 40. */
LINKED_SEC("tc", slice_buffer_at_two_offsets, VALID,
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"
	"*(u64 *)(r10 - 32) = r7; *(u64 *)(r10 - 40) = r7; *(u64 *)(r10 - 48) = r7;"
	"r8 = r10; r8 += -48; r9 = r10; r9 += -32; r7 = 0;"
	"l_%=: call %[bpf_get_prandom_u32]; if r0 == 0 goto s_%=; r9 = r8;"
	"s_%=: r7 += 1; if r7 < 64 goto l_%=;"
	"r1 = r10; r1 += -16; r2 = 0; r3 = r9; r4 = 8; call %[bpf_dynptr_slice_rdwr];"
	"r1 = *(u64 *)(r10 - 40); r1 = r6;")
/* No insn stores through a slice of 0 bytes, and the call does not write to the buffer */
LINKED_SEC("tc", slice_of_0_bytes_at_variable_offset, VALID,
	"r1 = r9; r2 = 0; r3 = r10; r3 += -16; call %[bpf_dynptr_from_skb];"
	"*(u64 *)(r10 - 24) = r7; *(u64 *)(r10 - 32) = r7; r7 &= 8;"
	"r1 = r10; r1 += -16; r2 = 0; r3 = r10; r3 += -32; r3 += r7; r4 = 0;"
	"call %[bpf_dynptr_slice_rdwr]; r1 = r6;")

/* BTF of the kfuncs that only asm calls */
void __kfunc_btf_root(void)
{
	bpf_dynptr_from_skb(0, 0, 0);
	bpf_dynptr_slice_rdwr(0, 0, 0, 0);
}

/* Linked at the header in every iteration: r2 is r3 + 2 at loop entry, both have the step 1 */
#define LOOP_HEADER(enter, step)						\
	enter "l_%=: if r3 > 61 goto out_%=; r1 = r6; r1 += r2; r0 = *(u8 *)(r1 + 0);" step	\
	"if r0 != 0 goto l_%=;"

LINKED(linked_at_loop_header, VALID,
	LOOP_HEADER("r3 = r8; r2 = r8; r2 += 1; r2 += 1;", "r2 += 1; r3 += 1;"))
LINKED(linked_at_loop_entry_only, __failure,
	LOOP_HEADER("r3 = r8; r2 = r8; r2 += 1; r2 += 1;", "r2 += 2; r3 += 1;"))

/*
 * An irreducible loop: 'l' is the header, 'm' is a secondary entry. A link that is made in the loop
 * holds in the next basic blocks too. Not after 'm' if it is made before 'm': every edge of the
 * loop to 'm' has it, the edge that enters the loop there does not. That edge can come from
 * a natural loop 'o' around the irreducible one.
 * In the last two tests 'o' is the header. The natural loop in it has an env at loop entry. Its
 * header can be the secondary entry.
 */
LINKED(irreducible_loop, VALID,
	"if r7 > 5 goto m_%=; l_%=: r7 += 1;"
	"m_%=: r2 = r8; r2 += 1; r2 += 1; if r8 > 61 goto out_%=; r1 = r6; r1 += r2;"
	"r0 = *(u8 *)(r1 + 0); if r7 < 10 goto l_%=;")
LINKED(irreducible_loop_fallthrough_pred, OUTSIDE,
	"r2 = r7; if r7 > 5 goto m_%=; l_%=: r7 += 1; r2 = r8;"
	"m_%=: if r8 > 63 goto out_%=; r1 = r6; r1 += r2;"
	"r0 = *(u8 *)(r1 + 0); if r7 < 10 goto l_%=;")
LINKED(irreducible_loop_next_bb, VALID,
	"if r7 > 5 goto m_%=; l_%=: r7 += 1;"
	"m_%=: r2 = r8; r2 += 1; r2 += 1; if r7 == 3 goto n_%=; r3 = 0;"
	"n_%=: if r8 > 61 goto out_%=; r1 = r6; r1 += r2;"
	"r0 = *(u8 *)(r1 + 0); if r7 < 10 goto l_%=;")
LINKED(irreducible_loop_secondary_entry, OUTSIDE,
	"r9 = 0; o_%=: r9 += 1; call %[bpf_ktime_get_ns]; r8 = r0; r2 = r7; if r7 > 5 goto m_%=;"
	"l_%=: r7 += 1; r2 = r8; r2 += 1; r2 += 1; if r7 == 3 goto m_%=; r3 = 0;"
	"m_%=: if r8 > 61 goto out_%=; r1 = r6; r1 += r2;"
	"r0 = *(u8 *)(r1 + 0); if r7 < 10 goto l_%=; if r9 < 3 goto o_%=;")
LINKED(natural_loop_in_irreducible_loop, VALID,
	"if r7 > 5 goto m_%=; o_%=: r7 += 1; m_%=:"
	LOOP_HEADER("r3 = r8; r2 = r8; r2 += 1; r2 += 1;", "r2 += 1; r3 += 1;")
	"if r7 < 10 goto o_%=;")
LINKED(natural_loop_is_secondary_entry, MAP_OOB,
	"r3 = r8; r2 = r7; if r7 > 5 goto l_%=; o_%=: r7 += 1;"
	LOOP_HEADER("r3 = r8; r2 = r8; r2 += 1; r2 += 1;", "r2 += 1; r3 += 1;")
	"if r7 < 10 goto o_%=;")

/*
 * r7 = ctx->data;
 * r8 = r7
 * for (r6 = 0; r6 < 10 && random() != 42; r7++, r6++);
 * if (r7 >= ctx->data_end)
 *   return;
 * *(r8 + 4);  // At this point the loop executed unknown number of times.
 *	       // Hence, r7 range gives no information about r8.
 */
SEC("tc")
__failure
__msg("R8 min value is outside of the allowed memory range")
__naked void break_pkt_pointers_id(void)
{
	asm volatile ("					\
	r7 = *(u32*)(r1 + %[__sk_buff_data]);		\
	r8 = r7;					\
	r9 = *(u32*)(r1 + %[__sk_buff_data_end]);	\
	r6 = 0;						\
1:	call %[bpf_get_prandom_u32];			\
	if r0 == 42 goto 3f;				\
	r6 += 1;					\
	r7 += 1;					\
	if r6 < 10 goto 1b;				\
3:	if r7 >= r9 goto 2f;				\
	r0 = *(u8*)(r8 + 4);				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm_const(__sk_buff_data, offsetof(struct __sk_buff, data)),
	  __imm_const(__sk_buff_data_end, offsetof(struct __sk_buff, data_end)),
	  __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * A loop induction variable is the base address of a store to the stack.
 * It is widened. The store has a varying offset. No check depends on what it writes.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R2", 0, 24))
__naked void widen_stack_spill(void)
{
	asm volatile ("					\
	r0 = 0;						\
	r2 = 0;						\
1:	r3 = r10;					\
	r3 += -64;					\
	r3 += r2;					\
	*(u64 *)(r3 + 0) = r0;				\
	r0 += 1;					\
	r2 += 8;					\
	if r0 < 4 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}
/*
 * The same across a loop nest: the outer induction variable r2 addresses a
 * stack store performed inside the inner loop.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("2", "R2", 0, 24))
__msg(RANGE("3", "R1", 0, 1))
__naked void widen_stack_spill_nested(void)
{
	asm volatile ("					\
	r0 = 0;						\
	r2 = 0;						\
1:	r1 = 0;						\
2:	r3 = r10;					\
	r3 += -64;					\
	r3 += r2;					\
	*(u64 *)(r3 + 0) = r1;				\
	r1 += 1;					\
	if r1 < 2 goto 2b;				\
	r0 += 1;					\
	r2 += 8;					\
	if r0 < 4 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * The inner loop restores r6 on its backedge but exits with r6 = -1000 on break.
 * Outer loop must account for the exit value instead of deriving r6 = r6_entry + n.
 * On the first outer backedge r6 is -999, so the next map access is invalid.
 *
 *   u8 *r7 = map_value;
 *   s64 r6 = 0;
 *   do {
 *   1:       r9 = 0;
 *           r0 = r7[r6];
 *           while (true) {
 *   2:              r8 = r6;
 *                   r6 = -1000;
 *                   if (++r9 > 5)
 *                           break;
 *                   r6 = r8;
 *   3:      }
 *           r6++;
 *   } while (r6 < 3);
 */
SEC("xdp")
__failure
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("R6=-999")
__msg("R1 min value is negative")
__naked void nested_loop_exit_clobbers_reg(void)
{
	asm volatile (
	"*(u64 *)(r10 - 8) = 0;"
	"r2 = r10;"
	"r2 += -8;"
	"r1 = %[map] ll;"
	"call %[bpf_map_lookup_elem];"
	"if r0 == 0 goto 4f;"
	"r7 = r0;"
	"r6 = 0;"
"1:"
	"r9 = 0;"
	"r1 = r7;"
	"r1 += r6;"
	"r0 = *(u8 *)(r1 + 0);"
"2:"
	"r8 = r6;"
	"r6 = -1000;"
	"r9 += 1;"
	"if r9 > 5 goto 3f;"
	"r6 = r8;"
	"goto 2b;"
"3:"
	"r6 += 1;"
	"if r6 s< 3 goto 1b;"
"4:"
	"r0 = 0;"
	"exit;"
	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(map)
	: __clobber_all);
}

/*
 * The inner loop exits both nested loops with r6 unchanged, or exits only itself with r6 = -1000.
 * The middle loop repairs the latter exit with a stack fill. It therefore preserves r6,
 * so the outermost loop must retain r6_entry + n.
 *
 *   r6 = 0;
 *   do {
 *           r7 = 0;
 *           do {
 *                   spill = r6;
 *                   r9 = 0;
 *                   do {
 *                           r8 = r6;
 *                           if (random() & 1)
 *                                   goto next;
 *                           r6 = -1000;
 *                           if (++r9 >= 2)
 *                                   break;
 *                           r6 = r8;
 *                   } while (true);
 *                   r6 = spill;
 *           } while (++r7 < 2);
 *   next:
 *           r6++;
 *   } while (r6 < 3);
 */
SEC("xdp")
__success __retval(3)
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 1 has trip count 3{{$}}")
__naked void nested_loop_exit_preserves_reg(void)
{
	asm volatile (
	"r6 = 0;"
"1:"
	"r7 = 0;"
"2:"
	"*(u64 *)(r10 - 8) = r6;"
	"r9 = 0;"
"3:"
	"r8 = r6;"
	"call %[bpf_get_prandom_u32];"
	"if r0 & 1 goto 5f;"
	"r6 = -1000;"
	"r9 += 1;"
	"if r9 >= 2 goto 4f;"
	"r6 = r8;"
	"goto 3b;"
"4:"
	"r6 = *(u64 *)(r10 - 8);"
	"r7 += 1;"
	"if r7 < 2 goto 2b;"
"5:"
	"r6 += 1;"
	"if r6 < 3 goto 1b;"
	"r0 = r6;"
	"exit;"
	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * As widen_stack_spill, with a 1-byte store. It lands as STACK_MISC.
 * The induction variable that addresses it (r2) is widened.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("{{[0-9]+}}", "R2", 0, 24))
__naked void widen_byte_stack_store(void)
{
	asm volatile ("					\
	r0 = 0;						\
	r2 = 0;						\
1:	r3 = r10;					\
	r3 += -64;					\
	r3 += r2;					\
	*(u8 *)(r3 + 0) = r0;				\
	r0 += 1;					\
	r2 += 8;					\
	if r0 < 4 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * A fill (BPF_LDX) at a varying stack offset loses precision just like a spill.
 * No check depends on what the fill reads, so the load base (r2) is widened.
 * The slots are initialized up front so the fill itself is a valid read.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("6", "R2", 0, 24))
__naked void widen_stack_fill(void)
{
	asm volatile ("					\
	r0 = 0;						\
	*(u64 *)(r10 - 64) = r0;			\
	*(u64 *)(r10 - 56) = r0;			\
	*(u64 *)(r10 - 48) = r0;			\
	*(u64 *)(r10 - 40) = r0;			\
	r2 = 0;						\
1:	r3 = r10;					\
	r3 += -64;					\
	r3 += r2;					\
	r4 = *(u64 *)(r3 + 0);				\
	r0 += 1;					\
	r2 += 8;					\
	if r0 < 4 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * struct xdp_md *slots[2] = { ctx, ctx };
 *
 * r7 = 0;
 * for (r8 = 0; r8 < 2; r8++) {
 *         value = slots[r7]->data;
 *         if (i == 0)
 *                 r7 = 1;
 * }
 *
 * r7 is r7 or 8, and it is used to
 * address the stack memory. Pass 0 widens it and doesn't know
 * the type of the slots[r7] expression. The next passes keep it apart.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("pass 1")
__naked void no_widen_stack_fill_any(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 16) = r1;			\
	*(u64 *)(r10 - 8) = r1;				\
	r7 = 0;						\
	r8 = 0;						\
1:	r2 = r10;					\
	r2 += -16;					\
	r2 += r7;					\
	r3 = *(u64 *)(r2 + 0);	/* slots[r7] */		\
	r0 = *(u32 *)(r3 + 0);	/* slots[r7]->data */	\
	if r8 != 0 goto 2f;				\
	r7 = 8;			/* conditionally update r7 */ \
2:	r8 += 1;					\
	if r8 < 2 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * A dynptr/iter/irq/res_spin_lock call initializes a stack object through a
 * pointer argument, which acts like a spill base: the induction variable
 * computing that argument's varying stack offset must not be widened, otherwise
 * the slot can't be resolved. Here each iteration constructs an xdp dynptr at
 * &dptrs[i].
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
ONCE
#ifndef __clang__
__skip("GCC emits a stack-pointer loop condition the verifier cannot resolve")
#endif
int no_widen_dynptr_kfunc_arg(struct xdp_md *ctx)
{
	struct bpf_dynptr dptrs[4];
	int i;

#ifdef __clang__
#pragma clang loop unroll(disable)
#else
#pragma GCC unroll 0
#endif
	for (i = 0; i < 4; i++)
		bpf_dynptr_from_xdp(ctx, 0, &dptrs[i]);

	return 0;
}

SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("{{[0-9]+}}", "R6", -16, -13))
__msg("has trip count 4{{$}}")
__naked void ptr_stack(void)
{
	asm volatile ("					\
	r6 = r10;					\
	r6 += -16;					\
	r7 = r6;					\
	r7 += 4;					\
1:	r6 += 1;					\
	if r6 < r7 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

__naked __noinline __used static int ptr_stack_callee(void)
{
	asm volatile ("					\
	r6 = r10;					\
	r6 += -16;					\
	r7 = r1;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 4f;	/* bound main pass iteration, it gives no count */	\
	if r6 < r7 goto 1b;	/* r6 and r7 are from different frames, can't be widened */	\
4:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/* The end pointer belongs to the caller's frame. */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_stack_other_frame(void)
{
	asm volatile ("					\
	r1 = r10;					\
	r1 += -12;					\
	call ptr_stack_callee;				\
	exit;						\
"	::: __clobber_all);
}

/*
 * r6 is fp-63 + r0. The jump compares addresses. fp-1 is below fp+0: they have the order of signed
 * offsets, as long as base + offset does not wrap around. Nothing limits the offset of a pointer
 * that is compared only: fp-63 + 0..2^62 can be a small address.
 */
#define PTR_RANGE_TEST(name, offset, first, step, op, bound, expect)		\
SEC("socket")									\
__success __log_level(2)							\
expect										\
__naked void name(void)								\
{										\
	asm volatile (								\
	"call %[bpf_get_prandom_u32];"						\
	offset									\
	"r6 = r10;"								\
	"r6 += -63;"								\
	"r6 += r0;"								\
	"r7 = r10;"								\
	"r9 = 0;"								\
"1:"	LIMIT_ITERATIONS							\
	first " += " #step ";"							\
	"if " first " " op " " bound " goto 1b;"				\
"2:	r0 = 0;"								\
	"exit;"									\
	:: __imm(bpf_get_prandom_u32) : __clobber_all);				\
}

PTR_RANGE_TEST(ptr_first_is_below_or_at_fp, "r0 &= 63;", "r6", 1, "<=", "r7",
	       __msg("loop at {{[0-9]+}} has trip count 64{{$}}"))
PTR_RANGE_TEST(ptr_first_offset_is_wide, "r0 >>= 2;", "r6", 1, "<", "r7",
	       NO_COUNT)
PTR_RANGE_TEST(ptr_bound_offset_is_wide, "r0 >>= 2;", "r7", -1, ">", "r6",
	       NO_COUNT)
/* Constants: the offset goes from -55 to 1, across 0 */
PTR_RANGE_TEST(ptr_const_crosses_fp, "r0 = 0;", "r6", 8, "<", "r7",
	       __msg("loop at {{[0-9]+}} has trip count 8{{$}}"))
/* 'for (p = buf; p != end; p += 21)': fp-63 and fp-42 get to fp */
PTR_RANGE_TEST(ptr_ne_mul21, "r0 &= 1; r0 *= 21;", "r6", 21, "!=", "r7",
	       __msg("loop at {{[0-9]+}} has trip count 3{{$}}"))

SEC("xdp")
__success
__log_level(2)
NO_COUNT
__naked void ptr_map_value_jmp32(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r7 = r6;					\
	r7 += 4;					\
	r9 = 0;						\
1:"	LIMIT_ITERATIONS				\
"	r6 += 1;					\
	if w6 < w7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 11 has no trip count")
__naked void ptr_map_value_alu32_latch(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r7 = r6;					\
	r7 += 4;					\
	r9 = 0;						\
1:"	LIMIT_ITERATIONS				\
"	w6 += 1;					\
	if r6 < r7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
NO_COUNT
__naked void ptr_map_value_alu32_latch2(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r7 = r6;					\
	r7 += 4;					\
	r9 = 0;						\
1:"	LIMIT_ITERATIONS				\
"	r6 += 1;					\
	w8 = w6;					\
	if r8 < r7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__msg("loop at 8 has trip count 4{{$}}")
__naked void ptr_map_value_alu32_non_latch(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r1 = 0;						\
1:	r1 += 1;					\
	w0 = w0;					\
	w0 += 1;					\
	if r1 < 4 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

/* Metadata and packet data have different origins. */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_packet_meta_other_origin(void)
{
	asm volatile ("					\
	r6 = *(u32 *)(r1 + %[data_meta]);		\
	r7 = *(u32 *)(r1 + %[data]);			\
	r7 += 4;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 4f;				\
	if r6 < r7 goto 1b;				\
4:	r0 = 0;						\
	exit;						\
"	:
	: __imm_const(data, offsetof(struct xdp_md, data)),
	  __imm_const(data_meta, offsetof(struct xdp_md, data_meta))
	: __clobber_all);
}

/* Two lookups in a 1-element array count as the same memory origin. */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("{{[0-9]+}}", "R6", 0, 3))
__msg("has trip count 4{{$}}")
__naked void ptr_map_value_two_lookups(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[small_map] ll;				\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[small_map] ll;				\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r7 = r0;					\
	r7 += 4;					\
1:	r6 += 1;					\
	if r6 < r7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(small_map)
	: __clobber_all);
}

/*
 * For inner array maps with BPF_F_INNER_MAP flag the actual array size
 * might differ from metadata in map declaration. Hence, r6 and r7 below
 * cannot be directly compared / iterations count can't be inferred.
 *
 *   r8 = bpf_map_lookup_elem(outer_map, ...); // inner map
 *   r6 = bpf_map_lookup_elem(r8, ...);
 *   r7 = bpf_map_lookup_elem(r8, ...);
 *   r7 += 4;
 *   do { r6++; ... } while (r6 < r7);
 */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_map_value_two_lookups_inner_map(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[outer_map] ll;				\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r8 = r0;					\
	r2 = r10;					\
	r2 += -8;					\
	r1 = r8;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r1 = r8;					\
	r2 = r10;					\
	r2 += -8;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r7 = r0;					\
	r7 += 4;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 2f;	/* main pass iteration guard */ \
	if r6 < r7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(outer_map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("{{[0-9]+}}", "R6", 0, 3))
__msg("has trip count 4{{$}}")
__naked void ptr_map_value(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r7 = r6;					\
	r7 += 4;					\
1:	r6 += 1;					\
	if r6 < r7 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

/* Equal offsets into different maps do not establish a common origin. */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_map_value_other_map(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r6 = r0;					\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[other_map] ll;				\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r7 = r0;					\
	r7 += 4;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 4f;				\
	if r6 < r7 goto 1b;				\
4:							\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map), __imm_addr(other_map)
	: __clobber_all);
}

SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("{{[0-9]+}}", "R6", 0, 3))
__msg("has trip count 4{{$}}")
__naked void ptr_mem(void)
{
	asm volatile ("					\
	r1 = %[ringbuf] ll;				\
	r2 = 8;						\
	r3 = 0;						\
	call %[bpf_ringbuf_reserve];			\
	if r0 == 0 goto 2f;				\
	r8 = r0;					\
	r6 = r0;					\
	r7 = r6;					\
	r7 += 4;					\
1:	r6 += 1;					\
	if r6 < r7 goto 1b;				\
	r1 = r8;					\
	r2 = 0;						\
	call %[bpf_ringbuf_discard];			\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_ringbuf_reserve), __imm(bpf_ringbuf_discard), __imm_addr(ringbuf)
	: __clobber_all);
}

/* Separate reservations have different pointer IDs. */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_mem_other_reservation(void)
{
	asm volatile ("					\
	r1 = %[ringbuf] ll;				\
	r2 = 8;						\
	r3 = 0;						\
	call %[bpf_ringbuf_reserve];			\
	if r0 == 0 goto 3f;				\
	r8 = r0;					\
	r6 = r0;					\
	r1 = %[ringbuf] ll;				\
	r2 = 8;						\
	r3 = 0;						\
	call %[bpf_ringbuf_reserve];			\
	if r0 == 0 goto 2f;				\
	r9 = r0;					\
	r7 = r0;					\
	r7 += 4;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 4f;				\
	if r6 < r7 goto 1b;				\
4:	r1 = r9;					\
	r2 = 0;						\
	call %[bpf_ringbuf_discard];			\
2:	r1 = r8;					\
	r2 = 0;						\
	call %[bpf_ringbuf_discard];			\
3:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_ringbuf_reserve), __imm(bpf_ringbuf_discard), __imm_addr(ringbuf)
	: __clobber_all);
}

/* An access to a buffer at a variable offset is rejected: the pointer must not be widened. */
SEC("iter/bpf_map_elem")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
ONCE
__naked void ptr_buf(void)
{
	asm volatile ("					\
	r6 = *(u64 *)(r1 + %[value]);			\
	if r6 == 0 goto 2f;				\
	r7 = 0;						\
1:	r0 = *(u32 *)(r6 + 0);				\
	r6 += 8;					\
	r7 += 1;					\
	if r7 < 4 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm_const(value, offsetof(struct bpf_iter__bpf_map_elem, value))
	: __clobber_all);
}

/* Separate context loads receive different pointer IDs. */
SEC("iter/bpf_map_elem")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_buf_other_load(void)
{
	asm volatile ("					\
	r6 = *(u64 *)(r1 + %[value]);			\
	if r6 == 0 goto 2f;				\
	r7 = *(u64 *)(r1 + %[value]);			\
	if r7 == 0 goto 2f;				\
	r7 += 4;					\
	r0 = 0;						\
1:	r6 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto 4f;				\
	if r6 < r7 goto 1b;				\
4:							\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm_const(value, offsetof(struct bpf_iter__bpf_map_elem, value))
	: __clobber_all);
}

/* A pointer-versus-scalar latch must not establish an iteration count. */
SEC("xdp")
__success
__log_level(2)
NO_COUNT
__flag(BPF_F_TEST_STATE_FREQ)
__naked void ptr_vs_scalar_no_widen(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto out_%=;				\
	r1 = r0;					\
	r0 = 0;						\
loop_%=:						\
	r1 += 1;					\
	r0 += 1;					\
	if r0 & 8 goto out_%=;				\
	if r1 < 4 goto loop_%=;				\
out_%=:							\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(map)
	: __clobber_all);
}

/* A nullable pointer must not be widened before its null check. */
SEC("xdp")
__success
__log_level(2)
__msg("loop at 9 has trip count 3{{$}}")
__flag(BPF_F_TEST_STATE_FREQ)
__naked void no_widen_maybe_null(void)
{
	asm volatile ("					\
	r1 = 0;						\
	*(u64 *)(r10 - 8) = r1;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	r1 = r0;					\
	r6 = 0;						\
loop_%=:						\
	if r1 == 0 goto exit_%=;			\
	r1 += 8;					\
	r6 += 1;					\
	if r6 < 3 goto loop_%=;				\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem),
	  __imm_addr(map)
	: __clobber_all);
}

/*
 * A terminating inner loop does not prove termination of the outer loop.
 *
 *    u64 r7 = 0;
 *    while (bpf_get_prandom_u32() != 42) {
 *        r7 = (r7 + 1) & 0xf;
 *        u64 r8 = 0;
 *        do {
 *            r8++;
 *        } while (r8 < 3);
 *    }
 *    return 0;
 *
 * The outer loop gets may_goto in front of the jump that leaves it, the inner loop doesn't.
 * At run time it's may_goto that ends the prog.
 */
SEC("xdp")
__success __retval(0)
__xlated("call unknown")
__xlated("...")
__xlated("if r0 == 0x2a goto pc+4")
__xlated("r8 = 0")
__xlated("r8 += 1")
__xlated("if r8 < 0x3 goto pc-2")
__xlated("goto pc-{{[0-9]+}}")
__xlated("r0 = 0")
__xlated("...")
__xlated("exit")
__xlated("r0 = 0")
__xlated("...")
__xlated("exit")
__naked void nested_terminating_prune(void)
{
	asm volatile ("					\
	r7 = 0;						\
outer_%=:						\
	r7 += 1;					\
	r7 &= 0xf;					\
	call %[bpf_get_prandom_u32];			\
	if r0 == 42 goto out_%=;			\
	r8 = 0;						\
inner_%=:						\
	r8 += 1;					\
	if r8 < 3 goto inner_%=;			\
	goto outer_%=;					\
out_%=:							\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * Returning directly from the inner loop to the outer header changes the
 * active stack from [1, 4] to [1].
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg("loop at 1{{$}}")
__msg("loop at 4, nested in 1")
__msg("entering loop 1")
__msg("entering loop 4")
__msg("exiting loop 4")
__not_msg("entering loop 1")
__msg("from 4 to 1: pruned")
__naked void nested_loop_backedge_to_outer_header(void)
{
	asm volatile ("					\
	r6 = 0;						\
outer_%=:						\
	if r6 == 3 goto exit_%=;			\
	r6 += 1;					\
	r7 = 0;						\
inner_%=:						\
	if r7 == 2 goto outer_%=;			\
	r7 += 1;					\
	goto inner_%=;					\
exit_%=:						\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/* Induction variable as the src operand of the latch compare. */
SEC("socket")
__success
__log_level(2)
__msg(RANGE("2", "R1", 0, 9))
__msg("loop at 2 has trip count 10{{$}}")
__flag(BPF_F_TEST_STATE_FREQ)
__naked void post_cond_ivar_src(void)
{
	asm volatile ("					\
	r1 = 0;						\
	r2 = 10;					\
1:	r1 += 1;					\
	if r2 != r1 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/* Early exit dominates the latch and gives a tighter bound. */
SEC("socket")
__success
__log_level(2)
__msg("  backedge from 4, latch at 4")
__msg(RANGE("2", "R1", 0, 14))
__msg("loop at 2 has trip count 15{{$}}")
__flag(BPF_F_TEST_STATE_FREQ)
__naked void dominating_exit_bounds_count(void)
{
	asm volatile ("					\
	r1 = 0;						\
	r2 = 14;					\
1:	if r2 == r1 goto 2f;				\
	r1 += 1;					\
	if r1 != 63 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	::: __clobber_all);
}

/*
 * The counter is copied to a callee-saved register for the call and the copy is compared.
 */
SEC("xdp")
__success
__log_level(2)
__flag(BPF_F_TEST_STATE_FREQ)
__msg(RANGE("1", "R1", 0, 198))
__msg("loop at 1 has trip count 100{{$}}")
__naked void post_cond_jlt32_copy(void)
{
	asm volatile ("					\
	w1 = 0;						\
1:	w7 = w1;					\
	call %[bpf_get_prandom_u32];			\
	w1 = w7;					\
	w1 += 2;					\
	if w7 < 198 goto 1b;				\
	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_get_prandom_u32)
	: __clobber_all);
}

/*
 * The loop loads r6 again in every iteration, and is too long for a walk. r6 is 0 at the entry and
 * a byte in all iterations but the first one: the first iteration is verified on its own, the state
 * that comes back to the head stands for the rest.
 */
SEC("socket")
__success __retval(0)
__log_level(2)
__msg(RANGE("{{[0-9]+}}", "R8", 0, 0x1869f))
__msg("has trip count 100000{{$}}")
__naked void index_loaded_in_previous_iteration(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 2f;				\
	r7 = r0;					\
	r6 = 0;						\
	r8 = 0;						\
1:	r1 = r7;					\
	r1 += r6;					\
	r0 = *(u8 *)(r1 + 0);				\
	r6 = *(u8 *)(r7 + 0);				\
	r8 += 1;					\
	if r8 < 100000 goto 1b;				\
2:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

/*
 * What the first iteration makes of r6 is a guess about the rest. A byte in the first
 * iteration, 16 bits in the others: the state that comes back to the head next is not within it.
 */
SEC("socket")
__failure __msg("R1 max value is outside of the allowed memory range")
__naked void first_iteration_loads_less(void)
{
	asm volatile ("					\
	*(u64 *)(r10 - 8) = 0;				\
	r2 = r10;					\
	r2 += -8;					\
	r1 = %[map] ll;					\
	call %[bpf_map_lookup_elem];			\
	if r0 == 0 goto 4f;				\
	r7 = r0;					\
	r6 = 0;						\
	r8 = 0;						\
1:	r1 = r7;					\
	r1 += r6;					\
	r0 = *(u8 *)(r1 + 0);				\
	if r8 != 0 goto 2f;				\
	r6 = *(u8 *)(r7 + 0);				\
	goto 3f;					\
2:	r6 = *(u16 *)(r7 + 0);				\
3:	r8 += 1;					\
	if r8 < 100000 goto 1b;				\
4:	r0 = 0;						\
	exit;						\
"	:
	: __imm(bpf_map_lookup_elem), __imm_addr(map)
	: __clobber_all);
}

/*
 * Every iteration takes a reference, only the last one is released. The state that comes back
 * to the head of the loop has a reference that nothing holds.
 */
SEC("socket")
__failure __msg("Unreleased reference")
__naked void loop_takes_reference_every_time(void)
{
	asm volatile (
	"r6 = 0;"
"1:"
	"r1 = %[ringbuf] ll;"
	"r2 = 8;"
	"r3 = 0;"
	"call %[bpf_ringbuf_reserve];"
	"if r0 == 0 goto 2f;"
	"r8 = r0;"
	"r6 += 1;"
	"if r6 < 10 goto 1b;"
	"r1 = r8;"
	"r2 = 0;"
	"call %[bpf_ringbuf_discard];"
"2:"
	"r0 = 0;"
	"exit;"
	:
	: __imm(bpf_ringbuf_reserve), __imm(bpf_ringbuf_discard), __imm_addr(ringbuf)
	: __clobber_all);
}

/*
 * The first iteration that has something to say takes a reference, the rest use it. The state
 * that comes back to the head has a reference more than the state that entered, once.
 */
__u64 nr_vals, vals[64];

SEC("socket")
__success __retval(0)
int loop_takes_reference_once(void *ctx)
{
	__u64 *sum = NULL;
	int i;

	bpf_for(i, 0, nr_vals) {
		if (i >= 64 || !vals[i])
			continue;
		if (!sum) {
			sum = bpf_ringbuf_reserve(&ringbuf, sizeof(*sum), 0);
			if (!sum)
				break;
			*sum = 0;
		}
		*sum += vals[i];
	}
	if (sum)
		bpf_ringbuf_submit(sum, 0);
	return 0;
}

/*
 * r6 is a pointer to ringbuf memory with a step of 1. bpf_ringbuf_discard() in the first iteration
 * makes a number of it. The offsets 0..1 of the pointer are not the range of this number: it's an
 * address. The flag in the 32-bit spill is not widened, so the second iteration is verified
 * on its own.
 */
SEC("socket")
__failure __msg("math between map_value pointer and register with unbounded min value")
__naked void clamp_released_pointer(void)
{
	asm volatile (
	"r1 = 0;"
	"*(u32 *)(r10 - 12) = r1;"
	"r2 = r10;"
	"r2 += -12;"
	"r1 = %[small_map] ll;"
	"call %[bpf_map_lookup_elem];"
	"if r0 == 0 goto 9f;"
	"r8 = r0;"
	"r1 = %[ringbuf] ll;"
	"r2 = 16;"
	"r3 = 0;"
	"call %[bpf_ringbuf_reserve];"
	"if r0 == 0 goto 9f;"
	"r6 = r0;"
	"r7 = r0;"
	"r9 = 0;"
	"w1 = 0;"
	"*(u32 *)(r10 - 8) = r1;"
"1:"
	"w4 = *(u32 *)(r10 - 8);"
	"if w4 == 0 goto 2f;"
	"r1 = r8;"
	"r1 += r6;"
	"r0 = *(u8 *)(r1 + 0);"
	"goto 3f;"
"2:"
	"r1 = r7;"
	"r2 = 0;"
	"call %[bpf_ringbuf_discard];"
"3:"
	"w4 = 1;"
	"*(u32 *)(r10 - 8) = r4;"
	"r6 += 1;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:
	: __imm(bpf_map_lookup_elem), __imm(bpf_ringbuf_reserve), __imm(bpf_ringbuf_discard),
	  __imm_addr(small_map), __imm_addr(ringbuf)
	: __clobber_all);
}

/* The same with a packet pointer and bpf_skb_pull_data() */
SEC("tc")
__failure __msg("math between map_value pointer and register with unbounded min value")
__naked void clamp_invalidated_pkt_pointer(void)
{
	asm volatile (
	"r7 = r1;"
	"r1 = 0;"
	"*(u32 *)(r10 - 12) = r1;"
	"r2 = r10;"
	"r2 += -12;"
	"r1 = %[small_map] ll;"
	"call %[bpf_map_lookup_elem];"
	"if r0 == 0 goto 9f;"
	"r8 = r0;"
	"r6 = *(u32 *)(r7 + %[data]);"
	"r9 = 0;"
	"w1 = 0;"
	"*(u32 *)(r10 - 8) = r1;"
"1:"
	"w4 = *(u32 *)(r10 - 8);"
	"if w4 == 0 goto 2f;"
	"r1 = r8;"
	"r1 += r6;"
	"r0 = *(u8 *)(r1 + 0);"
	"goto 3f;"
"2:"
	"r1 = r7;"
	"r2 = 0;"
	"call %[bpf_skb_pull_data];"
"3:"
	"w4 = 1;"
	"*(u32 *)(r10 - 8) = r4;"
	"r6 += 1;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:
	: __imm(bpf_map_lookup_elem), __imm(bpf_skb_pull_data), __imm_addr(small_map),
	  __imm_const(data, offsetof(struct __sk_buff, data))
	: __clobber_all);
}

/*
 * The compare with data_end is for r6 of this iteration: 100 bytes from r6 are in the packet. Then
 * r6 moves by 100. The range that the compare found is not for the r6 that returns to the head.
 */
SEC("tc")
__failure __msg("invalid access to packet")
__naked void clamp_pkt_pointer_keeps_no_range(void)
{
	asm volatile (
	"r7 = *(u32 *)(r1 + %[data_end]);"
	"r6 = *(u32 *)(r1 + %[data]);"
	"r9 = 0;"
	"w1 = 0;"
	"*(u32 *)(r10 - 8) = r1;"
"1:"
	"w4 = *(u32 *)(r10 - 8);"
	"if w4 == 0 goto 2f;"
	/* second iteration: nothing compared this r6 with data_end */
	"r0 = *(u64 *)(r6 + 56);"
"2:"
	"r5 = r6;"
	"r5 += 100;"
	"if r5 > r7 goto 9f;"
	"w4 = 1;"
	"*(u32 *)(r10 - 8) = r4;"
	"r6 += 100;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(data, offsetof(struct __sk_buff, data)),
	  __imm_const(data_end, offsetof(struct __sk_buff, data_end))
	: __clobber_all);
}

/* A compare in front of the loop is for all iterations: the range at the entry stays */
SEC("tc")
__success __retval(0)
__naked void clamp_pkt_pointer_keeps_range_of_entry(void)
{
	asm volatile (
	"r7 = *(u32 *)(r1 + %[data_end]);"
	"r6 = *(u32 *)(r1 + %[data]);"
	"r5 = r6;"
	"r5 += 40;"
	"if r5 > r7 goto 9f;"
	"r9 = 0;"
"1:"
	"r0 = *(u64 *)(r6 + 0);"
	"r6 += 8;"
	"r9 += 1;"
	"if r9 < 4 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:
	: __imm_const(data, offsetof(struct __sk_buff, data)),
	  __imm_const(data_end, offsetof(struct __sk_buff, data_end))
	: __clobber_all);
}

/*
 * r4 is 0, 8 .. 48, but its umax is 50. @bytes from r6 are in the packet: the range of r6 is
 * @start + 50 + @bytes.
 */
#define PKT_PLUS_R4(start, bytes)					\
	"r7 = *(u32 *)(r1 + %[data_end]);"				\
	"r6 = *(u32 *)(r1 + %[data]);"					\
	"r4 = *(u32 *)(r1 + %[mark]);"					\
	"r4 &= 0x38;"							\
	"if r4 > 50 goto 9f;"						\
	"r6 += " #start ";"						\
	"r6 += r4;"							\
	"r5 = r6;"							\
	"r5 += " #bytes ";"						\
	"if r5 > r7 goto 9f;"

#define PKT_IMMS							\
	__imm_const(data, offsetof(struct __sk_buff, data)),		\
	__imm_const(data_end, offsetof(struct __sk_buff, data_end)),	\
	__imm_const(mark, offsetof(struct __sk_buff, mark))

/*
 * r6 is 0..58 at the head, and 0..56 with the step of 8. The range must go from 58 to 56 too:
 * in the second iteration no byte from r6 is in the packet.
 */
SEC("tc")
__failure __msg("invalid access to packet, off=56 size=2, R6(id={{[0-9]+}},off=56,r=56)")
__naked void widen_pkt_pointer_step_lowers_umax(void)
{
	asm volatile (
	PKT_PLUS_R4(0, 8)
	"r9 = 0;"
"1:"
	"r0 = *(u16 *)(r6 + 0);"
	"r6 += 8;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/* The pointer goes down. 8 bytes from the first r6 are in the packet, not 10. */
SEC("tc")
__failure __msg("invalid access to packet, off=120 size=2, R6(id={{[0-9]+}},off=120,r=120)")
__naked void widen_pkt_pointer_step_lowers_umax_down(void)
{
	asm volatile (
	PKT_PLUS_R4(64, 8)
	"r9 = 0;"
"1:"
	"r0 = *(u16 *)(r6 + 8);"
	"r6 += -8;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/*
 * r6 is -8..50 at the head, and -8..48 with the step of 8. Its umax is U64_MAX in the two cases.
 * r5 is 0..56 and has the range of r6. In the first iteration no byte from r5 is in the packet.
 */
SEC("tc")
__failure __msg("invalid access to packet, off=56 size=2, R5(id={{[0-9]+}},off=56,r=56)")
__naked void widen_pkt_pointer_negative_offset(void)
{
	asm volatile (
	PKT_PLUS_R4(0, 8)
	"r9 = 0;"
"1:"
	"r5 = r6;"
	"r5 += 8;"
	"r0 = *(u16 *)(r5 + 0);"
	"r6 += -8;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/* The access is in the second iteration only: the verifier gets to it after the clamp */
SEC("tc")
__failure __msg("invalid access to packet, off=56 size=2, R6(id={{[0-9]+}},off=56,r=56)")
__naked void clamp_pkt_pointer_step_lowers_umax(void)
{
	asm volatile (
	PKT_PLUS_R4(0, 8)
	"r9 = 0;"
	"w1 = 0;"
	"*(u32 *)(r10 - 8) = r1;"
"1:"
	"w1 = *(u32 *)(r10 - 8);"
	"if w1 == 0 goto 2f;"
	"r0 = *(u16 *)(r6 + 0);"
"2:"
	"w1 = 1;"
	"*(u32 *)(r10 - 8) = r1;"
	"r6 += 8;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/* r5 is r5 = r6 + 8 or r6 at the head. Here var_off lowers umax. No byte from r6 + 8 is valid. */
SEC("tc")
__failure __msg("invalid access to packet, off=56 size=2, R5(id={{[0-9]+}},off=56,r=56)")
__naked void union_pkt_pointer_var_off_lowers_umax(void)
{
	asm volatile (
	PKT_PLUS_R4(0, 8)
	"r9 = 0;"
"1:"
	"r0 = *(u16 *)(r5 + 0);"
	"r5 = r6;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/* 16 bytes from r6 are in the packet: two iterations read 8 bytes each */
SEC("tc")
__success __retval(0)
__naked void widen_pkt_pointer_keeps_valid_bytes(void)
{
	asm volatile (
	PKT_PLUS_R4(0, 16)
	"r9 = 0;"
"1:"
	"r0 = *(u64 *)(r6 + 0);"
	"r6 += 8;"
	"r9 += 1;"
	"if r9 < 2 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/*
 * r6 is beyond pkt_end in front of the loop and comes back into the packet. The mark is not for
 * all iterations: the verifier must look at the two branches of the compare in the first pass.
 */
SEC("tc")
__success
__log_level(2)
__msg(RANGE("{{[0-9]+}}", "R6", 32, 96))
__msg("6: R6=pkt(id={{[0-9]+}},r=0,smin=umin=smin32=umin32=32,smax=umax=smax32=umax32=96")
__naked void widen_pkt_pointer_beyond_pkt_end(void)
{
	asm volatile (
	"r7 = *(u32 *)(r1 + %[data_end]);"
	"r6 = *(u32 *)(r1 + %[data]);"
	"r6 += 96;"
	"if r6 > r7 goto 1f;"
	"goto 9f;"
"1:"
	"r9 = 0;"
"2:"
	"if r6 > r7 goto 3f;"
	"r0 = *(u8 *)(r6 - 1);"
"3:"
	"r6 += -32;"
	"r9 += 1;"
	"if r9 < 3 goto 2b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: PKT_IMMS : __clobber_all);
}

/* r7 += r6 & 1: r7 is not above the number of trips */
#define SUM_OF_LOW_BITS(size)			\
	"r6 = 0;"				\
	"r7 = 0;"				\
"1:"						\
	"r1 = r6;"				\
	"r1 &= 1;"				\
	"r1 += r7;"				\
	"r7 = r1;"				\
	"r6 += 1;"				\
	"if r6 != 100000 goto 1b;"		\
	"if r7 > " #size " goto 2f;"		\
	"r0 = 0;"				\
	"exit;"					\
"2:"						\
	"r0 = *(u64 *)(r10 + 0);"		\
	"exit;"

SEC("socket")
__success __log_level(2)
__msg("has trip count 100000")
__naked void sum_of_low_bits(void)
{
	asm volatile (SUM_OF_LOW_BITS(100000) ::: __clobber_all);
}

SEC("socket")
__failure __msg("invalid read from stack R10 off=0 size=8")
__naked void sum_of_low_bits_bad(void)
{
	asm volatile (SUM_OF_LOW_BITS(49999) ::: __clobber_all);
}

/* for (i = 0..1; i <= n; i++) */
SEC("socket")
__success __log_level(2)
__not_msg("pass 1")
__naked void start_and_bound_are_ranges(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r7 = r0;"
	"if r7 > 510 goto 9f;"
	"call %[bpf_get_prandom_u32];"
	"r6 = r0;"
	"r6 &= 1;"
	"if w6 > w7 goto 9f;"
	"r7 &= 0x7fffffff;"
"1:"
	"r0 = r6;"
	"r2 = r10;"
	"r2 += -512;"
	"r2 += r0;"
	"*(u8 *)(r2 + 0) = 1;"
	"r6 = r0;"
	"r6 += 1;"
	"if r0 < r7 goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: __imm(bpf_get_prandom_u32) : __clobber_all);
}

/* h wraps around in 0..3. It moves with the trip index only in the first trips. */
SEC("socket")
__success
__naked void index_wraps_around(void)
{
	asm volatile (
	"r6 = 0;"
	"r7 = 0;"
"1:"
	"r2 = r7;"
	"r2 <<= 3;"
	"r1 = r10;"
	"r1 += -32;"
	"r1 += r2;"
	"*(u64 *)(r1 + 0) = r6;"
	"r3 = 0;"
	"if r7 s> 2 goto 2f;"
	"r7 += 1;"
	"r3 = r7;"
"2:"
	"r7 = r3;"
	"r6 += 1;"
	"if r6 != 100000 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

/*
 * r8 - k >= 300, r8 - 2 * k <= 40, r8 < 560: no run gets through the three tests.
 * The equations show it when the trip index is gone, at the exit of the loop.
 * That state has r8 = 530. It must not subsume the state that skips the loop.
 */
SEC("socket")
__failure __msg("invalid read from stack R10 off=0 size=8")
__naked void infeasible_state_subsumes_nothing(void)
{
	asm volatile (
	"r6 = 0;"
	"r8 = 530;"
	"call %[bpf_get_prandom_u32];"
	"if r0 != 1 goto 3f;"
"1:"
	"call %[bpf_get_prandom_u32];"
	"r8 = r0;"
	"r8 &= 0xfff;"
	"r2 = r8;"
	"r2 -= r6;"
	"r3 = r6;"
	"r3 <<= 1;"
	"r4 = r8;"
	"r4 -= r3;"
	"if r2 s< 300 goto 2f;"
	"if r4 s> 40 goto 2f;"
	"if r8 s< 560 goto 3f;"
"2:"
	"r6 += 1;"
	"if r6 < 700 goto 1b;"
	"r0 = 0;"
	"exit;"
"3:"
	"call %[bpf_get_prandom_u32];"
	"if r0 == 2 goto 4f;"
	"r0 = *(u64 *)(r10 + 0);"
"4:"
	"r0 = r8;"
	"exit;"
	:: __imm(bpf_get_prandom_u32) : __clobber_all);
}

/*
 * r6 = S64_MAX - k. No run gets to r6 == 0 or r6 == 1 by counting.
 *
 *              k            r7
 *  r6 == 0     S64_MAX      1
 *  r6 == 1     S64_MAX - 1  0     join: r7 = k - (S64_MAX - 1)
 *  bit 6       small        1     the run
 *
 * The run must not get the trip index of the first state: the next trip cuts it off.
 */
SEC("socket")
__failure __msg("invalid read from stack R10 off=0 size=8")
__naked void trip_index_does_not_jump_ahead(void)
{
	asm volatile (
	"r6 = 0x7fffffffffffffff ll;"
	"r7 = 0;"
"1:"
	"may_goto 9f;"
	"if r7 == 0 goto 2f;"
	"r0 = *(u64 *)(r10 + 0);"
"2:"
	"call %[bpf_get_prandom_u32];"
	"if r6 == 0 goto 4f;"
	"if r6 == 1 goto 6f;"
	"if r6 & 0x40 goto 3f;"
	"r0 = 1;"
	"r6 = 0;"
	"r7 = 1;"
	"goto 5f;"
"3:"
	"r6 += -1;"
	"goto 1b;"
"4:"
	"r6 = 0;"
	"r7 = 1;"
"5:"
	"*(u64 *)(r10 - 8) = r0;"
	"goto 7f;"
"6:"
	"r6 = 0;"
	"r7 = 0;"
"7:"
	"goto 1b;"
"9:"
	"r0 = r7;"
	"exit;"
	:: __imm(bpf_get_prandom_u32) : __clobber_all);
}

/*
 * r6 moves with the trip index. The state with r6 == S64_MAX has a pointer in r8, so it meets
 * no other state at the header. No run makes that many trips: the state ends there.
 */
SEC("socket")
__success
__naked void trip_index_stops_at_s64_max(void)
{
	asm volatile (
	"r6 = 0;"
	"r7 = 0x7fffffffffffffff ll;"
	"r8 = 0;"
"1:"
	"may_goto 9f;"
	"if r8 != 0 goto 1b;"
	"if r6 == r7 goto 2f;"
	"r6 += 1;"
	"goto 1b;"
"2:"
	"r8 = %[small_map] ll;"
	"goto 1b;"
"9:"
	"r0 = 0;"
	"exit;"
	:: __imm_addr(small_map) : __clobber_all);
}

#define RING(name, mask)					\
__naked void name(void)						\
{								\
	asm volatile (						\
	"r6 = 0;"						\
	"r7 = 0;"						\
"1:"								\
	"r1 = r10;"						\
	"r1 += -32;"						\
	"r1 += r7;"						\
	"*(u8 *)(r1 + 0) = 0;"					\
	"r7 += 1;"						\
	"r7 &= " #mask ";"					\
	"r6 += 1;"						\
	"if r6 < 50000 goto 1b;"				\
	"r0 = 0;"						\
	"exit;"							\
	::: __clobber_all);					\
}

/* pos = (pos + 1) & 31. The threshold of the trip index is not the threshold of pos. */
SEC("socket")
__success __log_level(2)
__msg(RANGE("2", "R7", 0, 31))
__not_msg("pass 2")
RING(ring_index_is_bounded_by_mask, 31)

SEC("socket")
__failure __msg("write to stack R1")
RING(ring_index_is_too_large, 63)

/* Each add makes an equation that depends on the equation of the add before it */
SEC("socket")
__success
__naked void long_chain_of_sums(void)
{
	asm volatile (
	"call %[bpf_get_prandom_u32];"
	"r6 = r0;"
	"r6 &= 7;"
	"call %[bpf_get_prandom_u32];"
	"r7 = r0;"
	"r7 &= 7;"
	"call %[bpf_get_prandom_u32];"
	"r0 &= 7;"
	"r1 = 7;"
	".rept 2000;"
	"r0 += r6;"
	"r1 += 6;"
	"if r0 > r1 goto 9f;"
	"r0 += r7;"
	"r1 += 6;"
	"if r0 > r1 goto 9f;"
	".endr;"
"9:"
	"r0 += r6;"
	"r0 += r7;"
	"exit;"
	:: __imm(bpf_get_prandom_u32) : __clobber_all);
}

/* The start of a block has all loops, an insn has the inner one */
SEC("socket")
__success __log_level(2)
__msg("to 2: {{.*}} loop_stack=1,2")
__msg("2: (07) r7 += 1 {{.*}} loop_stack=2{{$}}")
__naked void log_of_nested_loops(void)
{
	asm volatile (
	"r6 = 0;"
"1:"
	"r7 = 0;"
"2:"
	"r7 += 1;"
	"if r7 < 3 goto 2b;"
	"r6 += 1;"
	"if r6 < 3 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

/*
 * r6 is 3 * trip and it can wrap. After the loop r6 == r7, so the sum is (17..25) + (20..28).
 */
#define SUM_WITH_PRODUCT_THAT_WRAPS(off)	\
	asm volatile (				\
	"call %[bpf_get_prandom_u32];"		\
	"r7 = r0;"				\
	"if r7 < 20 goto 9f;"			\
	"if r7 > 28 goto 9f;"			\
	"r6 = 0;"				\
"1:"						\
	"r8 = r6;"				\
	"r8 += r7;"				\
	"r6 += 3;"				\
	"if r6 != r7 goto 1b;"			\
	"r1 = r10;"				\
	"r1 += " #off ";"			\
	"r1 += r8;"				\
	"*(u8 *)(r1 + 0) = 1;"			\
"9:"						\
	"r0 = 0;"				\
	"exit;"					\
	:: __imm(bpf_get_prandom_u32) : __clobber_all)

SEC("socket")
__success
__naked void sum_with_product_that_wraps(void)
{
	SUM_WITH_PRODUCT_THAT_WRAPS(-54);
}

/* r7 = 27 gives 51 */
SEC("socket")
__failure __msg("write to stack R1")
__naked void sum_with_product_that_wraps_above(void)
{
	SUM_WITH_PRODUCT_THAT_WRAPS(-51);
}

/*
 * r7 stays in 0..31. No range shows it, so all trips are peeled.
 * A path-sensitive run must not skip any.
 */
SEC("socket")
__success
__naked void path_sensitive_does_not_skip_a_ring(void)
{
	asm volatile (
	"r6 = 0;"
	"r7 = 0;"
"1:"
	"r1 = r10;"
	"r1 += -32;"
	"r1 += r7;"
	"*(u8 *)(r1 + 0) = 0;"
	"r7 += 1;"
	"r2 = r7;"
	"r2 >>= 5;"
	"r2 <<= 5;"
	"r7 ^= r2;"
	"r6 += 1;"
	"if r6 < 6000 goto 1b;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

/* The sum of 4000, 3999, ..., -4000 is 0 */
SEC("socket")
__success
__naked void path_sensitive_does_not_skip_a_sum(void)
{
	asm volatile (
	"r6 = 4000;"
	"r7 = 0;"
"1:"
	"r7 += r6;"
	"r6 += -1;"
	"if r6 s>= -4000 goto 1b;"
	"r1 = r10;"
	"r1 += -8;"
	"r1 += r7;"
	"*(u8 *)(r1 + 0) = 0;"
	"r0 = 0;"
	"exit;"
	::: __clobber_all);
}

char a1m[1 << 20] SEC(".data.a1m");

/* (n, size) is (1 << 18, 4) or (@n, 8). for (i = 0; i < n; i++) { a1m[i * size]; @inner } */
#define TWO_ENTRIES(n, inner)						\
	asm volatile (							\
	"call %[bpf_get_prandom_u32];"					\
	"r6 = 0x40000;"							\
	"r7 = 4;"							\
	"if w0 & 1 goto 1f;"						\
	"r6 = " #n ";"							\
	"r7 = 8;"							\
"1:	r8 = 0;"							\
"2:	r2 = r8;"							\
	"r2 *= r7;"							\
	"r1 = %[a1m] ll;"						\
	"r1 += r2;"							\
	"r0 = *(u8 *)(r1 + 0);"						\
	inner								\
	"r8 += 1;"							\
	"if r8 != r6 goto 2b;"						\
	"exit;"								\
	:: __imm(bpf_get_prandom_u32), __imm_addr(a1m) : __clobber_all)

SEC("socket")
__success __log_level(2) __not_msg("pass 2") __retval(0)
__naked void each_entry_has_its_threshold(void)
{
	TWO_ENTRIES(0x20000, "");
}

SEC("socket")
__failure __msg("invalid access to map value")
__naked void each_entry_has_its_threshold_bad(void)
{
	TWO_ENTRIES(0x20001, "");
}

/* for (j = 0; j != i + 1; j++); */
SEC("socket")
__success __log_level(2) __not_msg("pass 2")
__naked void threshold_after_inner_loop(void)
{
	TWO_ENTRIES(0x20000, "r3 = r8; r3 += 1; r9 = 0; 3: r9 += 1; if r9 != r3 goto 3b;");
}

/* sum = @start; for (i = 0; i < 64; i++) sum += a1m[i]; */
#define SUM_FROM(start)							\
	asm volatile (							\
	"call %[bpf_ktime_get_ns];"					\
	"r6 = " start ";"						\
	"r7 = 0;"							\
"1:	r1 = %[a1m] ll;"						\
	"r1 += r7;"							\
	"r1 = *(u8 *)(r1 + 0);"						\
	"r6 += r1;"							\
	"r7 += 1;"							\
	"if r7 < 64 goto 1b;"						\
	"r0 = r6;"							\
	"exit;"								\
	:: __imm(bpf_ktime_get_ns), __imm_addr(a1m) : __clobber_all)

SEC("socket")
__success __log_level(4) __msg("processed 11 insns")
__naked void unknown_sum_body_once(void)
{
	SUM_FROM("r0");
}

SEC("socket")
__success __log_level(4) __msg("processed 23 insns")
__naked void known_sum_three_trips(void)
{
	SUM_FROM("0");
}

char _license[] SEC("license") = "GPL";
