/* SPDX-License-Identifier: Apache-2.0 OR BSD-2-Clause */
//
// Accelerated GHASH and POLYVAL implementation with PCLMULQDQ and AVX
//
// Copyright 2024 Google LLC
//
// Author: Eric Biggers <ebiggers@google.com>
//
//------------------------------------------------------------------------------
//
// This file is dual-licensed, meaning that you can use it under your choice of
// either of the following two licenses:
//
// Licensed under the Apache License 2.0 (the "License").  You may obtain a copy
// of the License at
//
//	http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// or
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice,
//    this list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
//------------------------------------------------------------------------------
//
// This file implements GHASH and POLYVAL using PCLMULQDQ on 128-bit vectors
// (xmm registers).  Two variants are generated from the same macros:
//
// - *_pclmul: non-VEX instructions (PCLMULQDQ, plus SSSE3 which all real CPUs
//   with PCLMULQDQ have)
// - *_pclmul_avx: VEX-coded 128-bit instructions (PCLMULQDQ + AVX + SSSE3),
//   avoiding extra movdqa instructions and AVX-SSE transition penalties
//
// This file also documents the math shared with gf128hash-vpclmul-avx2.S and
// gf128hash-vpclmul-avx512.S.
//
// Mathematical background
// -----------------------
//
// GHASH (NIST SP 800-38D) and POLYVAL (RFC 8452) are polynomial evaluation
// hashes over GF(2^128).  Each 16-byte block represents a polynomial of degree
// < 128 over GF(2) (so polynomial addition is XOR), and each message block M_i
// updates the accumulator by adding M_i and multiplying by the key H.  GHASH
// and POLYVAL differ only in field representation and multiplication:
//
// - POLYVAL uses LSB-first bit order: bit j of byte i (bit 0 = LSB, bit 7 =
//   MSB) is the coefficient of x^(8i + j).  The modulus is G(x) = x^128 + x^127
//   + x^126 + x^121 + 1, and multiplication is Montgomery multiplication,
//   updating acc to dot(acc + M_i, H) where:
//
//	dot(A, B) = A * B * x^-128  (mod G(x))
//
// - GHASH uses MSB-first bit order: bit j of byte i is the coefficient of
//   x^(8i + 7 - j).  The modulus is F(x) = x^128 + x^7 + x^2 + x + 1, and
//   multiplication is ordinary, updating acc to (acc + M_i) * H mod F(x).
//
// However, GHASH is difficult to implement in the way it's described above,
// since the MSB-first bit order is very inconvenient.  Instead, this code
// implements GHASH via POLYVAL, by re-expressing each GHASH computation as an
// equivalent POLYVAL computation.
//
// Reversing the 16 bytes of a GHASH block A (without reversing bits within each
// byte) moves byte i to 15 - i.  Read in POLYVAL's representation, bit j of
// byte 15 - i is the coefficient of x^(8*(15 - i) + j) =
// x^(127 - (8i + 7 - j)), so the resulting POLYVAL polynomial is:
//
//	ByteReverse(A) = x^127 * A(x^-1)
//
// Now let A(x) * B(x) = Q(x) * F(x) + R(x), where R = A * B mod F(x) and
// deg(Q) <= 126.  Since G(x) = x^128 * F(x^-1) and x^126 * Q(x^-1) is a
// polynomial:
//
//	ByteReverse(A) * ByteReverse(B)
//    = x^254 * A(x^-1) * B(x^-1)
//    = x^254 * (Q(x^-1) * F(x^-1) + R(x^-1))
//    = (x^126 * Q(x^-1)) * (x^128 * F(x^-1)) + x^127 * (x^127 * R(x^-1))
//    = (x^126 * Q(x^-1)) * G(x) + x^127 * ByteReverse(R)
//    = x^127 * ByteReverse(A * B mod F(x))  (mod G(x))
//
// Pre-multiplying ByteReverse(H) by x cancels the x^127 * x^-128 = x^-1 factor
// when using dot():
//
//	dot(ByteReverse(A), x * ByteReverse(H))
//    = ByteReverse(A) * (x * ByteReverse(H)) * x^-128  (mod G(x))
//    = ByteReverse(A) * ByteReverse(H) * x^-127        (mod G(x))
//    = ByteReverse(A * H mod F(x))                     (mod G(x))
//
// Since ByteReverse is linear over GF(2), GHASH is computed with POLYVAL
// arithmetic by keeping the accumulator in POLYVAL form, byte-reversing each
// message block, replacing H with x * ByteReverse(H) mod G(x), and
// byte-reversing the final accumulator (done in C by polyval_acc_to_ghash()).
//
// Reduction
// ---------
//
// Since G(x) = x^64 * (x^64 + x^63 + x^62 + x^57) + 1, we have
// x^-64 = x^64 + x^63 + x^62 + x^57 (mod G(x)).  For a 128-bit polynomial
// P = P_L + P_H * x^64 (with 64-bit halves P_L and P_H):
//
//	P * x^-64 = P_H + P_L * x^64 + P_L * (x^63 + x^62 + x^57)  (mod G(x))
//
// This is a swap of P's 64-bit halves (pshufd $0x4e) plus one 64x64=>128-bit
// carryless multiply of P_L by .Lgfpoly, yielding a reduced result (degree <
// 128).
//
// For dot(A, B), the 256-bit product A * B = LO + MI * x^64 + HI * x^128
// (with overlapping 128-bit parts LO = A_L * B_L, MI = A_L * B_H + A_H * B_L,
// and HI = A_H * B_H) is multiplied by x^-128 in two steps: MI += LO * x^-64,
// then HI += MI * x^-64, leaving dot(A, B) in HI.
//
// Implementation notes
// --------------------
//
// - Aggregation: To hide multiply-and-reduce latency, key powers H^8..H^1
//   (H^1 = H in POLYVAL format, H^k = dot(H^(k-1), H^1)) are precomputed, and
//   8 blocks are processed per reduction:
//
//	acc = dot(acc + M_0, H^8) + dot(M_1, H^7) + ... + dot(M_7, H^1)
//
//   The 256-bit products are summed and reduced once per 8 blocks.  The inner
//   loop is kept rolled for code size; out-of-order execution overlaps it.
//
// - Karatsuba multiplication: Multi-block strides compute
//   MI = (A_L + A_H) * (B_L + B_H) + LO + HI, with (H^k)_L + (H^k)_H
//   precomputed in key->h_powers_xored and "+ LO + HI" deferred to the end of
//   the stride.  Relative to schoolbook, this saves 1 pclmulqdq per block (plus
//   2 movdqa in *_pclmul) at the cost of 1 64-bit load, 1 pshufd, and 0.25 pxor
//   per block in the 8-block loop.  This wins on AMD and older Intel CPUs and
//   breaks even on newer Intel CPUs.
//
// - Reduction uses 2 pclmulqdq instructions (0.25 per block in the 8-block
//   loop), which is faster than a shift/XOR-only reduction.
//
// - 1-step reduction for single-block multiplies and preparekey: Precomputing
//   A * x^-64 mod G(x) lets dot(A, B) skip one reduction step.  preparekey
//   precomputes H^1 * x^-64 mod G(x) for computing H^2..H^8 and stores it in
//   key->h_times_xm64 for gf128hash_mul_pclmul{,_avx} and the 1-block path in
//   {ghash,polyval}_blocks_pclmul{,_avx}.

