// SPDX-License-Identifier: GPL-2.0-only

/*
 * The PMULL helpers below use inline asm instead of the vmull_p64() and
 * vmull_high_p64() intrinsics. vmull_p64() takes poly64_t scalars, so the low
 * lanes have to be extracted with vgetq_lane_u64(). For the fold constants,
 * compilers fold that extraction into a 64-bit immediate: recent GCC and Clang
 * build it in a GPR with mov/movk and transfer it with fmov (Clang also
 * rebuilds the high half used by pmull2 with mov/movk and dup), instead of
 * loading the constant pair with a single ldr. With asm operating on whole
 * vector registers, the constants are loaded from .rodata and pmull reads
 * the low lanes in place.
 */

static inline uint64x2_t pmull64(uint64x2_t a, uint64x2_t b)
{
	uint64x2_t r;

	asm("pmull %0.1q, %1.1d, %2.1d" : "=w"(r) : "w" (a), "w" (b));
	return r;
}

static inline uint64x2_t pmull64_high(uint64x2_t a, uint64x2_t b)
{
	uint64x2_t r;

	asm("pmull2 %0.1q, %1.2d, %2.2d" : "=w"(r) : "w" (a), "w" (b));
	return r;
}

static inline uint64x2_t pmull64_hi_lo(uint64x2_t a, uint64x2_t b)
{
	return pmull64(vextq_u64(a, a, 1), b);
}

/*
 * Use inline asm instead of veor3q_u64() intrinsic: GCC 8.1 doesn't provide
 * that, and the target("+sha3") attribute it needs prevents some GCC versions
 * from inlining the PMULL helpers. This follows lib/raid/xor/arm64/xor-eor3.c.
 *
 * Use ARM64_ASM_PREAMBLE since binutils 2.40 and earlier accept EOR3 only
 * with an Armv8.2-A or later base architecture.
 * .arch directive resets the enabled extensions for the rest of the file
 * with GNU as, so re-enable crypto for the PMULL instructions that follow.
 */
static inline uint64x2_t eor3(uint64x2_t p, uint64x2_t q, uint64x2_t r)
{
	uint64x2_t res;

	asm(ARM64_ASM_PREAMBLE
	    ".arch_extension crypto\n"
	    ".arch_extension sha3\n"
	    "eor3 %0.16b, %1.16b, %2.16b, %3.16b"
	    : "=w"(res) : "w"(p), "w"(q), "w"(r));
	return res;
}