#include <linux/linkage.h>

.section .rodata
	// Keep the 16-byte constants 16-byte aligned for non-VEX SSE memory
	// operands (pshufb, movdqa, pand).
.p2align 4

	// pshufb mask that reverses the order of the bytes in a 16-byte block
.Lbswap_mask:
	.octa	0x000102030405060708090a0b0c0d0e0f

	// Mask for multiplying by x mod G(x): G(x) - x^128 = x^127 + x^126 +
	// x^121 + 1 (bits 127, 126, 121, and 0), and bit 64 for the carry from
	// bit 63 that paddq doesn't propagate
.Lgfpoly_and_internal_carrybit:
	.octa	0xc2000000000000010000000000000001

	// (G(x) - x^128 - 1) / x^64 = x^63 + x^62 + x^57, the constant used to
	// multiply by x^-64 mod G(x)
.Lgfpoly:
	.quad	0xc200000000000000

// Offsets in struct gf128hash_key_x86, using the 8-power non-permuted layout.
// h_powers[0..7] holds H^8..H^1, h_powers_xored[i] holds the XOR of the two
// 64-bit halves of h_powers[i], and h_times_xm64 holds H^1 * x^-64 mod G(x).
#define OFFSETOF_H_POWERS_XORED	0
#define OFFSETOF_H_POWERS	128
#define OFFSETOFEND_H_POWERS	256
#define OFFSETOF_H_TIMES_XM64	304

.text

// Do a vpclmulqdq, or fall back to a movdqa and a pclmulqdq.  The fallback
// assumes that \src1 and \dst are distinct registers.
.macro	_vpclmulqdq	imm, src1, src2, dst
.if USE_AVX
	vpclmulqdq	\imm, \src1, \src2, \dst
.else
	movdqa		\src2, \dst
	pclmulqdq	\imm, \src1, \dst
.endif
.endm

// Set \b = dot(\a, \b), given \a_times_xm64 = \a * x^-64 mod G(x).  Letting
// c = \a_times_xm64, this uses:
//
//	a * b * x^-128 = (a * b_H + c * b_L) * x^-64
//		       = (MI + HI * x^64) * x^-64
//		       = HI + MI * x^-64  (mod G(x))
//
// where MI = a_L * b_H + c_L * b_L and HI = a_H * b_H + c_H * b_L.  So only
// one reduction step is needed, to fold MI into HI.  \gfpoly must contain
// .Lgfpoly in its low qword.  Clobbers \t0 and \t1.  All operands must be
// distinct registers.
.macro	_gf128hash_mul	a, a_times_xm64, b, gfpoly, t0, t1
	_vpclmulqdq	$0x01, \a, \b, \t0		// a_L * b_H
	_vpclmulqdq	$0x00, \a_times_xm64, \b, \t1	// (a*x^-64)_L * b_L
	pxor		\t1, \t0			// MI
	_vpclmulqdq	$0x11, \a, \b, \t1		// a_H * b_H
	pclmulqdq	$0x10, \a_times_xm64, \b	// (a*x^-64)_H * b_L
	pxor		\t1, \b				// HI
	pshufd		$0x4e, \t0, \t1			// MI_H + MI_L * x^64
	pclmulqdq	$0x00, \gfpoly, \t0		// MI_L*(x^63+x^62+x^57)
	pxor		\t1, \b				// Fold MI into HI (1)
	pxor		\t0, \b				// Fold MI into HI (2)
.endm

// Reduce the 256-bit product LO + MI * x^64 + HI * x^128 given in \lo, \mi,
// and \hi: multiply it by x^-128 mod G(x) and store the 128-bit result in \hi.
// This is done in two steps, MI += LO * x^-64 then HI += MI * x^-64.  \gfpoly
// must contain .Lgfpoly in its low qword.  Clobbers \lo, \mi, and \tmp.  All
// operands must be distinct registers.
.macro	_gf128hash_reduce	lo, mi, hi, gfpoly, tmp
	pshufd		$0x4e, \lo, \tmp		// LO_H + LO_L * x^64
	pclmulqdq	$0x00, \gfpoly, \lo		// LO_L*(x^63+x^62+x^57)
	pxor		\tmp, \mi			// Fold LO into MI (1)
	pxor		\lo, \mi			// Fold LO into MI (2)
	pshufd		$0x4e, \mi, \tmp		// MI_H + MI_L * x^64
	pclmulqdq	$0x00, \gfpoly, \mi		// MI_L*(x^63+x^62+x^57)
	pxor		\tmp, \hi			// Fold MI into HI (1)
	pxor		\mi, \hi			// Fold MI into HI (2)
.endm

// void {ghash,polyval}_preparekey_pclmul{,_avx}(struct gf128hash_key_x86 *key,
//						 const u8 raw_key[16]);
//
// Given the raw GHASH key (\is_ghash=1) or POLYVAL key (\is_ghash=0), set:
// - key->h_powers[0..7] to H^8..H^1 in POLYVAL format
// - key->h_powers_xored[i] to the XOR of the two 64-bit halves of h_powers[i]
// - key->h_times_xm64 to H^1 * x^-64 mod G(x)
.macro	_gf128hash_preparekey	is_ghash
	.set	KEY,		%rdi
	.set	RAW_KEY,	%rsi
	// %rax is used as a loop/offset register.
	.set	TMP0,		%xmm0
	.set	TMP1,		%xmm1
	.set	H_CUR,		%xmm2
	.set	H_POW1,		%xmm3
	.set	H_POW1_XM64,	%xmm4
	.set	GFPOLY,		%xmm5

	movdqu		(RAW_KEY), H_POW1
.if \is_ghash
	// Convert the GHASH key to POLYVAL format: byte-reverse it, then
	// multiply it by x mod G(x).  Multiplying by x is a left shift by 1
	// bit, then an XOR of G(x) - x^128 if bit 127 was set.  However,
	// there's no instruction that shifts a 128-bit value by 1 bit.
	// Instead, use paddq to shift each 64-bit half, then add the carry from
	// bit 63 to bit 64.  'pshufd $0xd3' and 'psrad $31' set dwords 0 and 3
	// to copies of bit 127 and dword 2 to copies of bit 63; pand then
	// selects the bits to XOR in from G(x) - x^128 and the carry bit.
	pshufb		.Lbswap_mask(%rip), H_POW1
	pshufd		$0xd3, H_POW1, TMP0
	psrad		$31, TMP0
	paddq		H_POW1, H_POW1
	pand		.Lgfpoly_and_internal_carrybit(%rip), TMP0
	pxor		TMP0, H_POW1
.endif

	// Store H^1 in h_powers[7].
	movdqu		H_POW1, OFFSETOF_H_POWERS+7*16(KEY)

	// Compute H_POW1_XM64 = H^1 * x^-64 mod G(x) = (H^1)_H + (H^1)_L * x^64
	// + (H^1)_L * (x^63 + x^62 + x^57), and store it in h_times_xm64.
	movq		.Lgfpoly(%rip), GFPOLY
	pshufd		$0x4e, H_POW1, TMP0
	_vpclmulqdq	$0x00, GFPOLY, H_POW1, H_POW1_XM64
	pxor		TMP0, H_POW1_XM64
	movdqu		H_POW1_XM64, OFFSETOF_H_TIMES_XM64(KEY)

	// Store the XOR of the halves of H^1 in h_powers_xored[7], reusing the
	// swapped halves of H^1 still in TMP0.
	pxor		H_POW1, TMP0
	movq		TMP0, OFFSETOF_H_POWERS_XORED+7*8(KEY)

	// Compute H^2..H^8 and store them in h_powers[6..0], and store the XORs
	// of their halves in h_powers_xored[6..0].  %eax (zero-extended to
	// %rax) counts down from 6*8 to 0 by 8; %rax is the offset into
	// h_powers_xored, and 2*%rax is the offset into h_powers.
	movdqa		H_POW1, H_CUR
	mov		$6*8, %eax
.Lpreparekey_next\@:
	_gf128hash_mul	H_POW1, H_POW1_XM64, H_CUR, GFPOLY, TMP0, TMP1
	movdqu		H_CUR, OFFSETOF_H_POWERS(KEY,%rax,2)
	pshufd		$0x4e, H_CUR, TMP0
	pxor		H_CUR, TMP0
	movq		TMP0, OFFSETOF_H_POWERS_XORED(KEY,%rax)
	sub		$8, %eax
	jge		.Lpreparekey_next\@

	RET
.endm

// void gf128hash_mul_pclmul{,_avx}(struct polyval_elem *acc,
//				    const struct gf128hash_key_x86 *key);
//
// Set *acc = dot(*acc, H^1) using the precomputed H^1 and H^1 * x^-64 in @key.
// The C code uses this to multiply the accumulator by H^1 after XOR'ing in a
// buffered (possibly partial) block.  Works with both the 8-power and 16-power
// key layouts, so no separate AVX2 or AVX512 version is needed.
.macro	_gf128hash_mul_func
	.set	ACC_PTR,	%rdi
	.set	KEY,		%rsi
	.set	TMP0,		%xmm0
	.set	TMP1,		%xmm1
	.set	ACC,		%xmm2
	.set	H_POW1,		%xmm3
	.set	H_POW1_XM64,	%xmm4
	.set	GFPOLY,		%xmm5

	movdqu		(ACC_PTR), ACC
	movdqu		OFFSETOFEND_H_POWERS-16(KEY), H_POW1
	movdqu		OFFSETOF_H_TIMES_XM64(KEY), H_POW1_XM64
	movq		.Lgfpoly(%rip), GFPOLY
	_gf128hash_mul	H_POW1, H_POW1_XM64, ACC, GFPOLY, TMP0, TMP1
	movdqu		ACC, (ACC_PTR)
	RET
.endm

// void
// {ghash,polyval}_blocks_pclmul{,_avx}(struct polyval_elem *acc,
//					const struct gf128hash_key_x86 *key,
//					const u8 *data, size_t nblocks);
//
// Update the POLYVAL-format accumulator @acc with @nblocks >= 1 full 16-byte
// blocks from @data.  If \bswap_data=1 (GHASH), each block is byte-reversed to
// convert it to POLYVAL format.
.macro	_gf128hash_blocks	bswap_data
	.set	ACC_PTR,		%rdi
	.set	KEY,			%rsi
	.set	DATA,			%rdx
	.set	NBLOCKS,		%rcx
	.set	NBLOCKS_32,		%ecx
	.set	POWERS_XORED_PTR,	%r8

	// %rax and %r9d are used as loop/temporary registers.
	.set	TMP0,		%xmm0
	.set	TMP1,		%xmm1
	.set	TMP2,		%xmm2
	.set	LO,		%xmm3
	.set	MI,		%xmm4
	.set	ACC,		%xmm5
	.set	BSWAP_MASK,	%xmm6
	.set	GFPOLY,		%xmm7

.if \bswap_data
	movdqa		.Lbswap_mask(%rip), BSWAP_MASK
.endif
	movdqu		(ACC_PTR), ACC
	movq		.Lgfpoly(%rip), GFPOLY

	// Handle nblocks == 1 specially.  This case is common (e.g. for 1-block
	// associated data, the incremental AES-GCM lengths block, and the HCTR2
	// length and tweak blocks), and the stride loop below requires at least
	// 2 blocks.
	cmp		$1, NBLOCKS
	je		.Lblocks_1x\@

	// Process the blocks in strides of 8, then process any remaining 2..7
	// blocks as one final stride (or 1 remaining block via .Lblocks_1x).
	// For an n-block stride of POLYVAL-format message blocks M_0..M_{n-1},
	// let B_0 = M_0 + acc, B_i = M_i for 1 <= i < n, and K_i = H^(n-i).
	// Compute the unreduced sum of the products K_i * B_i using Karatsuba
	// multiplication:
	//
	//	LO = sum (K_i)_L * (B_i)_L
	//	HI = sum (K_i)_H * (B_i)_H
	//	MI = sum (K_i)_x * (B_i)_x + LO + HI
	//
	// where A_x = A_L + A_H.  HI is accumulated in ACC, and the "+ LO + HI"
	// term of MI is added just once at the end.  Then (LO, MI, HI) is
	// reduced into ACC.
	//
	// In the loop, %rax = 8*i, so K_i is at OFFSETOF_H_POWERS(KEY,%rax,2),
	// M_i is at (DATA,%rax,2), and (K_i)_x is at (POWERS_XORED_PTR,%rax).
	// %r9d = 8*(n-1) is the final value of %rax.  The h_powers_xored
	// entries are loaded with movq instead of being used as 16-byte
	// (v)pclmulqdq memory operands, since the entries are 8 bytes wide and
	// non-VEX pclmulqdq also requires 16-byte alignment (while struct
	// gf128hash_key_x86 is only 8-byte aligned).
	lea		OFFSETOF_H_POWERS_XORED(KEY), POWERS_XORED_PTR
	sub		$8, NBLOCKS
	jb		.Lblocks_tail\@
	mov		$7*8, %r9d
.Lblocks_karatsuba\@:
	// i = 0: XOR ACC into M_0 to form B_0, and initialize LO, MI, and HI.
	xor		%eax, %eax
	movdqu		OFFSETOF_H_POWERS(KEY), TMP0	// K_0 = H^n
	movdqu		(DATA), TMP1		// M_0 (before bswap)
.if \bswap_data
	pshufb		BSWAP_MASK, TMP1
.endif
	pxor		TMP1, ACC		// B_0 = M_0 + ACC
	pshufd		$0x4e, ACC, MI
	pxor		ACC, MI			// (B_0)_x = (B_0)_L + (B_0)_H
	_vpclmulqdq	$0x00, TMP0, ACC, LO	// LO = (K_0)_L * (B_0)_L
	pclmulqdq	$0x11, TMP0, ACC	// HI = (K_0)_H * (B_0)_H
	movq		(POWERS_XORED_PTR), TMP1 // (K_0)_x = (K_0)_L + (K_0)_H
	pclmulqdq	$0x00, TMP1, MI		// MI = (K_0)_x * (B_0)_x

	// i = 1..n-1 (B_i = M_i): accumulate into LO, MI, and HI.
.Lblocks_karatsuba_loop\@:
	add		$8, %eax
	movdqu		OFFSETOF_H_POWERS(KEY,%rax,2), TMP0 // K_i = H^(n-i)
	movdqu		(DATA,%rax,2), TMP1	// M_i (before bswap)
.if \bswap_data
	pshufb		BSWAP_MASK, TMP1
.endif
	_vpclmulqdq	$0x00, TMP0, TMP1, TMP2
	pxor		TMP2, LO		// LO += (K_i)_L * (M_i)_L
	pshufd		$0x4e, TMP1, TMP2
	pxor		TMP1, TMP2		// (M_i)_x = (M_i)_L + (M_i)_H
	pclmulqdq	$0x11, TMP0, TMP1
	pxor		TMP1, ACC		// HI += (K_i)_H * (M_i)_H
	movq		(POWERS_XORED_PTR,%rax), TMP1 // (K_i)_x
	pclmulqdq	$0x00, TMP1, TMP2
	pxor		TMP2, MI		// MI += (K_i)_x * (M_i)_x
	cmp		%r9d, %eax
	jne		.Lblocks_karatsuba_loop\@

	// Finish MI, then reduce (LO, MI, HI) into ACC.
	pxor		LO, MI
	pxor		ACC, MI
	_gf128hash_reduce LO, MI, ACC, GFPOLY, TMP2

	sub		$-128, DATA	// DATA += 128 (compact imm8)
	sub		$8, NBLOCKS
	jae		.Lblocks_karatsuba\@

.Lblocks_tail\@:
	add		$8, NBLOCKS
	jz		.Lblocks_done\@
	cmp		$1, NBLOCKS
	je		.Lblocks_1x\@

	// 2 <= n = NBLOCKS <= 7 blocks remain.  Process them as one more stride
	// that starts with K_0 = H^n = h_powers[8-n]: advance KEY by 16*(8-n)
	// and POWERS_XORED_PTR by 8*(8-n), and set %r9d = 8*(n-1).  Set
	// NBLOCKS = 0 so that after the stride, the sub $8 underflows into
	// .Lblocks_tail, where add $8 yields 0 and jumps to .Lblocks_done
	// (over-advancing DATA by 128 is harmless since it is no longer used).
	lea		-8(,NBLOCKS,8), %r9d	// 8*(n-1)
	mov		$7*8, %eax
	sub		%r9d, %eax		// 8*(8-n)
	add		%rax, POWERS_XORED_PTR	// POWERS_XORED_PTR += 8*(8-n)
	lea		(KEY,%rax,2), KEY	// KEY += 16*(8-n)
	xor		NBLOCKS_32, NBLOCKS_32
	jmp		.Lblocks_karatsuba\@

.Lblocks_1x\@:
	// Process one block: ACC = dot(ACC + M_0, H^1), using H^1 and
	// H^1 * x^-64 from KEY.
	movdqu		(DATA), TMP0
.if \bswap_data
	pshufb		BSWAP_MASK, TMP0
.endif
	pxor		TMP0, ACC
	movdqu		OFFSETOFEND_H_POWERS-16(KEY), TMP0	// H^1
	movdqu		OFFSETOF_H_TIMES_XM64(KEY), TMP1	// H^1 * x^-64
	_gf128hash_mul	TMP0, TMP1, ACC, GFPOLY, TMP2, LO

.Lblocks_done\@:
	movdqu		ACC, (ACC_PTR)
	RET
.endm

.set	USE_AVX, 0
SYM_FUNC_START(ghash_preparekey_pclmul)
	_gf128hash_preparekey	1
SYM_FUNC_END(ghash_preparekey_pclmul)
SYM_FUNC_START(polyval_preparekey_pclmul)
	_gf128hash_preparekey	0
SYM_FUNC_END(polyval_preparekey_pclmul)
SYM_FUNC_START(gf128hash_mul_pclmul)
	_gf128hash_mul_func
SYM_FUNC_END(gf128hash_mul_pclmul)
SYM_FUNC_START(ghash_blocks_pclmul)
	_gf128hash_blocks	1
SYM_FUNC_END(ghash_blocks_pclmul)
SYM_FUNC_START(polyval_blocks_pclmul)
	_gf128hash_blocks	0
SYM_FUNC_END(polyval_blocks_pclmul)

.set	USE_AVX, 1

// Re-encode the remaining SSE mnemonics as VEX.128 so *_pclmul_avx contains no
// legacy SSE instructions.  Use vararg for instructions whose operand count
// doesn't change so memory operands containing commas pass through intact.
// (movq is only used for xmm<->memory transfers above, never for GPR moves.)
.macro	movdqu args:vararg
	vmovdqu		\args
.endm
.macro	movdqa args:vararg
	vmovdqa		\args
.endm
.macro	movq args:vararg
	vmovq		\args
.endm
.macro	pshufd args:vararg
	vpshufd		\args
.endm
.macro	pxor a, b
	vpxor		\a, \b, \b
.endm
.macro	pand a, b
	vpand		\a, \b, \b
.endm
.macro	paddq a, b
	vpaddq		\a, \b, \b
.endm
.macro	psrad a, b
	vpsrad		\a, \b, \b
.endm
.macro	pshufb a, b
	vpshufb		\a, \b, \b
.endm
.macro	pclmulqdq imm, a, b
	vpclmulqdq	\imm, \a, \b, \b
.endm

SYM_FUNC_START(ghash_preparekey_pclmul_avx)
	_gf128hash_preparekey	1
SYM_FUNC_END(ghash_preparekey_pclmul_avx)
SYM_FUNC_START(polyval_preparekey_pclmul_avx)
	_gf128hash_preparekey	0
SYM_FUNC_END(polyval_preparekey_pclmul_avx)
SYM_FUNC_START(gf128hash_mul_pclmul_avx)
	_gf128hash_mul_func
SYM_FUNC_END(gf128hash_mul_pclmul_avx)
SYM_FUNC_START(ghash_blocks_pclmul_avx)
	_gf128hash_blocks	1
SYM_FUNC_END(ghash_blocks_pclmul_avx)
SYM_FUNC_START(polyval_blocks_pclmul_avx)
	_gf128hash_blocks	0
SYM_FUNC_END(polyval_blocks_pclmul_avx)
