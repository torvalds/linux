// SPDX-License-Identifier: GPL-2.0-only
/*
 * BPF JIT compiler for ARM64
 *
 * Copyright (C) 2014-2016 Zi Shen Lim <zlim.lnx@gmail.com>
 */

#define pr_fmt(fmt) "bpf_jit: " fmt

#include <linux/arm-smccc.h>
#include <linux/bitfield.h>
#include <linux/bpf.h>
#include <linux/bpf_unwind.h>
#include <linux/cfi.h>
#include <linux/extable.h>
#include <linux/filter.h>
#include <linux/memory.h>
#include <linux/printk.h>
#include <linux/slab.h>

#include <asm/asm-extable.h>
#include <asm/byteorder.h>
#include <asm/cpufeature.h>
#include <asm/debug-monitors.h>
#include <asm/insn.h>
#include <asm/text-patching.h>

#include "bpf_jit.h"

#define TMP_REG_1 (MAX_BPF_JIT_REG + 0)
#define TMP_REG_2 (MAX_BPF_JIT_REG + 1)
#define TCCNT_PTR (MAX_BPF_JIT_REG + 2)
#define TMP_REG_3 (MAX_BPF_JIT_REG + 3)
#define PRIVATE_SP (MAX_BPF_JIT_REG + 4)
#define ARENA_VM_START (MAX_BPF_JIT_REG + 5)
#define MAY_GOTO_STATE (MAX_BPF_JIT_REG + 6)

#define check_imm(bits, imm) do {				\
	if ((((imm) > 0) && ((imm) >> ((bits) - 1))) ||		\
	    (((imm) < 0) && (~(imm) >> ((bits) - 1)))) {	\
		pr_info("[%2d] imm=%d(0x%x) out of range\n",	\
			i, imm, imm);				\
		return -EINVAL;					\
	}							\
} while (0)
#define check_imm19(imm) check_imm(19, imm)
#define check_imm26(imm) check_imm(26, imm)

/* Map BPF registers to A64 registers */
static const int bpf2a64[] = {
	/* return value from in-kernel function, and exit value from eBPF */
	[BPF_REG_0] = A64_R(8),
	/* arguments from eBPF program to in-kernel function */
	[BPF_REG_1] = A64_R(0),
	[BPF_REG_2] = A64_R(1),
	[BPF_REG_3] = A64_R(2),
	[BPF_REG_4] = A64_R(3),
	[BPF_REG_5] = A64_R(4),
	/* callee saved registers that in-kernel function will preserve */
	[BPF_REG_6] = A64_R(19),
	[BPF_REG_7] = A64_R(20),
	[BPF_REG_8] = A64_R(21),
	[BPF_REG_9] = A64_R(22),
	/* read-only frame pointer to access stack */
	[BPF_REG_FP] = A64_R(25),
	/* callee saved register for the pointer to the stack in arena */
	[BPF_REG_ARENA_SP] = A64_R(23),
	/* temporary registers for BPF JIT */
	[TMP_REG_1] = A64_R(10),
	[TMP_REG_2] = A64_R(11),
	[TMP_REG_3] = A64_R(12),
	/* tail_call_cnt_ptr */
	[TCCNT_PTR] = A64_R(26),
	/* temporary register for blinding constants */
	[BPF_REG_AX] = A64_R(9),
	/* callee saved register for private stack pointer */
	[PRIVATE_SP] = A64_R(27),
	/* callee saved register for kern_vm_start address */
	[ARENA_VM_START] = A64_R(28),
	/* callee saved register for the state of may_goto */
	[MAY_GOTO_STATE] = A64_R(24),
};

struct jit_ctx {
	const struct bpf_prog *prog;
	int idx;
	int epilogue_offset;
	int *offset;
	int exentry_idx;
	int ldxr_idx;		/* of the last LL/SC loop */
	int *landing_ex;	/* the extable entry of each landing, see build_landings() */
	int landing_idx;
	int nr_used_callee_reg;
	u8 used_callee_reg[9]; /* see find_used_callee_regs() */
	__le32 *image;
	__le32 *ro_image;
	u32 stack_size;
	u16 stack_arg_size;
	u32 fp_off; /* BPF_FP - A64_SP */
	u64 user_vm_start;
	u64 arena_vm_start;
	bool short_frame; /* see build_short_prologue() */
	bool fp_used;
	bool priv_sp_used;
	bool write;
	unsigned long *tb;
};

struct bpf_plt {
	u32 insn_ldr; /* load target */
	u32 insn_br;  /* branch to target */
	u64 target;   /* target value */
};

#define PLT_TARGET_SIZE   sizeof_field(struct bpf_plt, target)
#define PLT_TARGET_OFFSET offsetof(struct bpf_plt, target)

/* Memory size/value to protect private stack overflow/underflow */
#define PRIV_STACK_GUARD_SZ    16
#define PRIV_STACK_GUARD_VAL   0xEB9F12345678eb9fULL

static inline void emit(const u32 insn, struct jit_ctx *ctx)
{
	if (ctx->image != NULL && ctx->write)
		ctx->image[ctx->idx] = cpu_to_le32(insn);

	ctx->idx++;
}

static inline void emit_u32_data(const u32 data, struct jit_ctx *ctx)
{
	if (ctx->image != NULL && ctx->write)
		ctx->image[ctx->idx] = (__force __le32)data;

	ctx->idx++;
}

/*
 * A 32-bit immediate, sign extended for the 64-bit variant: one movz, movn or
 * orr where one encodes it, else a movz or movn and a movk.
 */
static inline void emit_a64_mov_i(const int is64, const int reg,
				  const s32 val, struct jit_ctx *ctx)
{
	u16 hi = val >> 16;
	u16 lo = val & 0xffff;
	u32 insn;

	if (hi == 0xffff) {
		emit(A64_MOVN(is64, reg, (u16)~lo, 0), ctx);
		return;
	}
	if (!hi) {
		emit(A64_MOVZ(is64, reg, lo, 0), ctx);
		return;
	}
	/* The 64-bit variant has the upper half set or clear with the sign */
	if (!lo && (!is64 || !(hi & 0x8000))) {
		emit(A64_MOVZ(is64, reg, hi, 16), ctx);
		return;
	}
	if (lo == 0xffff && (!is64 || (hi & 0x8000))) {
		emit(A64_MOVN(is64, reg, (u16)~hi, 16), ctx);
		return;
	}

	insn = A64_ORR_I(is64, reg, A64_ZR, val);
	if (insn != AARCH64_BREAK_FAULT) {
		emit(insn, ctx);
		return;
	}

	if (hi & 0x8000) {
		emit(A64_MOVN(is64, reg, (u16)~hi, 16), ctx);
		emit(A64_MOVK(is64, reg, lo, 0), ctx);
	} else {
		emit(A64_MOVZ(is64, reg, lo, 0), ctx);
		emit(A64_MOVK(is64, reg, hi, 16), ctx);
	}
}

static inline void emit_a64_mul(const bool is64, const u8 dst, const u8 src,
				const s16 off, struct jit_ctx *ctx)
{
	if (is64 && off == BPF_UHMUL)
		emit(A64_UMULH(dst, dst, src), ctx);
	else if (is64 && off == BPF_SHMUL)
		emit(A64_SMULH(dst, dst, src), ctx);
	else
		emit(A64_MUL(is64, dst, dst, src), ctx);
}

static int i64_i16_blocks(const u64 val, bool inverse)
{
	return (((val >>  0) & 0xffff) != (inverse ? 0xffff : 0x0000)) +
	       (((val >> 16) & 0xffff) != (inverse ? 0xffff : 0x0000)) +
	       (((val >> 32) & 0xffff) != (inverse ? 0xffff : 0x0000)) +
	       (((val >> 48) & 0xffff) != (inverse ? 0xffff : 0x0000));
}

static inline void emit_a64_mov_i64(const int reg, const u64 val,
				    struct jit_ctx *ctx)
{
	u64 nrm_tmp = val, rev_tmp = ~val;
	bool inverse;
	u32 insn;
	int shift, blocks;

	if (!(nrm_tmp >> 32))
		return emit_a64_mov_i(0, reg, (u32)val, ctx);
	if ((s64)(s32)val == (s64)val)
		return emit_a64_mov_i(1, reg, (s32)val, ctx);

	/* A bitmask immediate in a single orr */
	insn = A64_ORR_I(1, reg, A64_ZR, val);
	if (insn != AARCH64_BREAK_FAULT)
		return emit(insn, ctx);

	/*
	 * A 16-bit chunk occurring more than once whose replication is a
	 * bitmask immediate comes from one orr, with a movk for each of
	 * the other chunks, when that beats the moves of the chunks.
	 */
	blocks = min(i64_i16_blocks(nrm_tmp, true), i64_i16_blocks(nrm_tmp, false));
	for (shift = 0; shift < 64; shift += 16) {
		u16 chunk = val >> shift;
		int i, n = 0;

		for (i = 0; i < 64; i += 16)
			n += (u16)(val >> i) == chunk;
		if (n < 2 || 1 + 4 - n >= blocks)
			continue;
		insn = A64_ORR_I(1, reg, A64_ZR, chunk * 0x0001000100010001ULL);
		if (insn == AARCH64_BREAK_FAULT)
			continue;
		emit(insn, ctx);
		for (i = 0; i < 64; i += 16)
			if ((u16)(val >> i) != chunk)
				emit(A64_MOVK(1, reg, (u16)(val >> i), i), ctx);
		return;
	}

	inverse = i64_i16_blocks(nrm_tmp, true) < i64_i16_blocks(nrm_tmp, false);
	shift = max(round_down((inverse ? (fls64(rev_tmp) - 1) :
					  (fls64(nrm_tmp) - 1)), 16), 0);
	if (inverse)
		emit(A64_MOVN(1, reg, (rev_tmp >> shift) & 0xffff, shift), ctx);
	else
		emit(A64_MOVZ(1, reg, (nrm_tmp >> shift) & 0xffff, shift), ctx);
	shift -= 16;
	while (shift >= 0) {
		if (((nrm_tmp >> shift) & 0xffff) != (inverse ? 0xffff : 0x0000))
			emit(A64_MOVK(1, reg, (nrm_tmp >> shift) & 0xffff, shift), ctx);
		shift -= 16;
	}
}

static inline void emit_bti(u32 insn, struct jit_ctx *ctx)
{
	if (IS_ENABLED(CONFIG_ARM64_BTI_KERNEL))
		emit(insn, ctx);
}

static inline void emit_kcfi(u32 hash, struct jit_ctx *ctx)
{
	if (IS_ENABLED(CONFIG_CFI))
		emit_u32_data(hash, ctx);
}

/*
 * Kernel addresses in the vmalloc space use at most 48 bits, and the
 * remaining bits are guaranteed to be 0x1. So we can compose the address
 * with a fixed length movn/movk/movk sequence.
 */
static inline void emit_addr_mov_i64(const int reg, const u64 val,
				     struct jit_ctx *ctx)
{
	u64 tmp = val;
	int shift = 0;

	emit(A64_MOVN(1, reg, ~tmp & 0xffff, shift), ctx);
	while (shift < 32) {
		tmp >>= 16;
		shift += 16;
		emit(A64_MOVK(1, reg, tmp & 0xffff, shift), ctx);
	}
}

static bool should_emit_indirect_call(long target, const struct jit_ctx *ctx)
{
	long offset;

	/* when ctx->ro_image is not allocated or the target is unknown,
	 * emit indirect call
	 */
	if (!ctx->ro_image || !target)
		return true;

	offset = target - (long)&ctx->ro_image[ctx->idx];
	return offset < -SZ_128M || offset >= SZ_128M;
}

static void emit_direct_call(u64 target, struct jit_ctx *ctx)
{
	u32 insn;
	unsigned long pc;

	pc = (unsigned long)&ctx->ro_image[ctx->idx];
	insn = aarch64_insn_gen_branch_imm(pc, target, AARCH64_INSN_BRANCH_LINK);
	emit(insn, ctx);
}

static void emit_indirect_call(u64 target, struct jit_ctx *ctx)
{
	u8 tmp;

	tmp = bpf2a64[TMP_REG_1];
	emit_addr_mov_i64(tmp, target, ctx);
	emit(A64_BLR(tmp), ctx);
}

static void emit_call(u64 target, struct jit_ctx *ctx)
{
	if (should_emit_indirect_call((long)target, ctx))
		emit_indirect_call(target, ctx);
	else
		emit_direct_call(target, ctx);
}

static inline int bpf2a64_offset(int bpf_insn, int off,
				 const struct jit_ctx *ctx)
{
	/* BPF JMP offset is relative to the next instruction */
	bpf_insn++;
	/*
	 * A branch back counts from itself, as the offsets from the next
	 * instruction on are not yet those of this pass.
	 */
	if (off < 0)
		return ctx->offset[bpf_insn + off] - ctx->idx;
	/*
	 * Whereas arm64 branch instructions encode the offset
	 * from the branch itself, so we must subtract 1 from the
	 * instruction offset.
	 */
	return ctx->offset[bpf_insn + off] - (ctx->offset[bpf_insn] - 1);
}

static void jit_fill_hole(void *area, unsigned int size)
{
	__le32 *ptr;
	/* We are guaranteed to have aligned memory. */
	for (ptr = area; size >= sizeof(u32); size -= sizeof(u32))
		*ptr++ = cpu_to_le32(AARCH64_BREAK_FAULT);
}

int bpf_arch_text_invalidate(void *dst, size_t len)
{
	if (!aarch64_insn_set(dst, AARCH64_BREAK_FAULT, len))
		return -EINVAL;

	return 0;
}

static inline int epilogue_offset(const struct jit_ctx *ctx)
{
	int to = ctx->epilogue_offset;
	int from = ctx->idx;

	return to - from;
}

static bool is_addsub_imm(u32 imm)
{
	/* Either imm12 or shifted imm12. */
	return !(imm & ~0xfff) || !(imm & ~0xfff000);
}

static inline void emit_a64_add_i(const bool is64, const int dst, const int src,
				  const int tmp, const s32 imm, struct jit_ctx *ctx)
{
	if (is_addsub_imm(imm)) {
		emit(A64_ADD_I(is64, dst, src, imm), ctx);
	} else if (is_addsub_imm(-(u32)imm)) {
		emit(A64_SUB_I(is64, dst, src, -imm), ctx);
	} else {
		emit_a64_mov_i(is64, tmp, imm, ctx);
		emit(A64_ADD(is64, dst, src, tmp), ctx);
	}
}

/*
 * There are 3 types of AArch64 LDR/STR (immediate) instruction:
 * Post-index, Pre-index, Unsigned offset.
 *
 * For BPF ldr/str, the "unsigned offset" type is sufficient.
 *
 * "Unsigned offset" type LDR(immediate) format:
 *
 *    3                   2                   1                   0
 *  1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |x x|1 1 1 0 0 1 0 1|         imm12         |    Rn   |    Rt   |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * scale
 *
 * "Unsigned offset" type STR(immediate) format:
 *    3                   2                   1                   0
 *  1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0 9 8 7 6 5 4 3 2 1 0
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * |x x|1 1 1 0 0 1 0 0|         imm12         |    Rn   |    Rt   |
 * +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
 * scale
 *
 * The offset is calculated from imm12 and scale in the following way:
 *
 * offset = (u64)imm12 << scale
 */
static bool is_lsi_offset(int offset, int scale)
{
	if (offset < 0)
		return false;

	if (offset > (0xFFF << scale))
		return false;

	if (offset & ((1 << scale) - 1))
		return false;

	return true;
}

/* The unscaled forms take a signed 9-bit byte offset instead */
static bool is_lsu_offset(int offset)
{
	return offset >= -SZ_256 && offset < SZ_256;
}

/* The A64 size of a BPF load or store, and the scale of its offset */
static enum aarch64_insn_size_type a64_ldst_size(const u8 code, int *scale)
{
	switch (BPF_SIZE(code)) {
	case BPF_B:
		*scale = 0;
		return AARCH64_INSN_SIZE_8;
	case BPF_H:
		*scale = 1;
		return AARCH64_INSN_SIZE_16;
	case BPF_W:
		*scale = 2;
		return AARCH64_INSN_SIZE_32;
	default:
		*scale = 3;
		return AARCH64_INSN_SIZE_64;
	}
}

/* The forms of a load or store: scaled unsigned immediate, unscaled, register offset */
enum a64_ldst_form { A64_LDST_IMM, A64_LDST_UNSCALED, A64_LDST_REG };

/* The A64 type of a BPF load or store in the given form */
static enum aarch64_insn_ldst_type a64_ldst_type(const u8 code, enum a64_ldst_form form)
{
	static const enum aarch64_insn_ldst_type types[][3] = {
		[A64_LDST_IMM] = {
			AARCH64_INSN_LDST_LOAD_IMM_OFFSET,
			AARCH64_INSN_LDST_SIGNED_LOAD_IMM_OFFSET,
			AARCH64_INSN_LDST_STORE_IMM_OFFSET,
		},
		[A64_LDST_UNSCALED] = {
			AARCH64_INSN_LDST_LOAD_UNSCALED_IMM_OFFSET,
			AARCH64_INSN_LDST_SIGNED_LOAD_UNSCALED_IMM_OFFSET,
			AARCH64_INSN_LDST_STORE_UNSCALED_IMM_OFFSET,
		},
		[A64_LDST_REG] = {
			AARCH64_INSN_LDST_LOAD_REG_OFFSET,
			AARCH64_INSN_LDST_SIGNED_LOAD_REG_OFFSET,
			AARCH64_INSN_LDST_STORE_REG_OFFSET,
		},
	};

	if (BPF_CLASS(code) != BPF_LDX)
		return types[form][2];
	if (BPF_MODE(code) == BPF_MEMSX || BPF_MODE(code) == BPF_PROBE_MEMSX ||
	    BPF_MODE(code) == BPF_PROBE_MEM32SX)
		return types[form][1];
	return types[form][0];
}

/*
 * Load or store of a BPF access size at rn + off, from the (private) stack
 * pointer with the frame size added for the frame pointer, which the register
 * offset form keeps.
 */
static void emit_ldst(const u8 code, const u8 rt, const u8 rn, const s32 off,
		      const u8 tmp, struct jit_ctx *ctx)
{
	enum aarch64_insn_size_type size;
	enum aarch64_insn_ldst_type type;
	s32 off_adj = off;
	u8 rn_adj = rn;
	int scale;

	size = a64_ldst_size(code, &scale);
	if (rn == bpf2a64[BPF_REG_FP]) {
		if (ctx->priv_sp_used) {
			rn_adj = bpf2a64[PRIVATE_SP];
			off_adj += ctx->stack_size;
		} else {
			rn_adj = A64_SP;
			off_adj += ctx->fp_off;
		}
	}

	if (is_lsi_offset(off_adj, scale)) {
		type = a64_ldst_type(code, A64_LDST_IMM);
		emit(aarch64_insn_gen_load_store_imm(rt, rn_adj, off_adj, size, type), ctx);
	} else if (is_lsu_offset(off_adj)) {
		type = a64_ldst_type(code, A64_LDST_UNSCALED);
		emit(aarch64_insn_gen_load_store_unscaled(rt, rn_adj, off_adj, size, type), ctx);
	} else if (rn_adj == A64_SP && ctx->short_frame) {
		type = a64_ldst_type(code, A64_LDST_IMM);
		emit(A64_ADD_I(1, tmp, A64_SP, off_adj), ctx);
		emit(aarch64_insn_gen_load_store_imm(rt, tmp, 0, size, type), ctx);
	} else {
		type = a64_ldst_type(code, A64_LDST_REG);
		emit_a64_mov_i(1, tmp, off, ctx);
		emit(aarch64_insn_gen_load_store_reg(rt, rn, tmp, AARCH64_INSN_EXTEND_UXTX,
						     0, size, type), ctx);
	}
}

/*
 * Load or store at the arena base, plus off added into tmp_addr, plus reg zero
 * extended from 32 bits in the access, which keeps it in the arena and its
 * guard whatever the upper bits of reg hold.
 */
static void emit_arena_ldst(const u8 code, const u8 rt, const u8 reg, const s32 off,
			    const u8 tmp_addr, const u8 tmp, struct jit_ctx *ctx)
{
	u8 base = bpf2a64[ARENA_VM_START];
	int scale;

	if (off) {
		emit_a64_add_i(1, tmp_addr, base, tmp, off, ctx);
		base = tmp_addr;
	}
	emit(aarch64_insn_gen_load_store_reg(rt, base, reg, AARCH64_INSN_EXTEND_UXTW,
					     0, a64_ldst_size(code, &scale),
					     a64_ldst_type(code, A64_LDST_REG)), ctx);
}

/*
 * Compare against C - 1 or C + 1 with the adjusted condition when C does not
 * encode, for the masks and powers of two plus one that LLVM's x >= C to
 * x > C - 1 and x <= C to x < C + 1 bring here.
 */
static bool adjust_cmp_imm(u8 *op, s32 *imm)
{
	s64 c = *imm;
	u8 new_op;

	switch (*op) {
	case BPF_JLT:
	case BPF_JGE:
		if (!c)
			return false;
		fallthrough;
	case BPF_JSLT:
	case BPF_JSGE:
		c--;
		break;
	case BPF_JGT:
	case BPF_JLE:
		if (c == -1)
			return false;
		fallthrough;
	case BPF_JSGT:
	case BPF_JSLE:
		c++;
		break;
	default:
		return false;
	}
	/* Past a signed limit the neighbor does not fit the 32-bit immediate */
	if (c != (s32)c || (!is_addsub_imm(c) && !is_addsub_imm(-(u32)c)))
		return false;

	switch (*op) {
	case BPF_JLT:
		new_op = BPF_JLE;
		break;
	case BPF_JGE:
		new_op = BPF_JGT;
		break;
	case BPF_JSLT:
		new_op = BPF_JSLE;
		break;
	case BPF_JSGE:
		new_op = BPF_JSGT;
		break;
	case BPF_JGT:
		new_op = BPF_JGE;
		break;
	case BPF_JLE:
		new_op = BPF_JLT;
		break;
	case BPF_JSGT:
		new_op = BPF_JSGE;
		break;
	default:
		new_op = BPF_JSLT;
		break;
	}
	*op = new_op;
	*imm = c;
	return true;
}

/*
 * The bit that a sign test, an unsigned 32-bit compare at the sign bit or a
 * single bit test checks, with *nonzero set if it branches on a set bit, or -1.
 */
static int tb_bit(u8 op, bool is64, s32 imm, bool *nonzero)
{
	const int sign = is64 ? 63 : 31;
	u64 mask;

	switch (op) {
	case BPF_JSLT:
	case BPF_JSGE:
		/* x < 0, x >= 0 */
		if (imm)
			return -1;
		*nonzero = op == BPF_JSLT;
		return sign;
	case BPF_JSGT:
	case BPF_JSLE:
		/* x > -1, x <= -1 */
		if (imm != -1)
			return -1;
		*nonzero = op == BPF_JSLE;
		return sign;
	case BPF_JGT:
	case BPF_JLE:
		/* x > 0x7fffffff, x <= 0x7fffffff in 32 bits */
		if (is64 || imm != 0x7fffffff)
			return -1;
		*nonzero = op == BPF_JGT;
		return 31;
	case BPF_JGE:
	case BPF_JLT:
		/* x >= 0x80000000, x < 0x80000000 in 32 bits */
		if (is64 || imm != INT_MIN)
			return -1;
		*nonzero = op == BPF_JGE;
		return 31;
	case BPF_JSET:
		mask = is64 ? (u64)(s64)imm : (u32)imm;
		if (!is_power_of_2(mask))
			return -1;
		*nonzero = true;
		return ilog2(mask);
	default:
		return -1;
	}
}

/*
 * Pass 1 takes the compare and branch for every test and the indirect form for
 * every call, no later layout is longer, so a test within reach of the test bit
 * and branch there is within reach in every image.
 */
static void find_tb(struct jit_ctx *ctx)
{
	const struct bpf_prog *prog = ctx->prog;
	bool nonzero;
	int i, d;

	for (i = 0; i < prog->len; i++) {
		const struct bpf_insn *insn = &prog->insnsi[i];
		const u8 class = BPF_CLASS(insn->code);

		if ((class != BPF_JMP && class != BPF_JMP32) ||
		    BPF_SRC(insn->code) != BPF_K)
			continue;
		if (tb_bit(BPF_OP(insn->code), class == BPF_JMP, insn->imm, &nonzero) < 0)
			continue;
		d = ctx->offset[i + 1 + insn->off] - (ctx->offset[i + 1] - 1);
		if (d >= -SZ_8K && d < SZ_8K)
			__set_bit(i, ctx->tb);
	}
}

static bool emit_tb(bool nonzero, u8 reg, int bit, int i, s16 off, struct jit_ctx *ctx)
{
	int jmp_offset;

	if (!test_bit(i, ctx->tb))
		return false;
	jmp_offset = bpf2a64_offset(i, off, ctx);
	if (nonzero)
		emit(A64_TBNZ(reg, bit, jmp_offset), ctx);
	else
		emit(A64_TBZ(reg, bit, jmp_offset), ctx);
	return true;
}

/*
 * dst *= 2^n, 2^n + 1 or 2^n - 1, negated or, but for -(2^n + 1), times 2^m,
 * in at most two shifts, adds or subs of two cycles, never slower than the
 * mul. The low 32 bits of the product are those of the signed or unsigned imm.
 */
static bool emit_mul_const(bool is64, u8 dst, u8 tmp, s32 imm, struct jit_ctx *ctx)
{
	u64 c = imm < 0 ? -(u64)(s64)imm : imm;
	int tz, n;

	switch (imm) {
	case 0:
		emit_a64_mov_i(is64, dst, 0, ctx);
		return true;
	case 1:
		/* The 32-bit variant still zero extends */
		if (!is64)
			emit(A64_MOV(0, dst, dst), ctx);
		return true;
	case -1:
		emit(A64_NEG(is64, dst, dst), ctx);
		return true;
	}
	/* The odd part of the magnitude and the power of two taken off it */
	tz = __ffs(c);
	c >>= tz;
	if (c == 1) {
		if (imm > 0)
			emit(A64_LSL(is64, dst, dst, tz), ctx);
		else
			emit(A64_SUB_LSL(is64, dst, A64_ZR, dst, tz), ctx);
		return true;
	}
	if (imm > 0) {
		if (is_power_of_2(c - 1)) {
			n = ilog2(c - 1);
			/* The add of two cycles and the shift, three */
			if (n > 4 && tz)
				return false;
			emit(A64_ADD_LSL(is64, dst, dst, dst, n), ctx);
			if (tz)
				emit(A64_LSL(is64, dst, dst, tz), ctx);
			return true;
		}
		if (is_power_of_2(c + 1)) {
			n = ilog2(c + 1);
			/* The shift and the sub of two cycles, three */
			if (tz > 4)
				return false;
			emit(A64_LSL(is64, tmp, dst, n + tz), ctx);
			emit(A64_SUB_LSL(is64, dst, tmp, dst, tz), ctx);
			return true;
		}
	} else {
		if (is_power_of_2(c + 1)) {
			n = ilog2(c + 1);
			if (!tz) {
				emit(A64_SUB_LSL(is64, dst, dst, dst, n), ctx);
				return true;
			}
			/* The shift and the sub of two cycles, three */
			if (n + tz > 4)
				return false;
			emit(A64_LSL(is64, tmp, dst, tz), ctx);
			emit(A64_SUB_LSL(is64, dst, tmp, dst, n + tz), ctx);
			return true;
		}
		if (!tz && is_power_of_2(c - 1)) {
			n = ilog2(c - 1);
			/* The add of two cycles and the neg, three */
			if (n > 4)
				return false;
			emit(A64_ADD_LSL(is64, dst, dst, dst, n), ctx);
			emit(A64_NEG(is64, dst, dst), ctx);
			return true;
		}
	}
	return false;
}

/* generated main prog prologue:
 *      bti c // if CONFIG_ARM64_BTI_KERNEL
 *      mov x9, lr
 *      nop  // POKE_OFFSET
 *      paciasp // if CONFIG_ARM64_PTR_AUTH_KERNEL
 *      stp x29, lr, [sp, #-16]!
 *      mov x29, sp
 *      stp xzr, x26, [sp, #-16]!
 *      mov x26, sp
 *      // PROLOGUE_OFFSET
 *	// save callee-saved registers
 */
static void prepare_bpf_tail_call_cnt(struct jit_ctx *ctx)
{
	const bool is_main_prog = !bpf_is_subprog(ctx->prog);
	const u8 ptr = bpf2a64[TCCNT_PTR];

	if (is_main_prog) {
		/* Initialize tail_call_cnt. */
		emit(A64_PUSH(A64_ZR, ptr, A64_SP), ctx);
		emit(A64_MOV(1, ptr, A64_SP), ctx);
	} else
		emit(A64_PUSH(ptr, ptr, A64_SP), ctx);
}

static bool insn_is_mov_fp(const struct bpf_insn *insn)
{
	return insn->code == (BPF_ALU64 | BPF_MOV | BPF_X) && insn->src_reg == BPF_REG_FP &&
	       !insn->off && !insn->imm;
}

/* In a short frame A64_SP does for accesses to the stack and for copies of the pointer */
static bool insn_needs_fp(const struct jit_ctx *ctx, const struct bpf_insn *insn)
{
	if (insn->dst_reg != BPF_REG_FP && insn->src_reg != BPF_REG_FP)
		return false;
	if (!ctx->short_frame)
		return true;

	switch (BPF_CLASS(insn->code)) {
	case BPF_LDX:
		return BPF_MODE(insn->code) != BPF_MEM && BPF_MODE(insn->code) != BPF_MEMSX;
	case BPF_ST:
		return BPF_MODE(insn->code) != BPF_MEM;
	case BPF_STX:
		return insn->src_reg == BPF_REG_FP ||
		       (BPF_MODE(insn->code) != BPF_MEM && BPF_MODE(insn->code) != BPF_ATOMIC);
	}
	return !insn_is_mov_fp(insn);
}

static void find_used_callee_regs(struct jit_ctx *ctx)
{
	int i;
	const struct bpf_prog *prog = ctx->prog;
	const struct bpf_insn *insn = &prog->insnsi[0];
	int reg_used = 0;

	for (i = 0; i < prog->len; i++, insn++) {
		if (insn->dst_reg == BPF_REG_6 || insn->src_reg == BPF_REG_6)
			reg_used |= 1;

		if (insn->dst_reg == BPF_REG_7 || insn->src_reg == BPF_REG_7)
			reg_used |= 2;

		if (insn->dst_reg == BPF_REG_8 || insn->src_reg == BPF_REG_8)
			reg_used |= 4;

		if (insn->dst_reg == BPF_REG_9 || insn->src_reg == BPF_REG_9)
			reg_used |= 8;

		if (insn_needs_fp(ctx, insn)) {
			ctx->fp_used = true;
			reg_used |= 16;
		}

		/* other functions take the state from the caller and return it */
		if (insn_is_may_goto_mov(insn) && insn->dst_reg == BPF_REG_AX &&
		    (insn->off == BPF_MAY_GOTO_INIT || insn->off == BPF_MAY_GOTO_FILL))
			reg_used |= 32;
	}

	i = 0;
	if (reg_used & 1)
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_6];

	if (reg_used & 2)
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_7];

	if (reg_used & 4)
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_8];

	if (reg_used & 8)
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_9];

	if (reg_used & 16) {
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_FP];
		if (ctx->priv_sp_used)
			ctx->used_callee_reg[i++] = bpf2a64[PRIVATE_SP];
	}

	if (reg_used & 32)
		ctx->used_callee_reg[i++] = bpf2a64[MAY_GOTO_STATE];

	if (bpf_prog_sets_arena_base(prog))
		ctx->used_callee_reg[i++] = bpf2a64[ARENA_VM_START];

	/* subprogs get it from the caller and leave it as it was, unless the kernel calls them */
	if (prog->aux->arena_stack_size &&
	    (!bpf_is_subprog(prog) || prog->aux->arena_stack_entry))
		ctx->used_callee_reg[i++] = bpf2a64[BPF_REG_ARENA_SP];

	ctx->nr_used_callee_reg = i;
}

/* Save callee-saved registers */
static void push_callee_regs(struct jit_ctx *ctx)
{
	int reg1, reg2, i;

	find_used_callee_regs(ctx);
	for (i = 0; i + 1 < ctx->nr_used_callee_reg; i += 2) {
		reg1 = ctx->used_callee_reg[i];
		reg2 = ctx->used_callee_reg[i + 1];
		emit(A64_PUSH(reg1, reg2, A64_SP), ctx);
	}
	if (i < ctx->nr_used_callee_reg) {
		reg1 = ctx->used_callee_reg[i];
		/* keep SP 16-byte aligned */
		emit(A64_PUSH(reg1, A64_ZR, A64_SP), ctx);
	}
}

/* Restore callee-saved registers */
static void pop_callee_regs(struct jit_ctx *ctx)
{
	int reg1, reg2, i;

	i = ctx->nr_used_callee_reg - 1;
	if (ctx->nr_used_callee_reg % 2 != 0) {
		reg1 = ctx->used_callee_reg[i];
		emit(A64_POP(reg1, A64_ZR, A64_SP), ctx);
		i--;
	}
	while (i > 0) {
		reg1 = ctx->used_callee_reg[i - 1];
		reg2 = ctx->used_callee_reg[i];
		emit(A64_POP(reg1, reg2, A64_SP), ctx);
		i -= 2;
	}
}

static void emit_percpu_ptr(const u8 dst_reg, void __percpu *ptr,
			    struct jit_ctx *ctx)
{
	const u8 tmp = bpf2a64[TMP_REG_1];

	emit_a64_mov_i64(dst_reg, (__force const u64)ptr, ctx);
	if (cpus_have_cap(ARM64_HAS_VIRT_HOST_EXTN))
		emit(A64_MRS_TPIDR_EL2(tmp), ctx);
	else
		emit(A64_MRS_TPIDR_EL1(tmp), ctx);
	emit(A64_ADD(1, dst_reg, dst_reg, tmp), ctx);
}

#define BTI_INSNS (IS_ENABLED(CONFIG_ARM64_BTI_KERNEL) ? 1 : 0)
#define PAC_INSNS (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL) ? 1 : 0)

/* Offset of nop instruction in bpf prog entry to be poked */
#define POKE_OFFSET (BTI_INSNS + 1)

/* Tail call offset to jump into */
#define PROLOGUE_OFFSET (BTI_INSNS + 2 + PAC_INSNS + 4)

/* The most that the first pair of a short frame can take from A64_SP and give back */
#define SHORT_FRAME_STEP	496
#define SHORT_FRAME_REGS	(6 * 16)

static void plan_short_frame(struct jit_ctx *ctx)
{
	const struct bpf_prog *prog = ctx->prog;
	const struct bpf_insn *insn;
	int i;

	ctx->short_frame = prog->aux->direct_calls_only && !prog->aux->tail_call_reachable &&
			   !ctx->priv_sp_used && !ctx->stack_arg_size &&
			   round_up(prog->aux->stack_depth, 16) + SHORT_FRAME_REGS < SZ_4K;

	for (i = 0, insn = prog->insnsi; i < prog->len; i++, insn++) {
		/* The arguments of the caller are above the frame record */
		if (insn->src_reg == BPF_REG_PARAMS)
			ctx->short_frame = false;
	}
}

/* The registers of a short frame, from A64_SP up. Returns how many pairs */
static int short_frame_regs(const struct jit_ctx *ctx, u8 *regs)
{
	int i, n = 0;

	regs[n++] = A64_FP;
	regs[n++] = A64_LR;
	for (i = 0; i < ctx->nr_used_callee_reg; i++)
		regs[n++] = ctx->used_callee_reg[i];
	if (n % 2)
		regs[n++] = A64_ZR;
	return n / 2;
}

/*
 * For a subprog that only calls of its program enter, and that has nothing to
 * do with tail calls and with arguments on the stack:
 *
 *                         high
 * original A64_SP =>     +-----+ <= (BPF_FP)
 *                        | ... | BPF prog stack
 *                        +-----+
 *                        | ... | callee saved registers
 *                        +-----+
 *                        |FP/LR|
 * A64_SP, A64_FP =>      +-----+
 *                          low
 */
static void build_short_prologue(struct jit_ctx *ctx)
{
	u8 regs[SHORT_FRAME_REGS / 8];
	int i, pairs, step;

	find_used_callee_regs(ctx);
	pairs = short_frame_regs(ctx, regs);
	ctx->fp_off = ctx->stack_size + pairs * 16;

	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL))
		emit(A64_PACIASP, ctx);

	step = ctx->fp_off;
	if (step > SHORT_FRAME_STEP) {
		emit(A64_SUB_I(1, A64_SP, A64_SP, ctx->stack_size), ctx);
		step -= ctx->stack_size;
	}
	emit(A64_LS_PAIR(regs[0], regs[1], A64_SP, -step, STORE, PRE_INDEX), ctx);
	emit(A64_MOV(1, A64_FP, A64_SP), ctx);
	for (i = 1; i < pairs; i++)
		emit(A64_STP(regs[2 * i], regs[2 * i + 1], A64_SP, i * 16), ctx);

	if (ctx->fp_used)
		emit(A64_ADD_I(1, bpf2a64[BPF_REG_FP], A64_SP, ctx->fp_off), ctx);
}

/* All is as it was at the entry, but for the registers that the caller saves */
static void leave_short_frame(struct jit_ctx *ctx)
{
	u8 regs[SHORT_FRAME_REGS / 8];
	int i, pairs, step;

	pairs = short_frame_regs(ctx, regs);
	step = ctx->fp_off > SHORT_FRAME_STEP ? pairs * 16 : ctx->fp_off;

	for (i = pairs - 1; i > 0; i--)
		emit(A64_LDP(regs[2 * i], regs[2 * i + 1], A64_SP, i * 16), ctx);
	emit(A64_LS_PAIR(regs[0], regs[1], A64_SP, step, LOAD, POST_INDEX), ctx);
	if (ctx->fp_off > step)
		emit(A64_ADD_I(1, A64_SP, A64_SP, ctx->fp_off - step), ctx);

	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL))
		emit(A64_AUTIASP, ctx);
}

static int build_prologue(struct jit_ctx *ctx, bool ebpf_from_cbpf, void *cfi_stub)
{
	const struct bpf_prog *prog = ctx->prog;
	const bool is_main_prog = !bpf_is_subprog(prog);
	const u8 fp = bpf2a64[BPF_REG_FP];
	const u8 arena_vm_base = bpf2a64[ARENA_VM_START];
	const u8 priv_sp = bpf2a64[PRIVATE_SP];
	void __percpu *priv_stack_ptr;
	int cur_offset;

	/*
	 * BPF prog stack layout
	 *
	 *                         high
	 * original A64_SP =>   0:+-----+ BPF prologue
	 *                        |FP/LR|
	 * current A64_FP =>  -16:+-----+
	 *                        | ... | callee saved registers
	 * BPF fp register => -64:+-----+ <= (BPF_FP)
	 *                        |     |
	 *                        | ... | BPF prog stack
	 *                        |     |
	 *                        +-----+ <= (BPF_FP - prog->aux->stack_depth)
	 *                        |RSVD | padding
	 *                        +-----+ <= (BPF_FP - ctx->stack_size)
	 *                        |     |
	 *                        | ... | outgoing stack args (9+, if any)
	 *                        |     |
	 * current A64_SP =>      +-----+
	 *                        |     |
	 *                        | ... | Function call stack
	 *                        |     |
	 *                        +-----+
	 *                          low
	 *
	 * Stack args 6-8 are passed in x5-x7, args 9+ at [SP].
	 * Incoming args 9+ are at [A64_FP + 16], [A64_FP + 24], ...
	 * (above the saved FP/LR pair pushed in the callee prologue).
	 */

	/* The kernel has no pointer to it */
	if (prog->aux->direct_calls_only)
		emit_kcfi(0, ctx);
	else if (cfi_stub)
		emit_kcfi(cfi_get_func_hash(cfi_stub), ctx);
	else
		emit_kcfi(is_main_prog ? cfi_bpf_hash : cfi_bpf_subprog_hash, ctx);
	const int idx0 = ctx->idx;

	/* bpf function may be invoked by 3 instruction types:
	 * 1. bl, attached via freplace to bpf prog via short jump
	 * 2. br, attached via freplace to bpf prog via long jump
	 * 3. blr, working as a function pointer, used by emit_call.
	 * So BTI_JC should used here to support both br and blr.
	 */
	emit_bti(A64_BTI_JC, ctx);

	emit(A64_MOV(1, A64_R(9), A64_LR), ctx);
	emit(A64_NOP, ctx);

	/* Stack must be multiples of 16B */
	ctx->stack_size = round_up(prog->aux->stack_depth, 16);

	if (ctx->short_frame) {
		build_short_prologue(ctx);
		return 0;
	}
	ctx->fp_off = ctx->stack_size + ctx->stack_arg_size;

	/* Sign lr */
	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL))
		emit(A64_PACIASP, ctx);

	/* Save FP and LR registers to stay align with ARM64 AAPCS */
	emit(A64_PUSH(A64_FP, A64_LR, A64_SP), ctx);
	emit(A64_MOV(1, A64_FP, A64_SP), ctx);

	prepare_bpf_tail_call_cnt(ctx);

	if (!ebpf_from_cbpf && is_main_prog) {
		cur_offset = ctx->idx - idx0;
		if (cur_offset != PROLOGUE_OFFSET) {
			pr_err_once("PROLOGUE_OFFSET = %d, expected %d!\n",
					cur_offset, PROLOGUE_OFFSET);
			return -1;
		}
		/* BTI landing pad for the tail call, done with a BR */
		emit_bti(A64_BTI_J, ctx);
	}
	push_callee_regs(ctx);

	if (ctx->fp_used) {
		if (ctx->priv_sp_used) {
			/* Set up private stack pointer */
			priv_stack_ptr = prog->aux->priv_stack_ptr + PRIV_STACK_GUARD_SZ;
			emit_percpu_ptr(priv_sp, priv_stack_ptr, ctx);
			emit(A64_ADD_I(1, fp, priv_sp, ctx->stack_size), ctx);
		} else {
			/* Set up BPF prog stack base register */
			emit(A64_MOV(1, fp, A64_SP), ctx);
		}
	}

	/* Set up function call stack */
	if (ctx->stack_size && !ctx->priv_sp_used)
		emit(A64_SUB_I(1, A64_SP, A64_SP, ctx->stack_size), ctx);

	if (ctx->stack_arg_size)
		emit(A64_SUB_I(1, A64_SP, A64_SP, ctx->stack_arg_size), ctx);

	if (bpf_prog_sets_arena_base(prog))
		emit_a64_mov_i64(arena_vm_base, bpf_arena_get_kern_vm_start(prog->aux->arena), ctx);

	return 0;
}

static int emit_bpf_tail_call(struct jit_ctx *ctx)
{
	/* bpf_tail_call(void *prog_ctx, struct bpf_array *array, u64 index) */
	const u8 r2 = bpf2a64[BPF_REG_2];
	const u8 r3 = bpf2a64[BPF_REG_3];

	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 prg = bpf2a64[TMP_REG_2];
	const u8 tcc = bpf2a64[TMP_REG_3];
	const u8 ptr = bpf2a64[TCCNT_PTR];
	size_t off;
	__le32 *branch1 = NULL;
	__le32 *branch2 = NULL;
	__le32 *branch3 = NULL;

	/* The struct offsets fit the immediate forms, the count fits cmp */
	BUILD_BUG_ON(offsetof(struct bpf_array, map.max_entries) % 4 ||
		     offsetof(struct bpf_array, map.max_entries) > 0xfff * 4);
	BUILD_BUG_ON(offsetof(struct bpf_array, ptrs) > 0xfff);
	BUILD_BUG_ON(offsetof(struct bpf_prog, bpf_func) % 8 ||
		     offsetof(struct bpf_prog, bpf_func) > 0xfff * 8);
	BUILD_BUG_ON(MAX_TAIL_CALL_CNT > 0xfff);

	/*
	 * if ((u32)index >= array->map.max_entries)
	 *     goto out;
	 */
	off = offsetof(struct bpf_array, map.max_entries);
	emit(A64_LDR32I(tmp, r2, off), ctx);
	emit(A64_CMP(0, r3, tmp), ctx);
	branch1 = ctx->image + ctx->idx;
	emit(A64_NOP, ctx);

	/*
	 * if ((*tail_call_cnt_ptr) >= MAX_TAIL_CALL_CNT)
	 *     goto out;
	 */
	emit(A64_LDR64I(tcc, ptr, 0), ctx);
	emit(A64_CMP_I(1, tcc, MAX_TAIL_CALL_CNT), ctx);
	branch2 = ctx->image + ctx->idx;
	emit(A64_NOP, ctx);

	/* (*tail_call_cnt_ptr)++; */
	emit(A64_ADD_I(1, tcc, tcc, 1), ctx);

	/* prog = array->ptrs[index];
	 * if (prog == NULL)
	 *     goto out;
	 */
	off = offsetof(struct bpf_array, ptrs);
	emit(A64_ADD_I(1, tmp, r2, off), ctx);
	emit(A64_LDR64_UXTW3(prg, tmp, r3), ctx);
	branch3 = ctx->image + ctx->idx;
	emit(A64_NOP, ctx);

	/* Update tail_call_cnt if the slot is populated. */
	emit(A64_STR64I(tcc, ptr, 0), ctx);

	if (ctx->stack_arg_size)
		emit(A64_ADD_I(1, A64_SP, A64_SP, ctx->stack_arg_size), ctx);

	/* restore SP */
	if (ctx->stack_size && !ctx->priv_sp_used)
		emit(A64_ADD_I(1, A64_SP, A64_SP, ctx->stack_size), ctx);

	pop_callee_regs(ctx);

	/* goto *(prog->bpf_func + prologue_offset); */
	off = offsetof(struct bpf_prog, bpf_func);
	emit(A64_LDR64I(tmp, prg, off), ctx);
	emit(A64_ADD_I(1, tmp, tmp, sizeof(u32) * PROLOGUE_OFFSET), ctx);
	emit(A64_BR(tmp), ctx);

	if (ctx->image) {
		off = &ctx->image[ctx->idx] - branch1;
		*branch1 = cpu_to_le32(A64_B_(A64_COND_CS, off));

		off = &ctx->image[ctx->idx] - branch2;
		*branch2 = cpu_to_le32(A64_B_(A64_COND_CS, off));

		off = &ctx->image[ctx->idx] - branch3;
		*branch3 = cpu_to_le32(A64_CBZ(1, prg, off));
	}

	return 0;
}

/* The register that has the address reg + off for an access without an offset */
static u8 emit_atomic_addr(u8 reg, s32 off, const u8 tmp, struct jit_ctx *ctx)
{
	if (reg == bpf2a64[BPF_REG_FP] && !ctx->fp_used) {
		emit(A64_ADD_I(1, tmp, A64_SP, ctx->fp_off + off), ctx);
		return tmp;
	}
	if (!off)
		return reg;
	emit_a64_add_i(1, tmp, reg, tmp, off, ctx);
	return tmp;
}

static int emit_atomic_ld_st(const struct bpf_insn *insn, struct jit_ctx *ctx)
{
	const s32 imm = insn->imm;
	const s16 off = insn->off;
	const u8 code = insn->code;
	const bool arena = BPF_MODE(code) == BPF_PROBE_ATOMIC;
	const u8 arena_vm_base = bpf2a64[ARENA_VM_START];
	const u8 dst = bpf2a64[insn->dst_reg];
	const u8 src = bpf2a64[insn->src_reg];
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 tmp2 = bpf2a64[TMP_REG_2];
	u8 reg;

	switch (imm) {
	case BPF_LOAD_ACQ:
		reg = src;
		break;
	case BPF_STORE_REL:
		reg = dst;
		break;
	default:
		pr_err_once("unknown atomic load/store op code %02x\n", imm);
		return -EINVAL;
	}

	/*
	 * The arena base with the offset first and the arena offset zero
	 * extended onto it, see emit_arena_ldst()
	 */
	if (arena) {
		u8 base = arena_vm_base;

		if (off) {
			emit_a64_add_i(1, tmp, base, tmp, off, ctx);
			base = tmp;
		}
		emit(A64_ADD_UXTW(tmp2, base, reg), ctx);
		reg = tmp2;
	} else {
		reg = emit_atomic_addr(reg, off, tmp, ctx);
	}

	switch (imm) {
	case BPF_LOAD_ACQ:
		switch (BPF_SIZE(code)) {
		case BPF_B:
			emit(A64_LDARB(dst, reg), ctx);
			break;
		case BPF_H:
			emit(A64_LDARH(dst, reg), ctx);
			break;
		case BPF_W:
			emit(A64_LDAR32(dst, reg), ctx);
			break;
		case BPF_DW:
			emit(A64_LDAR64(dst, reg), ctx);
			break;
		}
		break;
	case BPF_STORE_REL:
		switch (BPF_SIZE(code)) {
		case BPF_B:
			emit(A64_STLRB(src, reg), ctx);
			break;
		case BPF_H:
			emit(A64_STLRH(src, reg), ctx);
			break;
		case BPF_W:
			emit(A64_STLR32(src, reg), ctx);
			break;
		case BPF_DW:
			emit(A64_STLR64(src, reg), ctx);
			break;
		}
		break;
	default:
		pr_err_once("unexpected atomic load/store op code %02x\n",
			    imm);
		return -EINVAL;
	}

	return 0;
}

static int emit_lse_atomic(const struct bpf_insn *insn, struct jit_ctx *ctx)
{
	const u8 code = insn->code;
	const u8 arena_vm_base = bpf2a64[ARENA_VM_START];
	const u8 dst = bpf2a64[insn->dst_reg];
	const u8 src = bpf2a64[insn->src_reg];
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 tmp2 = bpf2a64[TMP_REG_2];
	const u8 tmp3 = bpf2a64[TMP_REG_3];
	const bool isdw = BPF_SIZE(code) == BPF_DW;
	const bool arena = BPF_MODE(code) == BPF_PROBE_ATOMIC;
	const s16 off = insn->off;
	u8 reg = dst;

	/*
	 * The arena base with the offset first and the arena offset zero
	 * extended onto it, see emit_arena_ldst()
	 */
	if (arena) {
		u8 base = arena_vm_base;

		if (off) {
			emit_a64_add_i(1, tmp, base, tmp, off, ctx);
			base = tmp;
		}
		emit(A64_ADD_UXTW(tmp3, base, reg), ctx);
		reg = tmp3;
	} else {
		reg = emit_atomic_addr(reg, off, tmp, ctx);
	}

	switch (insn->imm) {
	/* lock *(u32/u64 *)(dst_reg + off) <op>= src_reg */
	case BPF_ADD:
		emit(A64_STADD(isdw, reg, src), ctx);
		break;
	case BPF_AND:
		emit(A64_MVN(isdw, tmp2, src), ctx);
		emit(A64_STCLR(isdw, reg, tmp2), ctx);
		break;
	case BPF_OR:
		emit(A64_STSET(isdw, reg, src), ctx);
		break;
	case BPF_XOR:
		emit(A64_STEOR(isdw, reg, src), ctx);
		break;
	/* src_reg = atomic_fetch_<op>(dst_reg + off, src_reg) */
	case BPF_ADD | BPF_FETCH:
		emit(A64_LDADDAL(isdw, src, reg, src), ctx);
		break;
	case BPF_AND | BPF_FETCH:
		emit(A64_MVN(isdw, tmp2, src), ctx);
		emit(A64_LDCLRAL(isdw, src, reg, tmp2), ctx);
		break;
	case BPF_OR | BPF_FETCH:
		emit(A64_LDSETAL(isdw, src, reg, src), ctx);
		break;
	case BPF_XOR | BPF_FETCH:
		emit(A64_LDEORAL(isdw, src, reg, src), ctx);
		break;
	/* src_reg = atomic_xchg(dst_reg + off, src_reg); */
	case BPF_XCHG:
		emit(A64_SWPAL(isdw, src, reg, src), ctx);
		break;
	/* r0 = atomic_cmpxchg(dst_reg + off, r0, src_reg); */
	case BPF_CMPXCHG:
		emit(A64_CASAL(isdw, src, reg, bpf2a64[BPF_REG_0]), ctx);
		break;
	default:
		pr_err_once("unknown atomic op code %02x\n", insn->imm);
		return -EINVAL;
	}

	return 0;
}

static int emit_ll_sc_atomic(const struct bpf_insn *insn, struct jit_ctx *ctx)
{
	const u8 code = insn->code;
	const u8 dst = bpf2a64[insn->dst_reg];
	const u8 src = bpf2a64[insn->src_reg];
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 tmp2 = bpf2a64[TMP_REG_2];
	const u8 tmp3 = bpf2a64[TMP_REG_3];
	const int i = insn - ctx->prog->insnsi;
	const s32 imm = insn->imm;
	const s16 off = insn->off;
	const bool isdw = BPF_SIZE(code) == BPF_DW;
	const int load_reg = bpf_atomic_load_reg(insn);
	u8 reg = dst;
	s32 jmp_offset;

	if (BPF_MODE(code) == BPF_PROBE_ATOMIC) {
		/* ll_sc based atomics don't support unsafe pointers yet. */
		pr_err_once("unknown atomic opcode %02x\n", code);
		return -EINVAL;
	}

	reg = emit_atomic_addr(reg, off, tmp, ctx);
	/* The load of the old value must not clobber the address */
	if (load_reg >= 0 && bpf2a64[load_reg] == reg) {
		emit(A64_MOV(1, tmp, reg), ctx);
		reg = tmp;
	}

	if (imm == BPF_ADD || imm == BPF_AND ||
	    imm == BPF_OR || imm == BPF_XOR) {
		/* lock *(u32/u64 *)(dst_reg + off) <op>= src_reg */
		ctx->ldxr_idx = ctx->idx;
		emit(A64_LDXR(isdw, tmp2, reg), ctx);
		if (imm == BPF_ADD)
			emit(A64_ADD(isdw, tmp2, tmp2, src), ctx);
		else if (imm == BPF_AND)
			emit(A64_AND(isdw, tmp2, tmp2, src), ctx);
		else if (imm == BPF_OR)
			emit(A64_ORR(isdw, tmp2, tmp2, src), ctx);
		else
			emit(A64_EOR(isdw, tmp2, tmp2, src), ctx);
		emit(A64_STXR(isdw, tmp2, reg, tmp3), ctx);
		jmp_offset = -3;
		check_imm19(jmp_offset);
		emit(A64_CBNZ(0, tmp3, jmp_offset), ctx);
	} else if (imm == (BPF_ADD | BPF_FETCH) ||
		   imm == (BPF_AND | BPF_FETCH) ||
		   imm == (BPF_OR | BPF_FETCH) ||
		   imm == (BPF_XOR | BPF_FETCH)) {
		/* src_reg = atomic_fetch_<op>(dst_reg + off, src_reg) */
		const u8 ax = bpf2a64[BPF_REG_AX];

		emit(A64_MOV(isdw, ax, src), ctx);
		ctx->ldxr_idx = ctx->idx;
		emit(A64_LDXR(isdw, src, reg), ctx);
		if (imm == (BPF_ADD | BPF_FETCH))
			emit(A64_ADD(isdw, tmp2, src, ax), ctx);
		else if (imm == (BPF_AND | BPF_FETCH))
			emit(A64_AND(isdw, tmp2, src, ax), ctx);
		else if (imm == (BPF_OR | BPF_FETCH))
			emit(A64_ORR(isdw, tmp2, src, ax), ctx);
		else
			emit(A64_EOR(isdw, tmp2, src, ax), ctx);
		emit(A64_STLXR(isdw, tmp2, reg, tmp3), ctx);
		jmp_offset = -3;
		check_imm19(jmp_offset);
		emit(A64_CBNZ(0, tmp3, jmp_offset), ctx);
		emit(A64_DMB_ISH, ctx);
	} else if (imm == BPF_XCHG) {
		/* src_reg = atomic_xchg(dst_reg + off, src_reg); */
		emit(A64_MOV(isdw, tmp2, src), ctx);
		ctx->ldxr_idx = ctx->idx;
		emit(A64_LDXR(isdw, src, reg), ctx);
		emit(A64_STLXR(isdw, tmp2, reg, tmp3), ctx);
		jmp_offset = -2;
		check_imm19(jmp_offset);
		emit(A64_CBNZ(0, tmp3, jmp_offset), ctx);
		emit(A64_DMB_ISH, ctx);
	} else if (imm == BPF_CMPXCHG) {
		/* r0 = atomic_cmpxchg(dst_reg + off, r0, src_reg); */
		const u8 r0 = bpf2a64[BPF_REG_0];

		emit(A64_MOV(isdw, tmp2, r0), ctx);
		ctx->ldxr_idx = ctx->idx;
		emit(A64_LDXR(isdw, r0, reg), ctx);
		emit(A64_EOR(isdw, tmp3, r0, tmp2), ctx);
		jmp_offset = 4;
		check_imm19(jmp_offset);
		emit(A64_CBNZ(isdw, tmp3, jmp_offset), ctx);
		emit(A64_STLXR(isdw, src, reg, tmp3), ctx);
		jmp_offset = -4;
		check_imm19(jmp_offset);
		emit(A64_CBNZ(0, tmp3, jmp_offset), ctx);
		emit(A64_DMB_ISH, ctx);
	} else {
		pr_err_once("unknown atomic op code %02x\n", imm);
		return -EINVAL;
	}

	return 0;
}

void dummy_tramp(void);

asm (
"	.pushsection .text, \"ax\", @progbits\n"
"	.global dummy_tramp\n"
"	.type dummy_tramp, %function\n"
"dummy_tramp:"
#if IS_ENABLED(CONFIG_ARM64_BTI_KERNEL)
"	bti j\n" /* dummy_tramp is called via "br x10" */
#endif
"	mov x10, x30\n"
"	mov x30, x9\n"
"	ret x10\n"
"	.size dummy_tramp, .-dummy_tramp\n"
"	.popsection\n"
);

/* build a plt initialized like this:
 *
 * plt:
 *      ldr tmp, target
 *      br tmp
 * target:
 *      .quad dummy_tramp
 *
 * when a long jump trampoline is attached, target is filled with the
 * trampoline address, and when the trampoline is removed, target is
 * restored to dummy_tramp address.
 */
static void build_plt(struct jit_ctx *ctx)
{
	const u8 tmp = bpf2a64[TMP_REG_1];
	struct bpf_plt *plt = NULL;

	/* make sure target is 64-bit aligned */
	if ((ctx->idx + PLT_TARGET_OFFSET / AARCH64_INSN_SIZE) % 2)
		emit(A64_NOP, ctx);

	plt = (struct bpf_plt *)(ctx->image + ctx->idx);
	/* plt is called via bl, no BTI needed here */
	emit(A64_LDR64LIT(tmp, 2 * AARCH64_INSN_SIZE), ctx);
	emit(A64_BR(tmp), ctx);

	if (ctx->image)
		plt->target = (u64)&dummy_tramp;
}

/* Clobbers BPF registers 1-4, aka x0-x3 */
static void __maybe_unused build_bhb_mitigation(struct jit_ctx *ctx)
{
	const u8 r1 = bpf2a64[BPF_REG_1]; /* aka x0 */
	u8 k = get_spectre_bhb_loop_value();

	if (!IS_ENABLED(CONFIG_MITIGATE_SPECTRE_BRANCH_HISTORY) ||
	    cpu_mitigations_off() || __nospectre_bhb ||
	    arm64_get_spectre_v2_state() == SPECTRE_VULNERABLE)
		return;

	if (ns_capable_noaudit(&init_user_ns, CAP_SYS_ADMIN))
		return;

	if (supports_clearbhb(SCOPE_SYSTEM)) {
		emit(aarch64_insn_gen_hint(AARCH64_INSN_HINT_CLEARBHB), ctx);
		return;
	}

	if (k) {
		emit_a64_mov_i64(r1, k, ctx);
		emit(A64_B(1), ctx);
		emit(A64_SUBS_I(true, r1, r1, 1), ctx);
		emit(A64_B_(A64_COND_NE, -2), ctx);
		emit(aarch64_insn_gen_dsb(AARCH64_INSN_MB_ISH), ctx);
		emit(A64_ISB, ctx);
	}

	if (is_spectre_bhb_fw_mitigated()) {
		emit(A64_ORR_I(false, r1, AARCH64_INSN_REG_ZR,
			       ARM_SMCCC_ARCH_WORKAROUND_3), ctx);
		switch (arm_smccc_1_1_get_conduit()) {
		case SMCCC_CONDUIT_HVC:
			emit(aarch64_insn_get_hvc_value(), ctx);
			break;
		case SMCCC_CONDUIT_SMC:
			emit(aarch64_insn_get_smc_value(), ctx);
			break;
		default:
			pr_err_once("Firmware mitigation enabled with unknown conduit\n");
		}
	}
}

static void build_epilogue(struct jit_ctx *ctx, bool was_classic, bool unwind)
{
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 r0 = bpf2a64[BPF_REG_0];
	const u8 ptr = bpf2a64[TCCNT_PTR];

	if (ctx->short_frame) {
		emit(A64_MOV(1, A64_R(0), r0), ctx);
		leave_short_frame(ctx);
		goto ret;
	}

	if (ctx->stack_arg_size)
		emit(A64_ADD_I(1, A64_SP, A64_SP, ctx->stack_arg_size), ctx);

	/* We're done with BPF stack */
	if (ctx->stack_size && !ctx->priv_sp_used)
		emit(A64_ADD_I(1, A64_SP, A64_SP, ctx->stack_size), ctx);

	pop_callee_regs(ctx);

	emit(A64_POP(A64_ZR, ptr, A64_SP), ctx);

	if (was_classic)
		build_bhb_mitigation(ctx);

	/* Restore FP/LR registers */
	emit(A64_POP(A64_FP, A64_LR, A64_SP), ctx);

	/* Move the return value from bpf:r0 (aka x8) to x0 */
	emit(A64_MOV(1, A64_R(0), r0), ctx);

	/* Authenticate lr */
	if (IS_ENABLED(CONFIG_ARM64_PTR_AUTH_KERNEL))
		emit(A64_AUTIASP, ctx);
ret:
	/* tmp is the offset of the pad, see emit_unwind_exit() */
	if (unwind)
		emit(A64_ADD(1, A64_LR, A64_LR, tmp), ctx);

	emit(A64_RET(A64_LR), ctx);
}

/*
 * Metadata encoding for exception handling in JITed code.
 *
 * Format of `fixup` field in `struct exception_table_entry`:
 *
 * Bit layout of `fixup` (32-bit):
 *
 * +-----------+--------+----------+---------+-------------+-----------+-----------+----------+
 * |   31-27   |   25   |    24    |    23   |      22     |     21    |   20-16   |   15-0   |
 * |           |        |          |         |             |           |           |          |
 * | FIXUP_REG | ATOMIC | MAY_GOTO | UNWINDS | ARENA_WRITE | ARENA_ACC | ARENA_REG |  OFFSET  |
 * +-----------+--------+----------+---------+-------------+-----------+-----------+----------+
 *
 * - OFFSET (16 bits): Offset used to compute address for Load/Store instruction.
 * - ARENA_REG (5 bits): Register that is used to calculate the address for load/store when
 *                       accessing the arena region.
 * - ARENA_ACCESS (1 bit): This bit is set when the faulting instruction accessed the arena region.
 * - ARENA_WRITE (1 bit): This bit is set when the faulting instruction wrote to the arena region.
 *                        It is independent of FIXUP_REG, since a read-modify-write both writes to
 *                        memory and reads the old value into a register.
 * - UNWINDS (1 bit): The frame holds nothing at the insn, and no unwind_goto follows it. The
 *                    handler goes to prog->aux->fault_pad, the landing pad that all such
 *                    accesses of the function share.
 * - MAY_GOTO (1 bit): The state of may_goto is in its register.
 * - ATOMIC (1 bit): An atomic outside of arena that can be misaligned. `data` is the number of
 *                   insns to skip. Bit 26 is unused.
 * - FIXUP_REG (5 bits): Destination register for the load instruction (cleared on fault) or set to
 *                       DONT_CLEAR if the instruction does not read into a register.
 */

#define BPF_FIXUP_OFFSET_MASK      GENMASK(15, 0)
#define BPF_FIXUP_ARENA_REG_MASK   GENMASK(20, 16)
#define BPF_ARENA_ACCESS           BIT(21)
#define BPF_ARENA_WRITE            BIT(22)
#define BPF_ARENA_UNWINDS          BIT(23)
#define BPF_ARENA_MAY_GOTO         BIT(24)
#define BPF_FIXUP_ATOMIC           BIT(25)
#define BPF_FIXUP_REG_MASK	GENMASK(31, 27)
#define DONT_CLEAR 5 /* Unused ARM64 register from BPF's POV */

bool ex_handler_bpf(const struct exception_table_entry *ex,
		    struct pt_regs *regs)
{
	int dst_reg = FIELD_GET(BPF_FIXUP_REG_MASK, ex->fixup);
	s16 off = FIELD_GET(BPF_FIXUP_OFFSET_MASK, ex->fixup);
	int arena_reg = FIELD_GET(BPF_FIXUP_ARENA_REG_MASK, ex->fixup);
	bool is_arena = !!(ex->fixup & BPF_ARENA_ACCESS);
	bool is_write = !!(ex->fixup & BPF_ARENA_WRITE);
	unsigned long end = regs->pc + AARCH64_INSN_SIZE, pad = end;
	unsigned long addr;

	if (is_arena) {
		addr = regs->regs[arena_reg] + off;
		pad = bpf_arena_fault(is_write, addr, regs->pc, end,
				      ex->fixup & BPF_ARENA_UNWINDS);
	} else if (ex->fixup & BPF_FIXUP_ATOMIC) {
		bpf_prog_report_misaligned(regs->pc);
		end = regs->pc + ex->data * AARCH64_INSN_SIZE;
		pad = end;
	}

	/* The access is skipped. The next may_goto reads the clock. */
	if (pad == end && ex->fixup & BPF_ARENA_MAY_GOTO)
		regs->regs[bpf2a64[MAY_GOTO_STATE]] &= BPF_MAY_GOTO_CNT_ONE - 1;

	/*
	 * Without a landing pad, skip the faulting instruction. A landing pad
	 * gets the registers as they were before the access.
	 */
	if (pad == end && dst_reg != DONT_CLEAR)
		regs->regs[dst_reg] = 0;
	regs->pc = pad;

	return true;
}

/* For accesses to BTF pointers, add an entry to the exception table */
static int add_exception_handler(const struct bpf_verifier_env *env,
				 const struct bpf_insn *insn,
				 struct jit_ctx *ctx,
				 int dst_reg)
{
	bool misaligned = bpf_insn_maybe_misaligned(env, ctx->prog, insn - ctx->prog->insnsi);
	int idx = ctx->idx - 1;
	off_t ins_offset;
	s16 off = insn->off;
	bool is_arena, is_write;
	int arena_reg;
	unsigned long pc;
	struct exception_table_entry *ex;

	if (!ctx->image)
		/* First pass */
		return 0;

	if (BPF_MODE(insn->code) != BPF_PROBE_MEM &&
	    BPF_MODE(insn->code) != BPF_PROBE_MEMSX &&
	    BPF_MODE(insn->code) != BPF_PROBE_MEM32 &&
	    BPF_MODE(insn->code) != BPF_PROBE_MEM32SX &&
	    BPF_MODE(insn->code) != BPF_PROBE_ATOMIC && !misaligned)
		return 0;

	if (misaligned && !bpf_atomic_is_load_store(insn) && !cpus_have_cap(ARM64_HAS_LSE_ATOMICS))
		idx = ctx->ldxr_idx;

	/* BPF_PROBE_MEM32SX has the value of BPF_ATOMIC */
	is_arena = (BPF_MODE(insn->code) == BPF_PROBE_MEM32) ||
		   (BPF_MODE(insn->code) == BPF_PROBE_MEM32SX &&
		    BPF_CLASS(insn->code) == BPF_LDX) ||
		   (BPF_MODE(insn->code) == BPF_PROBE_ATOMIC);

	if (!ctx->prog->aux->extable ||
	    WARN_ON_ONCE(ctx->exentry_idx >= ctx->prog->aux->num_exentries))
		return -EINVAL;

	ex = &ctx->prog->aux->extable[ctx->exentry_idx];
	pc = (unsigned long)&ctx->ro_image[idx];

	/*
	 * This is the relative offset of the instruction that may fault from
	 * the exception table itself. This will be written to the exception
	 * table and if this instruction faults, the destination register will
	 * be set to '0' and the execution will jump to the next instruction.
	 */
	ins_offset = pc - (long)&ex->insn;
	if (WARN_ON_ONCE(ins_offset >= 0 || ins_offset < INT_MIN))
		return -ERANGE;

	/*
	 * The offsets above have been calculated using the RO buffer but we
	 * need to use the R/W buffer for writes.
	 * switch ex to rw buffer for writing.
	 */
	ex = (void *)ctx->image + ((void *)ex - (void *)ctx->ro_image);

	ex->insn = ins_offset;

	/*
	 * A load-acquire is of BPF_STX class, but reads from src_reg into
	 * dst_reg like a BPF_LDX does, hence it must not be treated as a store
	 * here. A read-modify-write carrying BPF_FETCH is reported as a write
	 * even though it does have a register to clear, see the callers.
	 */
	is_write = BPF_CLASS(insn->code) != BPF_LDX &&
		   !bpf_atomic_is_load_acq(insn);

	ex->fixup = FIELD_PREP(BPF_FIXUP_REG_MASK, dst_reg);

	if (is_arena) {
		ex->fixup |= BPF_ARENA_ACCESS;
		if (is_write)
			ex->fixup |= BPF_ARENA_WRITE;
		if (bpf_insn_fault_unwinds(env, ctx->prog, insn - ctx->prog->insnsi))
			ex->fixup |= BPF_ARENA_UNWINDS;
		if (ctx->prog->aux->may_goto_in_reg)
			ex->fixup |= BPF_ARENA_MAY_GOTO;
		/*
		 * insn->src_reg/dst_reg holds the address in the arena region with upper 32-bits
		 * being zero because of a preceding addr_space_cast(r<n>, 0x0, 0x1) instruction.
		 * This address is adjusted with the addition of arena_vm_start (see the
		 * implementation of BPF_PROBE_MEM32 and BPF_PROBE_ATOMIC) before being used for the
		 * memory access. Pass the reg holding the unmodified 32-bit address to
		 * ex_handler_bpf.
		 */
		if (BPF_CLASS(insn->code) == BPF_LDX || bpf_atomic_is_load_acq(insn))
			arena_reg = bpf2a64[insn->src_reg];
		else
			arena_reg = bpf2a64[insn->dst_reg];

		ex->fixup |=  FIELD_PREP(BPF_FIXUP_OFFSET_MASK, off) |
			      FIELD_PREP(BPF_FIXUP_ARENA_REG_MASK, arena_reg);
	}

	ex->type = EX_TYPE_BPF;
	if (misaligned) {
		ex->fixup |= BPF_FIXUP_ATOMIC;
		ex->data = ctx->idx - idx;
		if (ctx->prog->aux->may_goto_in_reg)
			ex->fixup |= BPF_ARENA_MAY_GOTO;
	}

	ctx->exentry_idx++;
	return 0;
}

/* BPF_MAY_GOTO_MOV() */
static void emit_may_goto_mov(int op, const struct bpf_insn *insn, struct jit_ctx *ctx)
{
	const int task_off = offsetof(struct task_struct, bpf_may_goto_state);
	const u8 fp = bpf2a64[BPF_REG_FP], state = bpf2a64[MAY_GOTO_STATE];
	const u8 task = bpf2a64[TMP_REG_1], tmp = bpf2a64[TMP_REG_2];
	const u8 reg = insn->dst_reg == BPF_REG_AX ? state : bpf2a64[insn->dst_reg];

	BUILD_BUG_ON(task_off % 8 || task_off > 0xfff * 8);

	if (op != BPF_MAY_GOTO_READ && op != BPF_MAY_GOTO_INIT)
		emit(A64_MRS_SP_EL0(task), ctx);
	switch (op) {
	case BPF_MAY_GOTO_READ:
		emit(A64_MOV(1, reg, state), ctx);
		break;
	case BPF_MAY_GOTO_INIT:
		emit_a64_mov_i64(reg, BPF_MAY_GOTO_INIT_STATE, ctx);
		break;
	case BPF_MAY_GOTO_FILL:
		emit(A64_LDR64I(reg, task, task_off), ctx);
		break;
	case BPF_MAY_GOTO_SPILL:
	case BPF_MAY_GOTO_SPILL_CALL:
		emit(A64_STR64I(reg, task, task_off), ctx);
		break;
	case BPF_MAY_GOTO_SAVE:
		emit(A64_LDR64I(tmp, task, task_off), ctx);
		emit_ldst(BPF_STX | BPF_MEM | BPF_DW, tmp, fp, insn->imm, bpf2a64[TMP_REG_3], ctx);
		break;
	case BPF_MAY_GOTO_RESTORE:
		emit_ldst(BPF_LDX | BPF_MEM | BPF_DW, tmp, fp, insn->imm, bpf2a64[TMP_REG_3], ctx);
		emit(A64_STR64I(tmp, task, task_off), ctx);
		break;
	}
}

static bool call_needs_may_goto_fill(const struct bpf_prog *prog, const struct bpf_insn *call)
{
	return call > prog->insnsi && insn_is_may_goto_mov(call - 1) &&
	       call[-1].off == BPF_MAY_GOTO_SPILL_CALL;
}

/* The code at the return address of @call */
static void emit_after_call(const struct bpf_insn *call, struct jit_ctx *ctx)
{
	emit(A64_MOV(1, bpf2a64[BPF_REG_0], A64_R(0)), ctx);
	if (call_needs_may_goto_fill(ctx->prog, call))
		emit_may_goto_mov(BPF_MAY_GOTO_FILL, call - 1, ctx);
}

static int after_call_len(const struct bpf_prog *prog, const struct bpf_insn *call)
{
	return call_needs_may_goto_fill(prog, call) ? 3 : 1;
}

/*
 * The slow path of may_goto, insn @i. It is among the landings.
 *
 *   near:                        far:
 *   subs x24, x24, CNT_ONE       subs x24, x24, CNT_ONE
 *   b.lo slow                    b.hs end
 *                                bl slow
 *   end:
 *   ...
 *   slow: tbz x24, 0, 1f
 *         mov x24, EXPIRED
 *         b target
 *   1:    adr lr, end            <- near form only
 *         b arch_bpf_timed_may_goto, which returns to end
 *
 * Pass 1 takes the far form, no later layout is longer, see find_tb(). ctx->tb marks the near form.
 */
static int build_may_goto_slowpath(int i, struct jit_ctx *ctx)
{
	const u8 state = bpf2a64[MAY_GOTO_STATE];
	long func_addr = (long)arch_bpf_timed_may_goto;
	int end = ctx->offset[i + 1], jmp_offset = ctx->idx - (end - 1);
	bool near;

	if (!ctx->image && jmp_offset + 3 < SZ_256K)
		__set_bit(i, ctx->tb);
	near = test_bit(i, ctx->tb);
	check_imm26(jmp_offset);
	if (ctx->image)
		ctx->image[end - 1] = cpu_to_le32(near ? A64_B_(A64_COND_CC, jmp_offset) :
						  A64_BRANCH(A64_BR_OFF(jmp_offset), LINK));

	emit(A64_TBZ(state, 0, 3), ctx);
	emit(A64_MOVZ(1, state, BPF_MAY_GOTO_EXPIRED, 0), ctx);
	jmp_offset = ctx->offset[i + 1 + ctx->prog->insnsi[i].imm] - ctx->idx;
	check_imm26(jmp_offset);
	emit(A64_B(jmp_offset), ctx);
	if (near)
		emit(A64_ADR(A64_LR, A64_BR_OFF(end - ctx->idx)), ctx);
	if (should_emit_indirect_call(func_addr, ctx)) {
		/* BTI C at the target takes BR of x16 */
		emit_addr_mov_i64(A64_R(16), func_addr, ctx);
		emit(A64_BR(A64_R(16)), ctx);
	} else {
		emit(A64_BRANCH(func_addr - (long)&ctx->ro_image[ctx->idx], NOLINK), ctx);
	}
	return 0;
}

/* The insn that @insn, unwind_goto or cancel_goto, belongs to */
static const struct bpf_insn *pad_goto_call(const struct bpf_insn *insn)
{
	/* 'call; unwind_goto; cancel_goto' */
	return insn - 1 - (bpf_is_cancel_goto(insn) && bpf_is_unwind_goto(insn - 1));
}

/* Whether @insn, unwind_goto or cancel_goto, needs the code after its call */
static bool goto_has_landing(const struct bpf_prog *prog, const struct bpf_insn *insn)
{
	const struct bpf_insn *call = pad_goto_call(insn);

	return (call->code == (BPF_JMP | BPF_CALL) && call->src_reg != BPF_PSEUDO_CALL) ||
	       call_needs_may_goto_fill(prog, call);
}

/*
 * There is no branch for unwind_goto, only an extable entry
 *   { .insn = ret_addr - 1, .fixup = target - ret_addr }
 * where ret_addr is the return address of the call in front of it. unwind_exit
 * adds .fixup to its LR.
 * ret_addr - 1, because what follows the call can have an entry of its own.
 * No insn starts there, so a fault cannot hit the entry.
 * target is the insn that unwind_goto goes to, or its landing after the call of
 * a helper, see build_landings().
 * After an access to arena, ret_addr is the end of the code of the access, and
 * a fault in the access goes to the target, see bpf_fault_unwind_target().
 *
 * cancel_goto is the same for cancel_exit, with the entry at ret_addr - 2,
 * because the unwind_goto of the same call has the one at ret_addr - 1. Both
 * keys are inside the call insn. cancel_goto never follows an access to arena.
 */
#define UNWIND_EXKEY	1
#define CANCEL_EXKEY	2

static int add_unwind_exentry(struct jit_ctx *ctx, int ret_addr, int target, int key)
{
	struct exception_table_entry *ex;
	off_t ins_offset;

	if (!ctx->image)
		/* First pass */
		return 0;

	if (!ctx->prog->aux->extable ||
	    WARN_ON_ONCE(ctx->exentry_idx >= ctx->prog->aux->num_exentries))
		return -EINVAL;

	ex = &ctx->prog->aux->extable[ctx->exentry_idx];
	ins_offset = (long)&ctx->ro_image[ret_addr] - key - (long)&ex->insn;
	if (WARN_ON_ONCE(ins_offset >= 0 || ins_offset < INT_MIN))
		return -ERANGE;

	/* switch ex to rw buffer for writing */
	ex = (void *)ctx->image + ((void *)ex - (void *)ctx->ro_image);
	ex->insn = ins_offset;
	ex->fixup = (target - ret_addr) * AARCH64_INSN_SIZE;
	ex->type = EX_TYPE_BPF;

	ctx->exentry_idx++;
	return 0;
}

/*
 * Add the extable entry of @insn, an unwind_goto or cancel_goto after a call
 * that returns to @ret_addr. If the insn gets a landing, *@landing is the index
 * of the entry, and build_landings() fills in the fixup.
 */
static int add_goto_exentry(struct jit_ctx *ctx, const struct bpf_insn *insn, int ret_addr,
			    int *landing)
{
	int i = insn - ctx->prog->insnsi;
	int target = ctx->offset[i + 1 + bpf_jmp_offset(insn)];

	if (goto_has_landing(ctx->prog, insn)) {
		*landing = ctx->exentry_idx;
		target = ret_addr;
	}
	return add_unwind_exentry(ctx, ret_addr, target,
				  bpf_is_cancel_goto(insn) ? CANCEL_EXKEY : UNWIND_EXKEY);
}

/*
 * Emit the landings after the epilogue. r0 is x8, so 'mov x8, x0' follows a
 * call. A helper or a kfunc that leaves through its unwind label skips the mov,
 * so an unwind_goto or cancel_goto after its call gets a landing, which does
 * the mov and branches to the target:
 *
 *   bl helper                  returns to ret_addr
 *   mov x8, x0
 *   ...
 *   <epilogue>
 *   mov x8, x0; b pad          <- unwind_exit returns here, key ret_addr - 1
 *   mov x8, x0; b cancel_pad   <- cancel_exit returns here, key ret_addr - 2
 *
 * build_insn() has added the entries. Each landing fills in the fixup of its
 * entry. The fill of the state of may_goto after a call is repeated like the mov.
 */
static int build_landings(struct jit_ctx *ctx)
{
	const struct bpf_prog *prog = ctx->prog;
	int i, k = 0;

	for (i = 0; i < prog->len; i++) {
		const struct bpf_insn *insn = &prog->insnsi[i];
		int ret_addr, jmp_offset;

		if (insn_is_jit_may_goto(insn) && build_may_goto_slowpath(i, ctx))
			return -EINVAL;
		if (!bpf_is_pad_goto(insn) || !goto_has_landing(prog, insn))
			continue;
		/* unwind_goto emits no code, so this also holds for the cancel_goto after it */
		ret_addr = ctx->offset[i] - after_call_len(prog, pad_goto_call(insn));
		if (ctx->image) {
			struct exception_table_entry *ex;

			ex = &prog->aux->extable[ctx->landing_ex[k]];
			ex = (void *)ctx->image + ((void *)ex - (void *)ctx->ro_image);
			ex->fixup = (ctx->idx - ret_addr) * AARCH64_INSN_SIZE;
		}
		k++;
		emit_after_call(pad_goto_call(insn), ctx);
		jmp_offset = ctx->offset[i + 1 + bpf_jmp_offset(insn)] - ctx->idx;
		check_imm26(jmp_offset);
		emit(A64_B(jmp_offset), ctx);
	}
	return 0;
}

/*
 * Return where a frame with the return address @ret_addr returns to when it
 * leaves with unwind_exit (@key is UNWIND_EXKEY) or cancel_exit (CANCEL_EXKEY).
 *
 * @ip is the return address of the lookup. It is in the frame itself when an
 * insn of a prog asks, and in a helper for bpf_unwind_leave(). A kretprobe, the
 * function graph tracer and an fexit trampoline replace it, so the callers are
 * notrace and on the kprobe blacklist.
 */
static u64 unwind_target(u64 ret_addr, int key, unsigned long ip)
{
	const struct exception_table_entry *e;
	bool lost;

	e = search_bpf_extables(ret_addr - key);
	if (e)
		return ret_addr + e->fixup;
	/*
	 * A helper that called the frame with bpf_call_cb() has an EX_TYPE_BPF
	 * entry at the return address itself. An entry of another type there
	 * is the fixup of the insn after some call. The entry points to the
	 * stub of the helper's unwind label, which has one entry point for
	 * unwind_exit and one for cancel_exit.
	 */
	e = search_kernel_exception_table(ret_addr);
	if (!e)
		e = search_module_extables(ret_addr);
	if (e && e->type == EX_TYPE_BPF)
		return (unsigned long)&e->fixup + e->fixup +
		       (key == CANCEL_EXKEY ? BPF_CB_CANCEL_OFF : BPF_CB_PAD_OFF);
	/*
	 * No entry: the kernel called the frame, as it calls an async callback
	 * or the main prog of an extension, and the frame returns like exit.
	 * In a prog, unwind_goto or cancel_goto follows every call whose callee
	 * can leave this way, so a return address in a prog is a bug here. A
	 * helper without an unwind label would not show: the verifier checks
	 * for that at load time, see check_cb_pad().
	 */
	scoped_guard(rcu)
		lost = bpf_prog_ksym_find(ret_addr - 1);
	/*
	 * A cancelled frame that returns to the kernel ends the invocation, and
	 * only here is that known, so tell the struct_ops. unwind_exit is the
	 * program's own way out, like exit, and is not reported. See
	 * bpf_prog_cancelled_to_kernel().
	 */
	if (!WARN_ON_ONCE(lost) && key == CANCEL_EXKEY)
		bpf_prog_cancelled_to_kernel(ip);
	return ret_addr;
}

u64 notrace bpf_unwind_target(u64 ret_addr)
{
	return unwind_target(ret_addr, UNWIND_EXKEY, _RET_IP_);
}
NOKPROBE_SYMBOL(bpf_unwind_target);

u64 notrace bpf_cancel_target(u64 ret_addr)
{
	return unwind_target(ret_addr, CANCEL_EXKEY, _RET_IP_);
}
NOKPROBE_SYMBOL(bpf_cancel_target);

/*
 * Return where a program continues after a fault in an access to arena whose
 * code ends at @end: at the target of the unwind_goto after the access, or at
 * @end when none follows it. A missing entry is not a bug here.
 */
u64 bpf_fault_unwind_target(u64 end)
{
	const struct exception_table_entry *e = search_bpf_extables(end - UNWIND_EXKEY);

	return e ? end + e->fixup : end;
}

/*
 * unwind_exit calls this with the signed LR of its frame. Return the offset
 * that the epilogue adds to LR after it has authenticated it.
 */
static notrace long bpf_unwind_fixup(u64 lr)
{
	u64 ret_addr = ptrauth_strip_kernel_insn_pac(lr);

	return unwind_target(ret_addr, UNWIND_EXKEY, _RET_IP_) - ret_addr;
}
NOKPROBE_SYMBOL(bpf_unwind_fixup);

/* The same for cancel_exit */
static notrace long bpf_cancel_fixup(u64 lr)
{
	u64 ret_addr = ptrauth_strip_kernel_insn_pac(lr);

	return unwind_target(ret_addr, CANCEL_EXKEY, _RET_IP_) - ret_addr;
}
NOKPROBE_SYMBOL(bpf_cancel_fixup);

/*
 * unwind_exit, cancel_exit: return to the pad. LR in the frame record is
 * signed. Instead of signing the address of the pad, let the epilogue
 * authenticate LR as it is and add the offset of the pad to it, which @fixup
 * returns. r0 and r2 are returned.
 */
static void emit_unwind_exit(struct jit_ctx *ctx, long (*fixup)(u64 lr))
{
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 r0 = bpf2a64[BPF_REG_0];
	const u8 r2 = bpf2a64[BPF_REG_2];

	emit(A64_PUSH(r0, r2, A64_SP), ctx);
	emit(A64_LDR64I(A64_R(0), A64_FP, 8), ctx);
	emit_call((u64)fixup, ctx);
	emit(A64_MOV(1, tmp, A64_R(0)), ctx);
	emit(A64_POP(r0, r2, A64_SP), ctx);
	build_epilogue(ctx, false, true);
}

static const struct bpf_jit_arg_abi arm64_arg_abi = {
	.nr_arg_regs		= 8,
	.even_reg_align		= true,
	.even_stack_align	= true,
};

static const u8 stack_arg_reg[] = { A64_R(5), A64_R(6), A64_R(7) };

#define NR_STACK_ARG_REGS	ARRAY_SIZE(stack_arg_reg)

static void emit_stack_arg_load(u8 dst, s16 bpf_off, struct jit_ctx *ctx)
{
	int idx = bpf_off / sizeof(u64) - 1;

	if (idx < NR_STACK_ARG_REGS)
		emit(A64_MOV(1, dst, stack_arg_reg[idx]), ctx);
	else
		emit(A64_LDR64I(dst, A64_FP, (idx - NR_STACK_ARG_REGS) * sizeof(u64) + 16), ctx);
}

static void emit_stack_arg_store(u8 src_a64, s16 bpf_off, struct jit_ctx *ctx)
{
	int idx = -bpf_off / sizeof(u64) - 1;

	if (idx < NR_STACK_ARG_REGS)
		emit(A64_MOV(1, stack_arg_reg[idx], src_a64), ctx);
	else
		emit(A64_STR64I(src_a64, A64_SP, (idx - NR_STACK_ARG_REGS) * sizeof(u64)), ctx);
}

static void emit_stack_arg_store_imm(s32 imm, s16 bpf_off, const u8 tmp, struct jit_ctx *ctx)
{
	int idx = -bpf_off / sizeof(u64) - 1;

	if (idx < NR_STACK_ARG_REGS) {
		emit_a64_mov_i(1, stack_arg_reg[idx], imm, ctx);
	} else {
		emit_a64_mov_i(1, tmp, imm, ctx);
		emit(A64_STR64I(tmp, A64_SP, (idx - NR_STACK_ARG_REGS) * sizeof(u64)), ctx);
	}
}

/*
 * Rebase the __arena args of a kfunc call to arena kernel addresses,
 * xN = kern_vm_start + (u32)xN, with the arena base register holding
 * kern_vm_start. A nullable arg preserves NULL by skipping the add, tested
 * on the truncated value as arena NULL is offset 0.
 */
static int emit_kfunc_arena_args(struct jit_ctx *ctx, const struct btf_func_model *fm)
{
	const u8 arena_vm_base = bpf2a64[ARENA_VM_START];
	int i, slot;

	for (i = 0, slot = 0; i < fm->nr_args; i++) {
		u32 arg_regs = (fm->arg_size[i] + 7) / 8;
		u8 flags = fm->arg_flags[i];
		u8 reg;

		if (slot + arg_regs > MAX_BPF_FUNC_REG_ARGS)
			break;
		reg = bpf2a64[BPF_REG_1 + slot];
		slot += arg_regs;

		if (!(flags & BTF_FMODEL_ARENA_ARG))
			continue;
		if (WARN_ON_ONCE(!ctx->arena_vm_start))
			return -EINVAL;

		if (flags & BTF_FMODEL_NULLABLE_ARG) {
			/* 32-bit mov clears the upper 32 bits */
			emit(A64_MOV(0, reg, reg), ctx);
			/* skip the add so that NULL stays NULL */
			emit(A64_CBZ(0, reg, 2), ctx);
		}
		emit(A64_ADD_UXTW(reg, arena_vm_base, reg), ctx);
	}

	return 0;
}

static bool a64_arg_on_stack(u8 slot)
{
	return slot >= arm64_arg_abi.nr_arg_regs;
}

static s32 a64_arg_stack_off(u8 slot)
{
	return (slot - arm64_arg_abi.nr_arg_regs) * sizeof(u64);
}

/*
 * Move the arguments AAPCS64 places somewhere other than the argument slot the
 * BPF calling convention gave them. Slot N is X(N) up to the eighth, and the
 * outgoing stack argument area from SP beyond it, both for the slot an
 * argument comes from and for the one it goes to.
 *
 * AAPCS64 only ever moves an argument to a higher slot, so no move here ever
 * takes BPF_JIT_ARG_TMP: bpf_jit_plan_arg_moves() hands out the scratch only
 * for a convention that moves one down, which needs a register to carry the
 * value past its own destination.
 */
static void emit_kfunc_arg_moves(struct jit_ctx *ctx, const struct btf_func_model *fm)
{
	struct bpf_jit_arg_move moves[BPF_JIT_MAX_ARG_MOVES];
	const u8 tmp = bpf2a64[TMP_REG_1];
	u32 i, n;

	n = bpf_jit_plan_arg_moves(&arm64_arg_abi, fm, moves);

	for (i = 0; i < n; i++) {
		u8 dst = moves[i].dst, src = moves[i].src, reg;

		if (a64_arg_on_stack(src)) {
			reg = tmp;
			emit(A64_LDR64I(reg, A64_SP, a64_arg_stack_off(src)), ctx);
		} else {
			reg = src;
		}

		if (a64_arg_on_stack(dst))
			emit(A64_STR64I(reg, A64_SP, a64_arg_stack_off(dst)), ctx);
		else if (reg != dst)
			emit(A64_MOV(1, dst, reg), ctx);
	}
}

/* JITs an eBPF instruction.
 * Returns:
 * 0  - successfully JITed an 8-byte eBPF instruction.
 * >0 - successfully JITed a 16-byte eBPF instruction.
 * <0 - failed to JIT.
 */
static int build_insn(const struct bpf_verifier_env *env, const struct bpf_insn *insn,
		      struct jit_ctx *ctx, bool extra_pass)
{
	const u8 code = insn->code;
	u8 dst = bpf2a64[insn->dst_reg];
	u8 src = bpf2a64[insn->src_reg];
	const u8 tmp = bpf2a64[TMP_REG_1];
	const u8 tmp2 = bpf2a64[TMP_REG_2];
	const u8 tmp3 = bpf2a64[TMP_REG_3];
	const s16 off = insn->off;
	const s32 imm = insn->imm;
	const int i = insn - ctx->prog->insnsi;
	const bool is64 = BPF_CLASS(code) == BPF_ALU64 ||
			  BPF_CLASS(code) == BPF_JMP;
	u8 jmp_op = BPF_OP(code);
	s32 cmp_imm = imm;
	u8 jmp_cond;
	s32 jmp_offset;
	u32 a64_insn;
	int off_adj;
	bool nonzero;
	int bit;
	int ret;

	if (bpf_insn_is_indirect_target(env, ctx->prog, i))
		emit_bti(A64_BTI_J, ctx);

	switch (code) {
	/* dst = src */
	case BPF_ALU | BPF_MOV | BPF_X:
	case BPF_ALU64 | BPF_MOV | BPF_X:
		if (insn_is_cast_user(insn)) {
			u32 upper = ctx->user_vm_start >> 32;
			u16 upper_low = upper & 0xffff;
			u16 upper_high = upper >> 16;
			int nr_movk = !!upper_low + !!upper_high;

			/*
			 * Build the user address: the low 32 bits are the arena
			 * offset, the upper 32 bits come from user_vm_start. A
			 * zero offset must stay NULL, so branch over the MOVKs
			 * when it is zero.
			 */
			emit(A64_MOV(0, dst, src), ctx); /* 32-bit mov clears the upper 32 bits */
			if (nr_movk) {
				emit(A64_CBZ(0, dst, nr_movk + 1), ctx);
				if (upper_low)
					emit(A64_MOVK(1, dst, upper_low, 32), ctx);
				if (upper_high)
					emit(A64_MOVK(1, dst, upper_high, 48), ctx);
			}
			break;
		} else if (insn_is_may_goto_mov(insn)) {
			emit_may_goto_mov(off, insn, ctx);
			break;
		} else if (insn_is_mov_percpu_addr(insn)) {
			if (dst != src)
				emit(A64_MOV(1, dst, src), ctx);
			if (cpus_have_cap(ARM64_HAS_VIRT_HOST_EXTN))
				emit(A64_MRS_TPIDR_EL2(tmp), ctx);
			else
				emit(A64_MRS_TPIDR_EL1(tmp), ctx);
			emit(A64_ADD(1, dst, dst, tmp), ctx);
			break;
		} else if (insn_is_mov_fp(insn) && !ctx->fp_used) {
			emit(A64_ADD_I(1, dst, A64_SP, ctx->fp_off), ctx);
			break;
		}
		switch (insn->off) {
		case 0:
			emit(A64_MOV(is64, dst, src), ctx);
			break;
		case 8:
			emit(A64_SXTB(is64, dst, src), ctx);
			break;
		case 16:
			emit(A64_SXTH(is64, dst, src), ctx);
			break;
		case 32:
			emit(A64_SXTW(is64, dst, src), ctx);
			break;
		}
		break;
	/* dst = dst OP src */
	case BPF_ALU | BPF_ADD | BPF_X:
	case BPF_ALU64 | BPF_ADD | BPF_X:
		emit(A64_ADD(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_SUB | BPF_X:
	case BPF_ALU64 | BPF_SUB | BPF_X:
		emit(A64_SUB(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_AND | BPF_X:
	case BPF_ALU64 | BPF_AND | BPF_X:
		emit(A64_AND(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_OR | BPF_X:
	case BPF_ALU64 | BPF_OR | BPF_X:
		emit(A64_ORR(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_XOR | BPF_X:
	case BPF_ALU64 | BPF_XOR | BPF_X:
		emit(A64_EOR(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_MUL | BPF_X:
	case BPF_ALU64 | BPF_MUL | BPF_X:
		emit_a64_mul(is64, dst, src, off, ctx);
		break;
	case BPF_ALU | BPF_DIV | BPF_X:
	case BPF_ALU64 | BPF_DIV | BPF_X:
		if (!off)
			emit(A64_UDIV(is64, dst, dst, src), ctx);
		else
			emit(A64_SDIV(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_MOD | BPF_X:
	case BPF_ALU64 | BPF_MOD | BPF_X:
		if (!off)
			emit(A64_UDIV(is64, tmp, dst, src), ctx);
		else
			emit(A64_SDIV(is64, tmp, dst, src), ctx);
		emit(A64_MSUB(is64, dst, dst, tmp, src), ctx);
		break;
	case BPF_ALU | BPF_LSH | BPF_X:
	case BPF_ALU64 | BPF_LSH | BPF_X:
		emit(A64_LSLV(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_RSH | BPF_X:
	case BPF_ALU64 | BPF_RSH | BPF_X:
		emit(A64_LSRV(is64, dst, dst, src), ctx);
		break;
	case BPF_ALU | BPF_ARSH | BPF_X:
	case BPF_ALU64 | BPF_ARSH | BPF_X:
		emit(A64_ASRV(is64, dst, dst, src), ctx);
		break;
	/* dst = -dst */
	case BPF_ALU | BPF_NEG:
	case BPF_ALU64 | BPF_NEG:
		emit(A64_NEG(is64, dst, dst), ctx);
		break;
	/* dst = BSWAP##imm(dst) */
	case BPF_ALU | BPF_END | BPF_FROM_LE:
	case BPF_ALU | BPF_END | BPF_FROM_BE:
	case BPF_ALU64 | BPF_END | BPF_FROM_LE:
		if (BPF_CLASS(code) == BPF_ALU && BPF_SRC(code) == BPF_FROM_LE)
			goto emit_bswap_uxt;
		switch (imm) {
		case 16:
			emit(A64_REV16(is64, dst, dst), ctx);
			/* zero-extend 16 bits into 64 bits */
			emit(A64_UXTH(is64, dst, dst), ctx);
			break;
		case 32:
			emit(A64_REV32(0, dst, dst), ctx);
			/* upper 32 bits already cleared */
			break;
		case 64:
			emit(A64_REV64(dst, dst), ctx);
			break;
		}
		break;
emit_bswap_uxt:
		switch (imm) {
		case 16:
			/* zero-extend 16 bits into 64 bits */
			emit(A64_UXTH(is64, dst, dst), ctx);
			break;
		case 32:
			/* zero-extend 32 bits into 64 bits */
			emit(A64_UXTW(is64, dst, dst), ctx);
			break;
		case 64:
			/* nop */
			break;
		}
		break;
	/* dst = imm */
	case BPF_ALU | BPF_MOV | BPF_K:
	case BPF_ALU64 | BPF_MOV | BPF_K:
		emit_a64_mov_i(is64, dst, imm, ctx);
		break;
	/* dst = dst OP imm */
	case BPF_ALU | BPF_ADD | BPF_K:
	case BPF_ALU64 | BPF_ADD | BPF_K:
		emit_a64_add_i(is64, dst, dst, tmp, imm, ctx);
		break;
	case BPF_ALU | BPF_SUB | BPF_K:
	case BPF_ALU64 | BPF_SUB | BPF_K:
		if (is_addsub_imm(imm)) {
			emit(A64_SUB_I(is64, dst, dst, imm), ctx);
		} else if (is_addsub_imm(-(u32)imm)) {
			emit(A64_ADD_I(is64, dst, dst, -imm), ctx);
		} else {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit(A64_SUB(is64, dst, dst, tmp), ctx);
		}
		break;
	case BPF_ALU | BPF_AND | BPF_K:
	case BPF_ALU64 | BPF_AND | BPF_K:
		/* All ones only zero extends the 32-bit variant */
		if (imm == -1) {
			if (!is64)
				emit(A64_MOV(0, dst, dst), ctx);
			break;
		}
		a64_insn = A64_AND_I(is64, dst, dst, imm);
		if (a64_insn != AARCH64_BREAK_FAULT) {
			emit(a64_insn, ctx);
		} else {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit(A64_AND(is64, dst, dst, tmp), ctx);
		}
		break;
	case BPF_ALU | BPF_OR | BPF_K:
	case BPF_ALU64 | BPF_OR | BPF_K:
		/* The or with all ones is the move of -1 */
		if (imm == -1) {
			emit(A64_MOVN(is64, dst, 0, 0), ctx);
			break;
		}
		a64_insn = A64_ORR_I(is64, dst, dst, imm);
		if (a64_insn != AARCH64_BREAK_FAULT) {
			emit(a64_insn, ctx);
		} else {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit(A64_ORR(is64, dst, dst, tmp), ctx);
		}
		break;
	case BPF_ALU | BPF_XOR | BPF_K:
	case BPF_ALU64 | BPF_XOR | BPF_K:
		/* The xor with all ones is the not */
		if (imm == -1) {
			emit(A64_MVN(is64, dst, dst), ctx);
			break;
		}
		a64_insn = A64_EOR_I(is64, dst, dst, imm);
		if (a64_insn != AARCH64_BREAK_FAULT) {
			emit(a64_insn, ctx);
		} else {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit(A64_EOR(is64, dst, dst, tmp), ctx);
		}
		break;
	case BPF_ALU | BPF_MUL | BPF_K:
	case BPF_ALU64 | BPF_MUL | BPF_K:
		if (off || !emit_mul_const(is64, dst, tmp, imm, ctx)) {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit_a64_mul(is64, dst, tmp, off, ctx);
		}
		break;
	case BPF_ALU | BPF_DIV | BPF_K:
	case BPF_ALU64 | BPF_DIV | BPF_K:
		emit_a64_mov_i(is64, tmp, imm, ctx);
		if (!off)
			emit(A64_UDIV(is64, dst, dst, tmp), ctx);
		else
			emit(A64_SDIV(is64, dst, dst, tmp), ctx);
		break;
	case BPF_ALU | BPF_MOD | BPF_K:
	case BPF_ALU64 | BPF_MOD | BPF_K:
		emit_a64_mov_i(is64, tmp2, imm, ctx);
		if (!off)
			emit(A64_UDIV(is64, tmp, dst, tmp2), ctx);
		else
			emit(A64_SDIV(is64, tmp, dst, tmp2), ctx);
		emit(A64_MSUB(is64, dst, dst, tmp, tmp2), ctx);
		break;
	case BPF_ALU | BPF_LSH | BPF_K:
	case BPF_ALU64 | BPF_LSH | BPF_K:
		emit(A64_LSL(is64, dst, dst, imm), ctx);
		break;
	case BPF_ALU | BPF_RSH | BPF_K:
	case BPF_ALU64 | BPF_RSH | BPF_K:
		emit(A64_LSR(is64, dst, dst, imm), ctx);
		break;
	case BPF_ALU | BPF_ARSH | BPF_K:
	case BPF_ALU64 | BPF_ARSH | BPF_K:
		emit(A64_ASR(is64, dst, dst, imm), ctx);
		break;

	/* JUMP reg */
	case BPF_JMP | BPF_JA | BPF_X:
		emit(A64_BR(dst), ctx);
		break;
	/* JUMP off */
	case BPF_JMP | BPF_JA:
	case BPF_JMP32 | BPF_JA:
		if (BPF_CLASS(code) == BPF_JMP)
			jmp_offset = bpf2a64_offset(i, off, ctx);
		else
			jmp_offset = bpf2a64_offset(i, imm, ctx);
		check_imm26(jmp_offset);
		emit(A64_B(jmp_offset), ctx);
		break;
	/* IF (dst COND src) JUMP off */
	case BPF_JMP | BPF_JEQ | BPF_X:
	case BPF_JMP | BPF_JGT | BPF_X:
	case BPF_JMP | BPF_JLT | BPF_X:
	case BPF_JMP | BPF_JGE | BPF_X:
	case BPF_JMP | BPF_JLE | BPF_X:
	case BPF_JMP | BPF_JNE | BPF_X:
	case BPF_JMP | BPF_JSGT | BPF_X:
	case BPF_JMP | BPF_JSLT | BPF_X:
	case BPF_JMP | BPF_JSGE | BPF_X:
	case BPF_JMP | BPF_JSLE | BPF_X:
	case BPF_JMP32 | BPF_JEQ | BPF_X:
	case BPF_JMP32 | BPF_JGT | BPF_X:
	case BPF_JMP32 | BPF_JLT | BPF_X:
	case BPF_JMP32 | BPF_JGE | BPF_X:
	case BPF_JMP32 | BPF_JLE | BPF_X:
	case BPF_JMP32 | BPF_JNE | BPF_X:
	case BPF_JMP32 | BPF_JSGT | BPF_X:
	case BPF_JMP32 | BPF_JSLT | BPF_X:
	case BPF_JMP32 | BPF_JSGE | BPF_X:
	case BPF_JMP32 | BPF_JSLE | BPF_X:
		emit(A64_CMP(is64, dst, src), ctx);
emit_cond_jmp:
		jmp_offset = bpf2a64_offset(i, off, ctx);
		check_imm19(jmp_offset);
		switch (jmp_op) {
		case BPF_JEQ:
			jmp_cond = A64_COND_EQ;
			break;
		case BPF_JGT:
			jmp_cond = A64_COND_HI;
			break;
		case BPF_JLT:
			jmp_cond = A64_COND_CC;
			break;
		case BPF_JGE:
			jmp_cond = A64_COND_CS;
			break;
		case BPF_JLE:
			jmp_cond = A64_COND_LS;
			break;
		case BPF_JSET:
		case BPF_JNE:
			jmp_cond = A64_COND_NE;
			break;
		case BPF_JSGT:
			jmp_cond = A64_COND_GT;
			break;
		case BPF_JSLT:
			jmp_cond = A64_COND_LT;
			break;
		case BPF_JSGE:
			jmp_cond = A64_COND_GE;
			break;
		case BPF_JSLE:
			jmp_cond = A64_COND_LE;
			break;
		default:
			return -EFAULT;
		}
		emit(A64_B_(jmp_cond, jmp_offset), ctx);
		break;
	case BPF_JMP | BPF_JSET | BPF_X:
	case BPF_JMP32 | BPF_JSET | BPF_X:
		emit(A64_TST(is64, dst, src), ctx);
		goto emit_cond_jmp;
	/* IF (dst COND imm) JUMP off */
	case BPF_JMP | BPF_JEQ | BPF_K:
	case BPF_JMP | BPF_JGT | BPF_K:
	case BPF_JMP | BPF_JLT | BPF_K:
	case BPF_JMP | BPF_JGE | BPF_K:
	case BPF_JMP | BPF_JLE | BPF_K:
	case BPF_JMP | BPF_JNE | BPF_K:
	case BPF_JMP | BPF_JSGT | BPF_K:
	case BPF_JMP | BPF_JSLT | BPF_K:
	case BPF_JMP | BPF_JSGE | BPF_K:
	case BPF_JMP | BPF_JSLE | BPF_K:
	case BPF_JMP32 | BPF_JEQ | BPF_K:
	case BPF_JMP32 | BPF_JGT | BPF_K:
	case BPF_JMP32 | BPF_JLT | BPF_K:
	case BPF_JMP32 | BPF_JGE | BPF_K:
	case BPF_JMP32 | BPF_JLE | BPF_K:
	case BPF_JMP32 | BPF_JNE | BPF_K:
	case BPF_JMP32 | BPF_JSGT | BPF_K:
	case BPF_JMP32 | BPF_JSLT | BPF_K:
	case BPF_JMP32 | BPF_JSGE | BPF_K:
	case BPF_JMP32 | BPF_JSLE | BPF_K:
		/* A test of the sign within reach is a test bit and branch */
		bit = tb_bit(jmp_op, is64, imm, &nonzero);
		if (bit >= 0 && emit_tb(nonzero, dst, bit, i, off, ctx))
			break;
		/* A compare against zero for equality is a compare and branch */
		if (!imm && (jmp_op == BPF_JEQ || jmp_op == BPF_JNE)) {
			jmp_offset = bpf2a64_offset(i, off, ctx);
			check_imm19(jmp_offset);
			if (jmp_op == BPF_JEQ)
				emit(A64_CBZ(is64, dst, jmp_offset), ctx);
			else
				emit(A64_CBNZ(is64, dst, jmp_offset), ctx);
			break;
		}
		if (!is_addsub_imm(imm) && !is_addsub_imm(-(u32)imm))
			adjust_cmp_imm(&jmp_op, &cmp_imm);
		if (is_addsub_imm(cmp_imm)) {
			emit(A64_CMP_I(is64, dst, cmp_imm), ctx);
		} else if (is_addsub_imm(-(u32)cmp_imm)) {
			emit(A64_CMN_I(is64, dst, -cmp_imm), ctx);
		} else {
			emit_a64_mov_i(is64, tmp, cmp_imm, ctx);
			emit(A64_CMP(is64, dst, tmp), ctx);
		}
		goto emit_cond_jmp;
	case BPF_JMP | BPF_JSET | BPF_K:
	case BPF_JMP32 | BPF_JSET | BPF_K:
		/* A test of a single bit within reach is a test bit and branch */
		bit = tb_bit(jmp_op, is64, imm, &nonzero);
		if (bit >= 0 && emit_tb(nonzero, dst, bit, i, off, ctx))
			break;
		a64_insn = A64_TST_I(is64, dst, imm);
		if (a64_insn != AARCH64_BREAK_FAULT) {
			emit(a64_insn, ctx);
		} else {
			emit_a64_mov_i(is64, tmp, imm, ctx);
			emit(A64_TST(is64, dst, tmp), ctx);
		}
		goto emit_cond_jmp;
	/* function call */
	case BPF_JMP | BPF_CALL:
	{
		const u8 r0 = bpf2a64[BPF_REG_0];
		bool func_addr_fixed;
		u64 func_addr;
		u32 cpu_offset;

		/* Implement helper call to bpf_get_smp_processor_id() inline */
		if (insn->src_reg == 0 && insn->imm == BPF_FUNC_get_smp_processor_id) {
			cpu_offset = offsetof(struct thread_info, cpu);

			emit(A64_MRS_SP_EL0(tmp), ctx);
			if (is_lsi_offset(cpu_offset, 2)) {
				emit(A64_LDR32I(r0, tmp, cpu_offset), ctx);
			} else {
				emit_a64_mov_i(1, tmp2, cpu_offset, ctx);
				emit(A64_LDR32(r0, tmp, tmp2), ctx);
			}
			break;
		}

		/* Implement helper call to bpf_get_current_task/_btf() inline */
		if (insn->src_reg == 0 && (insn->imm == BPF_FUNC_get_current_task ||
					   insn->imm == BPF_FUNC_get_current_task_btf)) {
			emit(A64_MRS_SP_EL0(r0), ctx);
			break;
		}

		ret = bpf_jit_get_func_addr(ctx->prog, insn, extra_pass,
					    &func_addr, &func_addr_fixed);
		if (ret < 0)
			return ret;
		if (insn->src_reg == BPF_PSEUDO_KFUNC_CALL) {
			const struct btf_func_model *fm;

			fm = bpf_jit_find_kfunc_model(ctx->prog, insn);
			if (!fm)
				return -EINVAL;
			ret = emit_kfunc_arena_args(ctx, fm);
			if (ret < 0)
				return ret;
			emit_kfunc_arg_moves(ctx, fm);
		}
		emit_call(func_addr, ctx);
		emit_after_call(insn, ctx);
		break;
	}
	/* indirect call of a bpf subprog, dst holds its address */
	case BPF_JMP | BPF_CALL | BPF_X:
		/*
		 * It's the same as a direct call of a subprog that is out of
		 * range of BL: the subprog starts with BTI JC, the arguments
		 * are in place, and the registers that hold the tail call
		 * counter and the private stack are callee saved.
		 */
		emit(A64_BLR(dst), ctx);
		emit_after_call(insn, ctx);
		break;
	/* tail call */
	case BPF_JMP | BPF_TAIL_CALL:
		if (emit_bpf_tail_call(ctx))
			return -EFAULT;
		break;
	/* may_goto, unwind_goto, cancel_goto */
	case BPF_JMP | BPF_JCOND:
	case BPF_JMP32 | BPF_JCOND:
	{
		bool cancel_goto = bpf_is_cancel_goto(insn);
		/* 'call; unwind_goto; cancel_goto', and this is the second one */
		bool after_unwind = cancel_goto && bpf_is_unwind_goto(insn - 1);
		int landing[2] = { -1, -1 };
		int ret_addr, j;

		if (insn_is_jit_may_goto(insn)) {
			emit(A64_SUBS_I(1, bpf2a64[MAY_GOTO_STATE], bpf2a64[MAY_GOTO_STATE],
					BPF_MAY_GOTO_CNT_ONE), ctx);
			if (!test_bit(i, ctx->tb))
				emit(A64_B_(A64_COND_CS, 2), ctx);
			/* build_may_goto_slowpath() writes the branch */
			emit(A64_NOP, ctx);
			break;
		}
		ret_addr = ctx->idx - after_call_len(ctx->prog, pad_goto_call(insn));
		/*
		 * The extable is sorted by address, and the entry of cancel_goto has
		 * the lower one. So unwind_goto adds no entry when cancel_goto follows
		 * it: the cancel_goto adds both entries, its own first.
		 */
		if (!cancel_goto && i + 1 < ctx->prog->len && bpf_is_cancel_goto(insn + 1))
			break;
		if (BPF_CLASS(insn[-1 - after_unwind].code) != BPF_JMP) {
			if (cancel_goto) {
				pr_err_once("cancel_goto at insn %d follows no call\n", i);
				return -EFAULT;
			}
			/* After an access to arena. Its last insn is the one that can fault. */
			ret_addr = ctx->idx;
		}
		/*
		 * Else 'bl foo; mov x8, x0' is in front. After the call of a subprog
		 * the target doesn't miss the mov: r0 is x8 in the subprog too, and
		 * its epilogue copies x8 to x0 and leaves x8 as it is. After the
		 * call of a helper the entry points to a landing.
		 */
		ret = add_goto_exentry(ctx, insn, ret_addr, &landing[after_unwind]);
		if (!ret && after_unwind)
			ret = add_goto_exentry(ctx, insn - 1, ret_addr, &landing[0]);
		if (ret)
			return ret;
		/* build_landings() emits the landings in the order of the insns */
		for (j = 0; j < 2; j++)
			if (landing[j] >= 0)
				ctx->landing_ex[ctx->landing_idx++] = landing[j];
		break;
	}
	/* function return */
	case BPF_JMP | BPF_EXIT:
		if (bpf_is_unwind_exit(insn) && bpf_prog_can_unwind(ctx->prog)) {
			emit_unwind_exit(ctx, bpf_unwind_fixup);
			break;
		}
		if (bpf_is_cancel_exit(insn) && bpf_prog_can_unwind(ctx->prog)) {
			emit_unwind_exit(ctx, bpf_cancel_fixup);
			break;
		}
		/* Optimization: when last instruction is EXIT,
		   simply fallthrough to epilogue. */
		if (i == ctx->prog->len - 1)
			break;
		jmp_offset = epilogue_offset(ctx);
		check_imm26(jmp_offset);
		emit(A64_B(jmp_offset), ctx);
		break;

	/* dst = imm64 */
	case BPF_LD | BPF_IMM | BPF_DW:
	{
		const struct bpf_insn insn1 = insn[1];
		u64 imm64;

		imm64 = (u64)insn1.imm << 32 | (u32)imm;
		if (bpf_pseudo_func(insn))
			emit_addr_mov_i64(dst, imm64, ctx);
		else
			emit_a64_mov_i64(dst, imm64, ctx);

		return 1;
	}

	/* LDX: dst = (u64)*(unsigned size *)(src + off) */
	case BPF_LDX | BPF_MEM | BPF_W:
	case BPF_LDX | BPF_MEM | BPF_H:
	case BPF_LDX | BPF_MEM | BPF_B:
	case BPF_LDX | BPF_MEM | BPF_DW:
		if (insn->src_reg == BPF_REG_PARAMS) {
			emit_stack_arg_load(dst, off, ctx);
			break;
		}
		fallthrough;
	case BPF_LDX | BPF_PROBE_MEM | BPF_DW:
	case BPF_LDX | BPF_PROBE_MEM | BPF_W:
	case BPF_LDX | BPF_PROBE_MEM | BPF_H:
	case BPF_LDX | BPF_PROBE_MEM | BPF_B:
	/* LDXS: dst_reg = (s64)*(signed size *)(src_reg + off) */
	case BPF_LDX | BPF_MEMSX | BPF_B:
	case BPF_LDX | BPF_MEMSX | BPF_H:
	case BPF_LDX | BPF_MEMSX | BPF_W:
	case BPF_LDX | BPF_PROBE_MEMSX | BPF_B:
	case BPF_LDX | BPF_PROBE_MEMSX | BPF_H:
	case BPF_LDX | BPF_PROBE_MEMSX | BPF_W:
	case BPF_LDX | BPF_PROBE_MEM32 | BPF_B:
	case BPF_LDX | BPF_PROBE_MEM32 | BPF_H:
	case BPF_LDX | BPF_PROBE_MEM32 | BPF_W:
	case BPF_LDX | BPF_PROBE_MEM32 | BPF_DW:
	case BPF_LDX | BPF_PROBE_MEM32SX | BPF_B:
	case BPF_LDX | BPF_PROBE_MEM32SX | BPF_H:
	case BPF_LDX | BPF_PROBE_MEM32SX | BPF_W:
		off_adj = off;
		if (BPF_MODE(insn->code) == BPF_PROBE_MEM ||
		    BPF_MODE(insn->code) == BPF_PROBE_MEMSX) {
			/*
			 * Read zero instead of user memory. Bit 55 of an address
			 * selects the user or the kernel page table. The bits
			 * above it don't tell: the CPU ignores the top byte of
			 * a user address.
			 */
			if (off) {
				emit_a64_add_i(1, tmp2, src, tmp, off, ctx);
				src = tmp2;
				off_adj = 0;
			}
			emit(A64_TST_I(1, src, BIT(55)), ctx);
			emit(A64_B_(A64_COND_NE, 3), ctx);
			emit(A64_MOVZ(1, dst, 0, 0), ctx);
			emit(A64_B(2), ctx);
		}
		if (BPF_MODE(insn->code) == BPF_PROBE_MEM32 ||
		    BPF_MODE(insn->code) == BPF_PROBE_MEM32SX)
			emit_arena_ldst(code, dst, src, off, tmp2, tmp, ctx);
		else
			emit_ldst(code, dst, src, off_adj, tmp, ctx);

		ret = add_exception_handler(env, insn, ctx, dst);
		if (ret)
			return ret;
		break;

	/* speculation barrier against v1 and v4 */
	case BPF_ST | BPF_NOSPEC:
		if (alternative_has_cap_likely(ARM64_HAS_SB)) {
			emit(A64_SB, ctx);
		} else {
			emit(A64_DSB_NSH, ctx);
			emit(A64_ISB, ctx);
		}
		break;

	/* ST: *(size *)(dst + off) = imm */
	case BPF_ST | BPF_MEM | BPF_W:
	case BPF_ST | BPF_MEM | BPF_H:
	case BPF_ST | BPF_MEM | BPF_B:
	case BPF_ST | BPF_MEM | BPF_DW:
		if (insn->dst_reg == BPF_REG_PARAMS) {
			emit_stack_arg_store_imm(imm, off, tmp, ctx);
			break;
		}
		fallthrough;
	case BPF_ST | BPF_PROBE_MEM32 | BPF_B:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_H:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_W:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_DW:
		/* A zero comes from the zero register, any other imm through a register */
		if (imm)
			emit_a64_mov_i(1, tmp, imm, ctx);
		if (BPF_MODE(insn->code) == BPF_PROBE_MEM32)
			emit_arena_ldst(code, imm ? tmp : A64_ZR, dst, off, tmp3, tmp2, ctx);
		else
			emit_ldst(code, imm ? tmp : A64_ZR, dst, off, tmp2, ctx);

		ret = add_exception_handler(env, insn, ctx, DONT_CLEAR);
		if (ret)
			return ret;
		break;

	/* STX: *(size *)(dst + off) = src */
	case BPF_STX | BPF_MEM | BPF_W:
	case BPF_STX | BPF_MEM | BPF_H:
	case BPF_STX | BPF_MEM | BPF_B:
	case BPF_STX | BPF_MEM | BPF_DW:
		if (insn->dst_reg == BPF_REG_PARAMS) {
			emit_stack_arg_store(src, off, ctx);
			break;
		}
		fallthrough;
	case BPF_STX | BPF_PROBE_MEM32 | BPF_B:
	case BPF_STX | BPF_PROBE_MEM32 | BPF_H:
	case BPF_STX | BPF_PROBE_MEM32 | BPF_W:
	case BPF_STX | BPF_PROBE_MEM32 | BPF_DW:
		if (BPF_MODE(insn->code) == BPF_PROBE_MEM32)
			emit_arena_ldst(code, src, dst, off, tmp2, tmp, ctx);
		else
			emit_ldst(code, src, dst, off, tmp, ctx);

		ret = add_exception_handler(env, insn, ctx, DONT_CLEAR);
		if (ret)
			return ret;
		break;

	case BPF_STX | BPF_ATOMIC | BPF_B:
	case BPF_STX | BPF_ATOMIC | BPF_H:
	case BPF_STX | BPF_ATOMIC | BPF_W:
	case BPF_STX | BPF_ATOMIC | BPF_DW:
	case BPF_STX | BPF_PROBE_ATOMIC | BPF_B:
	case BPF_STX | BPF_PROBE_ATOMIC | BPF_H:
	case BPF_STX | BPF_PROBE_ATOMIC | BPF_W:
	case BPF_STX | BPF_PROBE_ATOMIC | BPF_DW:
		if (bpf_atomic_is_load_store(insn))
			ret = emit_atomic_ld_st(insn, ctx);
		else if (cpus_have_cap(ARM64_HAS_LSE_ATOMICS))
			ret = emit_lse_atomic(insn, ctx);
		else
			ret = emit_ll_sc_atomic(insn, ctx);
		if (ret)
			return ret;

		if (BPF_MODE(insn->code) == BPF_PROBE_ATOMIC ||
		    bpf_insn_maybe_misaligned(env, ctx->prog, i)) {
			/*
			 * A load-acquire reads into dst_reg, and a read-modify-write
			 * carrying BPF_FETCH reads the old value into src_reg, or into
			 * r0 for a BPF_CMPXCHG. Clear that register on fault, the
			 * remaining atomics have no destination register.
			 */
			int load_reg = bpf_atomic_load_reg(insn);

			ret = add_exception_handler(env, insn, ctx, load_reg < 0 ?
						    DONT_CLEAR : bpf2a64[load_reg]);
			if (ret)
				return ret;
		}
		break;

	default:
		pr_err_once("unknown opcode %02x\n", code);
		return -EINVAL;
	}

	return 0;
}

static int build_body(struct bpf_verifier_env *env, struct jit_ctx *ctx, bool extra_pass)
{
	const struct bpf_prog *prog = ctx->prog;
	int i;

	/*
	 * - offset[0] offset of the end of prologue,
	 *   start of the 1st instruction.
	 * - offset[1] - offset of the end of 1st instruction,
	 *   start of the 2nd instruction
	 * [....]
	 * - offset[3] - offset of the end of 3rd instruction,
	 *   start of 4th instruction
	 */
	for (i = 0; i < prog->len; i++) {
		const struct bpf_insn *insn = &prog->insnsi[i];
		int ret;

		ctx->offset[i] = ctx->idx;
		ret = build_insn(env, insn, ctx, extra_pass);
		if (ret > 0) {
			i++;
			ctx->offset[i] = ctx->idx;
			continue;
		}
		if (ret)
			return ret;
	}
	/*
	 * offset is allocated with prog->len + 1 so fill in
	 * the last element with the offset after the last
	 * instruction (end of program)
	 */
	ctx->offset[i] = ctx->idx;

	return 0;
}

static int validate_code(struct jit_ctx *ctx)
{
	int i;

	for (i = 0; i < ctx->idx; i++) {
		u32 a64_insn = le32_to_cpu(ctx->image[i]);

		if (a64_insn == AARCH64_BREAK_FAULT)
			return -1;
	}
	return 0;
}

static int validate_ctx(struct jit_ctx *ctx)
{
	if (validate_code(ctx))
		return -1;

	if (WARN_ON_ONCE(ctx->exentry_idx != ctx->prog->aux->num_exentries))
		return -1;

	return 0;
}

static void priv_stack_init_guard(void __percpu *priv_stack_ptr, int alloc_size)
{
	int cpu, underflow_idx = (alloc_size - PRIV_STACK_GUARD_SZ) >> 3;
	u64 *stack_ptr;

	for_each_possible_cpu(cpu) {
		stack_ptr = per_cpu_ptr(priv_stack_ptr, cpu);
		stack_ptr[0] = PRIV_STACK_GUARD_VAL;
		stack_ptr[1] = PRIV_STACK_GUARD_VAL;
		stack_ptr[underflow_idx] = PRIV_STACK_GUARD_VAL;
		stack_ptr[underflow_idx + 1] = PRIV_STACK_GUARD_VAL;
	}
}

static void priv_stack_check_guard(void __percpu *priv_stack_ptr, int alloc_size,
				   struct bpf_prog *prog)
{
	int cpu, underflow_idx = (alloc_size - PRIV_STACK_GUARD_SZ) >> 3;
	u64 *stack_ptr;

	for_each_possible_cpu(cpu) {
		stack_ptr = per_cpu_ptr(priv_stack_ptr, cpu);
		if (stack_ptr[0] != PRIV_STACK_GUARD_VAL ||
		    stack_ptr[1] != PRIV_STACK_GUARD_VAL ||
		    stack_ptr[underflow_idx] != PRIV_STACK_GUARD_VAL ||
		    stack_ptr[underflow_idx + 1] != PRIV_STACK_GUARD_VAL) {
			pr_err("BPF private stack overflow/underflow detected for prog %sx\n",
			       bpf_jit_get_prog_name(prog));
			break;
		}
	}
}

struct arm64_jit_data {
	struct bpf_binary_header *header;
	u8 *ro_image;
	struct bpf_binary_header *ro_header;
	struct jit_ctx ctx;
};

struct bpf_prog *bpf_int_jit_compile(struct bpf_verifier_env *env, struct bpf_prog *prog)
{
	int image_size, prog_size, extable_size, extable_align, extable_offset;
	struct bpf_binary_header *header;
	struct bpf_binary_header *ro_header = NULL;
	struct arm64_jit_data *jit_data;
	void __percpu *priv_stack_ptr = NULL;
	bool was_classic = bpf_prog_was_classic(prog);
	int priv_stack_alloc_sz;
	bool extra_pass = false;
	struct jit_ctx ctx;
	u8 *image_ptr;
	u8 *ro_image_ptr;
	int body_idx;
	int exentry_idx;
	int nr_landings = 0;
	int out_cnt;
	int i;

	if (!prog->jit_requested)
		return prog;

	jit_data = prog->aux->jit_data;
	if (!jit_data) {
		jit_data = kzalloc_obj(*jit_data);
		if (!jit_data)
			return prog;
		prog->aux->jit_data = jit_data;
	}
	priv_stack_ptr = prog->aux->priv_stack_ptr;
	if (!priv_stack_ptr && prog->aux->jits_use_priv_stack) {
		/* Allocate actual private stack size with verifier-calculated
		 * stack size plus two memory guards to protect overflow and
		 * underflow.
		 */
		priv_stack_alloc_sz = round_up(prog->aux->stack_depth, 16) +
				      2 * PRIV_STACK_GUARD_SZ;
		priv_stack_ptr = __alloc_percpu_gfp(priv_stack_alloc_sz, 16, GFP_KERNEL);
		if (!priv_stack_ptr)
			goto out_priv_stack;

		priv_stack_init_guard(priv_stack_ptr, priv_stack_alloc_sz);
		prog->aux->priv_stack_ptr = priv_stack_ptr;
	}
	if (jit_data->ctx.offset) {
		ctx = jit_data->ctx;
		ro_image_ptr = jit_data->ro_image;
		ro_header = jit_data->ro_header;
		header = jit_data->header;
		image_ptr = (void *)header + ((void *)ro_image_ptr
						 - (void *)ro_header);
		extra_pass = true;
		prog_size = sizeof(u32) * ctx.idx;
		goto skip_init_ctx;
	}
	memset(&ctx, 0, sizeof(ctx));
	ctx.prog = prog;

	ctx.offset = kvzalloc_objs(int, prog->len + 1);
	if (ctx.offset == NULL)
		goto out_off;
	ctx.tb = kvzalloc_objs(unsigned long, BITS_TO_LONGS(prog->len));
	if (ctx.tb == NULL)
		goto out_off;

	for (i = 1; i < prog->len; i++)
		if (bpf_is_pad_goto(&prog->insnsi[i]) &&
		    goto_has_landing(prog, &prog->insnsi[i]))
			nr_landings++;
	if (nr_landings) {
		ctx.landing_ex = kvzalloc_objs(int, nr_landings);
		if (ctx.landing_ex == NULL)
			goto out_off;
	}

	if (bpf_prog_uses_arena_insns(prog)) {
		ctx.user_vm_start = bpf_arena_get_user_vm_start(prog->aux->arena);
		ctx.arena_vm_start = bpf_arena_get_kern_vm_start(prog->aux->arena);
	}

	out_cnt = bpf_out_stack_arg_cnt(env, prog);
	if (out_cnt) {
		int nr_on_stack = out_cnt - NR_STACK_ARG_REGS;

		if (nr_on_stack > 0)
			ctx.stack_arg_size = round_up(nr_on_stack * sizeof(u64), 16);
	}

	if (priv_stack_ptr)
		ctx.priv_sp_used = true;

	for (i = 0; i < prog->len; i++)
		prog->aux->num_exentries += bpf_insn_maybe_misaligned(env, prog, i);

	plan_short_frame(&ctx);

	/* Pass 1: Estimate the maximum image size.
	 *
	 * BPF line info needs ctx->offset[i] to be the offset of
	 * instruction[i] in jited image, so build prologue first.
	 */
	if (build_prologue(&ctx, was_classic, bpf_prog_cfi_stub(env, prog)))
		goto out_off;

	if (build_body(env, &ctx, extra_pass))
		goto out_off;
	find_tb(&ctx);

	ctx.epilogue_offset = ctx.idx;
	build_epilogue(&ctx, was_classic, false);
	if (build_landings(&ctx))
		goto out_off;
	build_plt(&ctx);

	extable_align = __alignof__(struct exception_table_entry);
	extable_size = prog->aux->num_exentries *
		sizeof(struct exception_table_entry);

	/* Now we know the maximum image size. */
	prog_size = sizeof(u32) * ctx.idx;
	/* also allocate space for plt target */
	extable_offset = round_up(prog_size + PLT_TARGET_SIZE, extable_align);
	image_size = extable_offset + extable_size;
	ro_header = bpf_jit_binary_pack_alloc(image_size, &ro_image_ptr,
					      sizeof(u64), &header, &image_ptr,
					      jit_fill_hole, was_classic);
	if (!ro_header)
		goto out_off;

	/* Pass 2: Determine jited position and result for each instruction */

	/*
	 * Use the image(RW) for writing the JITed instructions. But also save
	 * the ro_image(RX) for calculating the offsets in the image. The RW
	 * image will be later copied to the RX image from where the program
	 * will run. The bpf_jit_binary_pack_finalize() will do this copy in the
	 * final step.
	 */
	ctx.image = (__le32 *)image_ptr;
	ctx.ro_image = (__le32 *)ro_image_ptr;
	if (extable_size)
		prog->aux->extable = (void *)ro_image_ptr + extable_offset;
skip_init_ctx:
	ctx.idx = 0;
	ctx.exentry_idx = 0;
	ctx.landing_idx = 0;
	ctx.write = true;

	build_prologue(&ctx, was_classic, bpf_prog_cfi_stub(env, prog));

	/* Record exentry_idx and body_idx before first build_body */
	exentry_idx = ctx.exentry_idx;
	body_idx = ctx.idx;
	/* Dont write body instructions to memory for now */
	ctx.write = false;

	if (build_body(env, &ctx, extra_pass))
		goto out_free_hdr;

	ctx.epilogue_offset = ctx.idx;
	ctx.exentry_idx = exentry_idx;
	ctx.landing_idx = 0;
	ctx.idx = body_idx;
	ctx.write = true;

	/* Pass 3: Adjust jump offset and write final image */
	if (build_body(env, &ctx, extra_pass) ||
		WARN_ON_ONCE(ctx.idx != ctx.epilogue_offset))
		goto out_free_hdr;

	build_epilogue(&ctx, was_classic, false);
	if (build_landings(&ctx))
		goto out_free_hdr;
	build_plt(&ctx);

	/* Extra pass to validate JITed code. */
	if (validate_ctx(&ctx))
		goto out_free_hdr;

	/* update the real prog size */
	prog_size = sizeof(u32) * ctx.idx;

	/* And we're done. */
	if (bpf_jit_enable > 1)
		bpf_jit_dump(prog->len, prog_size, 2, ctx.image);

	if (!prog->is_func || extra_pass) {
		/* The jited image may shrink since the jited result for
		 * BPF_CALL to subprog may be changed from indirect call
		 * to direct call.
		 */
		if (extra_pass && ctx.idx > jit_data->ctx.idx) {
			pr_err_once("multi-func JIT bug %d > %d\n",
				    ctx.idx, jit_data->ctx.idx);
			goto out_free_hdr;
		}
		if (WARN_ON(bpf_jit_binary_pack_finalize(ro_header, header))) {
			/* ro_header and header has been freed */
			ro_header = NULL;
			header = NULL;
			goto out_free_hdr;
		}
	} else {
		jit_data->ctx = ctx;
		jit_data->ro_image = ro_image_ptr;
		jit_data->header = header;
		jit_data->ro_header = ro_header;
	}

	prog->bpf_func = (void *)ctx.ro_image + cfi_get_offset();
	/* offset[] counts from the image, not from bpf_func */
	if (bpf_prog_fault_pad(env, prog))
		prog->aux->fault_pad =
			(unsigned long)&ctx.ro_image[ctx.offset[bpf_prog_fault_pad(env, prog)]];
	prog->jited = 1;
	prog->jited_len = prog_size - cfi_get_offset();

	if (!prog->is_func || extra_pass) {
		/* offset[prog->len] is the size of program */
		for (i = 0; i <= prog->len; i++)
			ctx.offset[i] *= AARCH64_INSN_SIZE;
		bpf_prog_fill_jited_linfo(prog, ctx.offset + 1);
		/*
		 * The bpf_prog_update_insn_ptrs function expects offsets to
		 * point to the first byte of the jitted instruction (unlike
		 * the bpf_prog_fill_jited_linfo above, which, for historical
		 * reasons, expects to point to the next instruction)
		 */
		bpf_prog_update_insn_ptrs(prog, ctx.offset, ctx.ro_image);
out_off:
		if (!ro_header && priv_stack_ptr) {
			free_percpu(priv_stack_ptr);
			prog->aux->priv_stack_ptr = NULL;
		}
		kvfree(ctx.offset);
		kvfree(ctx.tb);
		kvfree(ctx.landing_ex);
out_priv_stack:
		kfree(jit_data);
		prog->aux->jit_data = NULL;
	}

	return prog;

out_free_hdr:
	if (extra_pass) {
		prog->bpf_func = NULL;
		prog->jited = 0;
		prog->jited_len = 0;
	}
	if (header) {
		bpf_arch_text_copy(&ro_header->size, &header->size,
				   sizeof(header->size));
		bpf_jit_binary_pack_free(ro_header, header);
		/* The private stack goes with the image, see out_off */
		ro_header = NULL;
		header = NULL;
	}
	goto out_off;
}

bool bpf_jit_supports_private_stack(void)
{
	return true;
}

bool bpf_jit_supports_arena_stack(void)
{
	return true;
}

bool bpf_jit_supports_kfunc_call(void)
{
	return true;
}

bool bpf_jit_supports_kfunc_ret_reg_pair(void)
{
	return true;
}

bool bpf_jit_supports_unwind(void)
{
	return true;
}

const struct bpf_jit_arg_abi *bpf_jit_arg_abi(void)
{
	return &arm64_arg_abi;
}

bool bpf_jit_supports_stack_args(void)
{
	return true;
}

bool bpf_jit_supports_arena_args(void)
{
	return true;
}

void *bpf_arch_text_copy(void *dst, void *src, size_t len)
{
	if (!aarch64_insn_copy(dst, src, len))
		return ERR_PTR(-EINVAL);
	return dst;
}

u64 bpf_jit_alloc_exec_limit(void)
{
	return VMALLOC_END - VMALLOC_START;
}

/* Indicate the JIT backend supports mixing bpf2bpf and tailcalls. */
bool bpf_jit_supports_subprog_tailcalls(void)
{
	return true;
}

bool bpf_jit_supports_callx(void)
{
	return true;
}

bool bpf_jit_supports_hmul(void)
{
	return true;
}

bool bpf_jit_supports_large_stack(void)
{
	return true;
}

/*
 * A program returns 64 bits. The caller of the traced function, or of the
 * struct_ops member, reads only the low ret_size bytes of x0. Extend them to
 * 64 bits as the return type says. That is the value which the trampoline
 * tests, which fexit programs read and which the caller gets.
 */
static void emit_narrow_ret(struct jit_ctx *ctx, const struct btf_func_model *m)
{
	int msb = m->ret_size * 8 - 1;

	if (!m->ret_size || m->ret_size >= sizeof(u64))
		return;

	if (m->ret_flags & BTF_FMODEL_SIGNED_ARG)
		emit(A64_SBFM(1, A64_R(0), A64_R(0), 0, msb), ctx);
	else
		emit(A64_UBFM(1, A64_R(0), A64_R(0), 0, msb), ctx);

	if (m->ret_flags & BTF_FMODEL_BOOL_RET) {
		/* The caller may assume that a bool is 0 or 1 */
		emit(A64_CBZ(1, A64_R(0), 2), ctx);
		emit(A64_MOVZ(1, A64_R(0), 1, 0), ctx);
	}
}

static void invoke_bpf_prog(struct jit_ctx *ctx, struct bpf_tramp_image *im,
			    const struct btf_func_model *m,
			    struct bpf_tramp_node *node, int bargs_off,
			    int retval_off, int run_ctx_off, bool save_ret)
{
	void *skip;
	__le32 *branch;
	u64 enter_prog;
	u64 exit_prog;
	struct bpf_prog *p = node->link->prog;
	int cookie_off = offsetof(struct bpf_tramp_run_ctx, bpf_cookie);

	enter_prog = (u64)bpf_trampoline_enter(p);
	exit_prog = (u64)bpf_trampoline_exit(p);

	/* nop, patched to skip this prog when it is detached */
	skip = ctx->ro_image + ctx->idx;
	emit(A64_NOP, ctx);

	if (node->cookie == 0) {
		/* if cookie is zero, one instruction is enough to store it */
		emit(A64_STR64I(A64_ZR, A64_SP, run_ctx_off + cookie_off), ctx);
	} else {
		emit_a64_mov_i64(A64_R(10), node->cookie, ctx);
		emit(A64_STR64I(A64_R(10), A64_SP, run_ctx_off + cookie_off),
		     ctx);
	}

	/* save p to callee saved register x19 to avoid loading p with mov_i64
	 * each time.
	 */
	emit_addr_mov_i64(A64_R(19), (const u64)p, ctx);

	/* arg1: prog */
	emit(A64_MOV(1, A64_R(0), A64_R(19)), ctx);
	/* arg2: &run_ctx */
	emit(A64_ADD_I(1, A64_R(1), A64_SP, run_ctx_off), ctx);

	emit_call(enter_prog, ctx);

	/* save return value to callee saved register x20 */
	emit(A64_MOV(1, A64_R(20), A64_R(0)), ctx);

	/* if (__bpf_prog_enter(prog) == 0)
	 *         goto skip_exec_of_prog;
	 */
	branch = ctx->image + ctx->idx;
	emit(A64_NOP, ctx);

	emit(A64_ADD_I(1, A64_R(0), A64_SP, bargs_off), ctx);
	if (!p->jited)
		emit_addr_mov_i64(A64_R(1), (const u64)p->insnsi, ctx);

	emit_call((const u64)p->bpf_func, ctx);

	if (save_ret) {
		emit_narrow_ret(ctx, m);
		emit(A64_STR64I(A64_R(0), A64_SP, retval_off), ctx);
	}

	if (ctx->image) {
		int offset = &ctx->image[ctx->idx] - branch;
		*branch = cpu_to_le32(A64_CBZ(1, A64_R(0), offset));
	}

	/* arg1: prog */
	emit(A64_MOV(1, A64_R(0), A64_R(19)), ctx);
	/* arg2: start time */
	emit(A64_MOV(1, A64_R(1), A64_R(20)), ctx);
	/* arg3: &run_ctx */
	emit(A64_ADD_I(1, A64_R(2), A64_SP, run_ctx_off), ctx);

	emit_call(exit_prog, ctx);

	bpf_tramp_image_add_skip(im, p, skip, ctx->ro_image + ctx->idx);
}

static void invoke_bpf_mod_ret(struct jit_ctx *ctx, struct bpf_tramp_image *im,
			       const struct btf_func_model *m,
			       struct bpf_tramp_nodes *tn, int bargs_off,
			       int retval_off, int run_ctx_off, __le32 **branches)
{
	int i;

	/* The first fmod_ret program will receive a garbage return value.
	 * Set this to 0 to avoid confusing the program.
	 */
	emit(A64_STR64I(A64_ZR, A64_SP, retval_off), ctx);
	for (i = 0; i < tn->nr_nodes; i++) {
		invoke_bpf_prog(ctx, im, m, tn->nodes[i], bargs_off, retval_off,
				run_ctx_off, true);
		/* if (*(u64 *)(sp + retval_off) !=  0)
		 *	goto do_fexit;
		 */
		emit(A64_LDR64I(A64_R(10), A64_SP, retval_off), ctx);
		/* Save the location of branch, and generate a nop.
		 * This nop will be replaced with a cbnz later.
		 */
		branches[i] = ctx->image + ctx->idx;
		emit(A64_NOP, ctx);
	}
}

struct arg_aux {
	/* how many args are passed through registers, the rest of the args are
	 * passed through stack
	 */
	int args_in_regs;
	/* how many registers are used to pass arguments */
	int regs_for_args;
	/* how much stack is used for additional args passed to bpf program
	 * that did not fit in original function registers
	 */
	int bstack_for_args;
	/* home much stack is used for additional args passed to the
	 * original function when called from trampoline (this one needs
	 * arguments to be properly aligned)
	 */
	int ostack_for_args;
	/* where AAPCS64 puts each argument slot: an argument register below
	 * the eighth, an on-stack argument slot from it up
	 */
	u8 pos_of_slot[MAX_BPF_FUNC_ARG_SLOTS];
};

static int calc_arg_aux(const struct btf_func_model *m,
			 struct arg_aux *a)
{
	int slots, i, slot, total;

	total = bpf_jit_place_args(&arm64_arg_abi, m, a->pos_of_slot);
	if (total > MAX_BPF_FUNC_ARGS)
		return -ENOTSUPP;

	/* verifier ensures m->nr_args <= MAX_BPF_FUNC_ARGS */
	for (i = 0, slot = 0; i < m->nr_args; i++) {
		slots = (m->arg_size[i] + 7) / 8;
		if (a64_arg_on_stack(a->pos_of_slot[slot])) /* passed through register ? */
			break;
		slot += slots;
	}

	a->args_in_regs = i;
	a->regs_for_args = slot;
	a->ostack_for_args = 0;
	a->bstack_for_args = 0;

	/* the rest arguments are passed through stack */
	for (; i < m->nr_args; i++)
		a->bstack_for_args += ((m->arg_size[i] + 7) / 8) * 8;

	/* the outgoing area reaches the last slot, over any alignment hole */
	if (a->bstack_for_args)
		a->ostack_for_args = a64_arg_stack_off(a->pos_of_slot[total - 1]) + 8;

	return 0;
}

static void clear_garbage(struct jit_ctx *ctx, int reg, int effective_bytes)
{
	if (effective_bytes) {
		int garbage_bits = 64 - 8 * effective_bytes;
		/* garbage bits are at the left end */
		emit(A64_LSL(1, reg, reg, garbage_bits), ctx);
		emit(A64_LSR(1, reg, reg, garbage_bits), ctx);
	}
}

/*
 * Convert an arena kernel address into the arena pointer form on its way into
 * the BPF ctx, dst = (u32)(src - kern_vm_start), with @base_lo holding the low
 * 32 bits of kern_vm_start. A nullable arg preserves NULL, tested on the full
 * 64-bit kernel pointer. The 32-bit subtraction both truncates and clears the
 * upper half, so the stored value satisfies the JIT invariant for arena
 * pointer registers.
 */
static void emit_arena_arg_conv(struct jit_ctx *ctx, u8 dst, u8 src, bool nullable, u8 base_lo)
{
	if (nullable) {
		if (dst != src)
			emit(A64_MOV(1, dst, src), ctx);
		/* skip the subtraction so that NULL stays NULL */
		emit(A64_CBZ(1, dst, 2), ctx);
		src = dst;
	}
	emit(A64_SUB(0, dst, src, base_lo), ctx);
}

static void save_args(struct jit_ctx *ctx, int bargs_off, int oargs_off,
		      const struct btf_func_model *m, const struct arg_aux *a,
		      bool for_call_origin, bool is_struct_ops, u64 arena_base)
{
	u8 tmp = bpf2a64[TMP_REG_1];
	u8 base_lo = bpf2a64[TMP_REG_2];
	int i, reg, slot, soff, slots;

	/* only the low 32 bits of the base take part in the subtraction */
	if (arena_base)
		emit_a64_mov_i(0, base_lo, (s32)(u32)arena_base, ctx);

	/* store arguments to the stack for the bpf program, or restore
	 * arguments from stack for the original function
	 */
	for (i = 0, slot = 0; i < a->args_in_regs; i++) {
		bool arena_arg = arena_base && (m->arg_flags[i] & BTF_FMODEL_ARENA_ARG);
		bool nullable = m->arg_flags[i] & BTF_FMODEL_NULLABLE_ARG;

		slots = (m->arg_size[i] + 7) / 8;
		while (slots-- > 0) {
			reg = a->pos_of_slot[slot++];
			if (for_call_origin) {
				emit(A64_LDR64I(reg, A64_SP, bargs_off), ctx);
			} else if (arena_arg) {
				emit_arena_arg_conv(ctx, tmp, reg, nullable, base_lo);
				emit(A64_STR64I(tmp, A64_SP, bargs_off), ctx);
			} else {
				emit(A64_STR64I(reg, A64_SP, bargs_off), ctx);
			}
			bargs_off += 8;
		}
	}

	/*
	 * On-stack arguments start above the frame(s) pushed by the trampoline
	 * prologue. Entered through the fentry call from a traced function, the
	 * prologue saves both the parent (FP/x9) and the traced function
	 * (FP/LR) frames, so the arguments start at FP + 32. A struct_ops
	 * callback is called indirectly and only the FP/LR frame is saved, so
	 * they start at FP + 16.
	 *
	 * The outgoing area mirrors the incoming one, hole and all; only the
	 * bpf program takes the arguments packed.
	 */
	soff = is_struct_ops ? 16 : 32;

	/* save on stack arguments */
	for (i = a->args_in_regs; i < m->nr_args; i++) {
		bool arena_arg = arena_base && (m->arg_flags[i] & BTF_FMODEL_ARENA_ARG);
		bool nullable = m->arg_flags[i] & BTF_FMODEL_NULLABLE_ARG;

		slots = (m->arg_size[i] + 7) / 8;
		/* verifier ensures arg_size <= 16, so slots equals 1 or 2 */
		while (slots-- > 0) {
			int off = a64_arg_stack_off(a->pos_of_slot[slot++]);

			emit(A64_LDR64I(tmp, A64_FP, soff + off), ctx);
			/* if there is unused space in the last slot, clear
			 * the garbage contained in the space.
			 */
			if (slots == 0 && !for_call_origin)
				clear_garbage(ctx, tmp, m->arg_size[i] % 8);
			/*
			 * No guard on for_call_origin here: only the indirect
			 * trampoline is given a base, and it never calls the
			 * original function, so arguments are never converted
			 * on their way back out to it. See the WARN_ON_ONCE()
			 * in prepare_trampoline().
			 */
			if (arena_arg)
				emit_arena_arg_conv(ctx, tmp, tmp, nullable, base_lo);
			if (for_call_origin)
				emit(A64_STR64I(tmp, A64_SP, oargs_off + off), ctx);
			else
				emit(A64_STR64I(tmp, A64_SP, bargs_off), ctx);
			bargs_off += 8;
		}
	}
}

static void restore_args(struct jit_ctx *ctx, int bargs_off, const struct arg_aux *a)
{
	int slot;

	for (slot = 0; slot < a->regs_for_args; slot++) {
		emit(A64_LDR64I(a->pos_of_slot[slot], A64_SP, bargs_off), ctx);
		bargs_off += 8;
	}
}

static void store_func_meta(struct jit_ctx *ctx, u64 func_meta, int func_meta_off)
{
	emit_a64_mov_i64(A64_R(10), func_meta, ctx);
	emit(A64_STR64I(A64_R(10), A64_SP, func_meta_off), ctx);
}

/* Based on the x86's implementation of arch_prepare_bpf_trampoline().
 *
 * bpf prog and function entry before bpf trampoline hooked:
 *   mov x9, lr
 *   nop
 *
 * bpf prog and function entry after bpf trampoline hooked:
 *   mov x9, lr
 *   bl  <bpf_trampoline or plt>
 *
 */
static int prepare_trampoline(struct jit_ctx *ctx, struct bpf_tramp_image *im,
			      struct bpf_tramp_nodes *tnodes, void *func_addr,
			      const struct btf_func_model *m,
			      const struct arg_aux *a,
			      u32 flags)
{
	int i;
	int stack_size;
	int retaddr_off;
	int regs_off;
	int retval_off;
	int bargs_off;
	int func_meta_off;
	int ip_off;
	int run_ctx_off;
	int oargs_off;
	int nfuncargs;
	struct bpf_tramp_nodes *fentry = &tnodes[BPF_TRAMP_FENTRY];
	struct bpf_tramp_nodes *fexit = &tnodes[BPF_TRAMP_FEXIT];
	struct bpf_tramp_nodes *fmod_ret = &tnodes[BPF_TRAMP_MODIFY_RETURN];
	bool save_ret;
	__le32 **branches = NULL;
	bool is_struct_ops = is_struct_ops_tramp(fentry);
	int cookie_off, cookie_cnt, cookie_bargs_off;
	int fsession_cnt = bpf_fsession_cnt(tnodes);
	u64 arena_base;
	u64 func_meta;

	/*
	 * F_INDIRECT is only compatible with F_RET_FENTRY_RET, it is explicitly
	 * incompatible with F_CALL_ORIG | F_SKIP_FRAME | F_IP_ARG because
	 * @func_addr. Arena conversion relies on this: bpf_tramp_arena_base()
	 * only returns a base for the indirect trampoline, which therefore
	 * never calls the original function with converted arguments.
	 */
	WARN_ON_ONCE((flags & BPF_TRAMP_F_INDIRECT) &&
		     (flags & ~(BPF_TRAMP_F_INDIRECT | BPF_TRAMP_F_RET_FENTRY_RET)));

	arena_base = bpf_tramp_arena_base(m, tnodes, flags);

	/* trampoline stack layout:
	 *                    [ parent ip         ]
	 *                    [ FP                ]
	 * SP + retaddr_off   [ self ip           ]
	 *                    [ FP                ]
	 *
	 *                    [ padding           ] align SP to multiples of 16
	 *
	 *                    [ x20               ] callee saved reg x20
	 * SP + regs_off      [ x19               ] callee saved reg x19
	 *
	 * SP + retval_off    [ return value      ] BPF_TRAMP_F_CALL_ORIG or
	 *                                          BPF_TRAMP_F_RET_FENTRY_RET
	 *                    [ arg reg N         ]
	 *                    [ ...               ]
	 * SP + bargs_off     [ arg reg 1         ] for bpf
	 *
	 * SP + func_meta_off [ regs count, etc   ]
	 *
	 * SP + ip_off        [ traced function   ] BPF_TRAMP_F_IP_ARG flag
	 *
	 *                    [ stack cookie N    ]
	 *                    [ ...               ]
	 * SP + cookie_off    [ stack cookie 1    ]
	 *
	 * SP + run_ctx_off   [ bpf_tramp_run_ctx ]
	 *
	 *                    [ stack arg N       ]
	 *                    [ ...               ]
	 * SP + oargs_off     [ stack arg 1       ] for original func
	 */

	stack_size = 0;
	oargs_off = stack_size;
	if (flags & BPF_TRAMP_F_CALL_ORIG)
		stack_size +=  a->ostack_for_args;

	run_ctx_off = stack_size;
	/* room for bpf_tramp_run_ctx */
	stack_size += round_up(sizeof(struct bpf_tramp_run_ctx), 8);

	cookie_off = stack_size;
	/* room for session cookies */
	cookie_cnt = bpf_fsession_cookie_cnt(tnodes);
	stack_size += cookie_cnt * 8;

	ip_off = stack_size;
	/* room for IP address argument */
	if (flags & BPF_TRAMP_F_IP_ARG)
		stack_size += 8;

	func_meta_off = stack_size;
	/* room for function metadata, such as regs count */
	stack_size += 8;

	bargs_off = stack_size;
	/* room for args */
	nfuncargs = a->regs_for_args + a->bstack_for_args / 8;
	stack_size += 8 * nfuncargs;

	/* room for return value */
	retval_off = stack_size;
	save_ret = flags & (BPF_TRAMP_F_CALL_ORIG | BPF_TRAMP_F_RET_FENTRY_RET);
	if (save_ret)
		stack_size += 8;

	/* room for callee saved registers, currently x19 and x20 are used */
	regs_off = stack_size;
	stack_size += 16;

	/* round up to multiples of 16 to avoid SPAlignmentFault */
	stack_size = round_up(stack_size, 16);

	/* return address locates above FP */
	retaddr_off = stack_size + 8;

	if (flags & BPF_TRAMP_F_INDIRECT) {
		/*
		 * Indirect call for bpf_struct_ops
		 */
		emit_kcfi(cfi_get_func_hash(func_addr), ctx);
	}
	/* bpf trampoline may be invoked by 3 instruction types:
	 * 1. bl, attached to bpf prog or kernel function via short jump
	 * 2. br, attached to bpf prog or kernel function via long jump
	 * 3. blr, working as a function pointer, used by struct_ops.
	 * So BTI_JC should used here to support both br and blr.
	 */
	emit_bti(A64_BTI_JC, ctx);

	/* x9 is not set for struct_ops */
	if (!is_struct_ops) {
		/* frame for parent function */
		emit(A64_PUSH(A64_FP, A64_R(9), A64_SP), ctx);
		emit(A64_MOV(1, A64_FP, A64_SP), ctx);
	}

	/* frame for patched function for tracing, or caller for struct_ops */
	emit(A64_PUSH(A64_FP, A64_LR, A64_SP), ctx);
	emit(A64_MOV(1, A64_FP, A64_SP), ctx);

	/* allocate stack space */
	emit(A64_SUB_I(1, A64_SP, A64_SP, stack_size), ctx);

	if (flags & BPF_TRAMP_F_IP_ARG) {
		/* save ip address of the traced function */
		emit_addr_mov_i64(A64_R(10), (const u64)func_addr, ctx);
		emit(A64_STR64I(A64_R(10), A64_SP, ip_off), ctx);
	}

	/* save function metadata */
	func_meta = nfuncargs;
	store_func_meta(ctx, func_meta, func_meta_off);

	/* save args for bpf */
	save_args(ctx, bargs_off, oargs_off, m, a, false, is_struct_ops, arena_base);

	/* save callee saved registers */
	emit(A64_STR64I(A64_R(19), A64_SP, regs_off), ctx);
	emit(A64_STR64I(A64_R(20), A64_SP, regs_off + 8), ctx);

	if (flags & BPF_TRAMP_F_CALL_ORIG) {
		/* for the first pass, assume the worst case */
		if (!ctx->image)
			ctx->idx += 4;
		else
			emit_a64_mov_i64(A64_R(0), (const u64)im, ctx);
		emit_call((const u64)__bpf_tramp_enter, ctx);
	}

	if (fsession_cnt) {
		/* clear all the session cookies' value */
		emit(A64_MOVZ(1, A64_R(10), 0, 0), ctx);
		for (int i = 0; i < cookie_cnt; i++)
			emit(A64_STR64I(A64_R(10), A64_SP, cookie_off + 8 * i), ctx);
		/* clear the return value to make sure fentry always gets 0 */
		emit(A64_STR64I(A64_R(10), A64_SP, retval_off), ctx);
	}

	cookie_bargs_off = (bargs_off - cookie_off) / 8;
	for (i = 0; i < fentry->nr_nodes; i++) {
		if (bpf_prog_calls_session_cookie(fentry->nodes[i])) {
			u64 meta = func_meta | (cookie_bargs_off << BPF_TRAMP_COOKIE_INDEX_SHIFT);

			store_func_meta(ctx, meta, func_meta_off);
			cookie_bargs_off--;
		}
		invoke_bpf_prog(ctx, im, m, fentry->nodes[i], bargs_off,
				retval_off, run_ctx_off,
				flags & BPF_TRAMP_F_RET_FENTRY_RET);
	}

	if (fmod_ret->nr_nodes) {
		branches = kcalloc(fmod_ret->nr_nodes, sizeof(__le32 *),
				   GFP_KERNEL);
		if (!branches)
			return -ENOMEM;

		invoke_bpf_mod_ret(ctx, im, m, fmod_ret, bargs_off, retval_off,
				   run_ctx_off, branches);
	}

	if (flags & BPF_TRAMP_F_CALL_ORIG) {
		/* the original func takes kernel addresses, never converted ones */
		save_args(ctx, bargs_off, oargs_off, m, a, true, is_struct_ops, 0);
		/* call original func */
		emit(A64_LDR64I(A64_R(10), A64_SP, retaddr_off), ctx);
		emit(A64_ADR(A64_LR, AARCH64_INSN_SIZE * 2), ctx);
		emit(A64_RET(A64_R(10)), ctx);
		/* store return value */
		emit(A64_STR64I(A64_R(0), A64_SP, retval_off), ctx);
	}

	/* update the branches saved in invoke_bpf_mod_ret with cbnz */
	for (i = 0; i < fmod_ret->nr_nodes && ctx->image != NULL; i++) {
		int offset = &ctx->image[ctx->idx] - branches[i];
		*branches[i] = cpu_to_le32(A64_CBNZ(1, A64_R(10), offset));
	}

	/* set the "is_return" flag for fsession */
	func_meta |= (1ULL << BPF_TRAMP_IS_RETURN_SHIFT);
	if (fsession_cnt)
		store_func_meta(ctx, func_meta, func_meta_off);

	cookie_bargs_off = (bargs_off - cookie_off) / 8;
	for (i = 0; i < fexit->nr_nodes; i++) {
		if (bpf_prog_calls_session_cookie(fexit->nodes[i])) {
			u64 meta = func_meta | (cookie_bargs_off << BPF_TRAMP_COOKIE_INDEX_SHIFT);

			store_func_meta(ctx, meta, func_meta_off);
			cookie_bargs_off--;
		}
		invoke_bpf_prog(ctx, im, m, fexit->nodes[i], bargs_off, retval_off,
				run_ctx_off, false);
	}

	if (flags & BPF_TRAMP_F_CALL_ORIG) {
		/* for the first pass, assume the worst case */
		if (!ctx->image)
			ctx->idx += 4;
		else
			emit_a64_mov_i64(A64_R(0), (const u64)im, ctx);
		emit_call((const u64)__bpf_tramp_exit, ctx);
	}

	if (flags & BPF_TRAMP_F_RESTORE_REGS)
		restore_args(ctx, bargs_off, a);

	/* restore callee saved register x19 and x20 */
	emit(A64_LDR64I(A64_R(19), A64_SP, regs_off), ctx);
	emit(A64_LDR64I(A64_R(20), A64_SP, regs_off + 8), ctx);

	if (save_ret)
		emit(A64_LDR64I(A64_R(0), A64_SP, retval_off), ctx);

	/* reset SP  */
	emit(A64_MOV(1, A64_SP, A64_FP), ctx);

	if (is_struct_ops) {
		emit(A64_POP(A64_FP, A64_LR, A64_SP), ctx);
		emit(A64_RET(A64_LR), ctx);
	} else {
		/* pop frames */
		emit(A64_POP(A64_FP, A64_LR, A64_SP), ctx);
		emit(A64_POP(A64_FP, A64_R(9), A64_SP), ctx);

		if (flags & BPF_TRAMP_F_SKIP_FRAME) {
			/* skip patched function, return to parent */
			emit(A64_MOV(1, A64_LR, A64_R(9)), ctx);
			emit(A64_RET(A64_R(9)), ctx);
		} else {
			/* return to patched function */
			emit(A64_MOV(1, A64_R(10), A64_LR), ctx);
			emit(A64_MOV(1, A64_LR, A64_R(9)), ctx);
			emit(A64_RET(A64_R(10)), ctx);
		}
	}

	kfree(branches);

	return ctx->idx;
}

bool bpf_jit_supports_fsession(void)
{
	return true;
}

int arch_bpf_trampoline_size(const struct btf_func_model *m, u32 flags,
			     struct bpf_tramp_nodes *tnodes, void *func_addr)
{
	struct jit_ctx ctx = {
		.image = NULL,
		.idx = 0,
	};
	struct bpf_tramp_image im = {};
	struct arg_aux aaux;
	int ret;

	ret = calc_arg_aux(m, &aaux);
	if (ret < 0)
		return ret;

	ret = prepare_trampoline(&ctx, &im, tnodes, func_addr, m, &aaux, flags);
	if (ret < 0)
		return ret;

	return ret < 0 ? ret : ret * AARCH64_INSN_SIZE;
}

void *arch_alloc_bpf_trampoline(unsigned int size)
{
	return bpf_prog_pack_alloc(size, jit_fill_hole, false);
}

void arch_free_bpf_trampoline(void *image, unsigned int size)
{
	bpf_prog_pack_free(image, size);
}

int arch_protect_bpf_trampoline(void *image, unsigned int size)
{
	return 0;
}

int arch_prepare_bpf_trampoline(struct bpf_tramp_image *im, void *ro_image,
				void *ro_image_end, const struct btf_func_model *m,
				u32 flags, struct bpf_tramp_nodes *tnodes,
				void *func_addr)
{
	u32 size = ro_image_end - ro_image;
	struct arg_aux aaux;
	void *image, *tmp;
	int ret;

	/* image doesn't need to be in module memory range, so we can
	 * use kvmalloc.
	 */
	image = kvmalloc(size, GFP_KERNEL);
	if (!image)
		return -ENOMEM;

	struct jit_ctx ctx = {
		.image = image,
		.ro_image = ro_image,
		.idx = 0,
		.write = true,
	};


	jit_fill_hole(image, (unsigned int)(ro_image_end - ro_image));
	ret = calc_arg_aux(m, &aaux);
	if (ret)
		goto out;
	ret = prepare_trampoline(&ctx, im, tnodes, func_addr, m, &aaux, flags);

	if (ret > 0 && validate_code(&ctx) < 0) {
		ret = -EINVAL;
		goto out;
	}

	if (ret > 0)
		ret *= AARCH64_INSN_SIZE;

	tmp = bpf_arch_text_copy(ro_image, image, size);
	if (IS_ERR(tmp)) {
		ret = PTR_ERR(tmp);
		goto out;
	}

out:
	kvfree(image);
	return ret;
}

static bool is_long_jump(void *ip, void *target)
{
	long offset;

	/* NULL target means this is a NOP */
	if (!target)
		return false;

	offset = (long)target - (long)ip;
	return offset < -SZ_128M || offset >= SZ_128M;
}

static int gen_branch_or_nop(enum aarch64_insn_branch_type type, void *ip,
			     void *addr, void *plt, u32 *insn)
{
	void *target;

	if (!addr) {
		*insn = aarch64_insn_gen_nop();
		return 0;
	}

	if (is_long_jump(ip, addr))
		target = plt;
	else
		target = addr;

	*insn = aarch64_insn_gen_branch_imm((unsigned long)ip,
					    (unsigned long)target,
					    type);

	return *insn != AARCH64_BREAK_FAULT ? 0 : -EFAULT;
}

/* Replace the branch instruction from @ip to @old_addr in a bpf prog or a bpf
 * trampoline with the branch instruction from @ip to @new_addr. If @old_addr
 * or @new_addr is NULL, the old or new instruction is NOP.
 *
 * When @ip is the bpf prog entry, a bpf trampoline is being attached or
 * detached. Since bpf trampoline and bpf prog are allocated separately with
 * vmalloc, the address distance may exceed 128MB, the maximum branch range.
 * So long jump should be handled.
 *
 * When a bpf prog is constructed, a plt pointing to empty trampoline
 * dummy_tramp is placed at the end:
 *
 *      bpf_prog:
 *              mov x9, lr
 *              nop // patchsite
 *              ...
 *              ret
 *
 *      plt:
 *              ldr x10, target
 *              br x10
 *      target:
 *              .quad dummy_tramp // plt target
 *
 * This is also the state when no trampoline is attached.
 *
 * When a short-jump bpf trampoline is attached, the patchsite is patched
 * to a bl instruction to the trampoline directly:
 *
 *      bpf_prog:
 *              mov x9, lr
 *              bl <short-jump bpf trampoline address> // patchsite
 *              ...
 *              ret
 *
 *      plt:
 *              ldr x10, target
 *              br x10
 *      target:
 *              .quad dummy_tramp // plt target
 *
 * When a long-jump bpf trampoline is attached, the plt target is filled with
 * the trampoline address and the patchsite is patched to a bl instruction to
 * the plt:
 *
 *      bpf_prog:
 *              mov x9, lr
 *              bl plt // patchsite
 *              ...
 *              ret
 *
 *      plt:
 *              ldr x10, target
 *              br x10
 *      target:
 *              .quad <long-jump bpf trampoline address> // plt target
 *
 * The dummy_tramp is used to prevent another CPU from jumping to unknown
 * locations during the patching process, making the patching process easier.
 */
int bpf_arch_text_poke(void *ip, enum bpf_text_poke_type old_t,
		       enum bpf_text_poke_type new_t, void *old_addr,
		       void *new_addr)
{
	int ret;
	u32 old_insn;
	u32 new_insn;
	u32 replaced;
	struct bpf_plt *plt = NULL;
	unsigned long size = 0UL;
	unsigned long offset = ~0UL;
	enum aarch64_insn_branch_type branch_type;
	char namebuf[KSYM_NAME_LEN];
	void *image = NULL;
	u64 plt_target = 0ULL;
	bool poking_bpf_entry;

	if (!bpf_address_lookup((unsigned long)ip, &size, &offset, namebuf))
		/* Only poking bpf text is supported. Since kernel function
		 * entry is set up by ftrace, we reply on ftrace to poke kernel
		 * functions.
		 */
		return -ENOTSUPP;

	image = ip - offset;
	/* zero offset means we're poking bpf prog entry */
	poking_bpf_entry = (offset == 0UL);

	/* bpf prog entry, find plt and the real patchsite */
	if (poking_bpf_entry) {
		/* plt locates at the end of bpf prog */
		plt = image + size - PLT_TARGET_OFFSET;

		/* skip to the nop instruction in bpf prog entry:
		 * bti c // if BTI enabled
		 * mov x9, x30
		 * nop
		 */
		ip = image + POKE_OFFSET * AARCH64_INSN_SIZE;
	}

	/* long jump is only possible at bpf prog entry */
	if (WARN_ON((is_long_jump(ip, new_addr) || is_long_jump(ip, old_addr)) &&
		    !poking_bpf_entry))
		return -EINVAL;

	branch_type = old_t == BPF_MOD_CALL ? AARCH64_INSN_BRANCH_LINK :
					      AARCH64_INSN_BRANCH_NOLINK;
	if (gen_branch_or_nop(branch_type, ip, old_addr, plt, &old_insn) < 0)
		return -EFAULT;

	branch_type = new_t == BPF_MOD_CALL ? AARCH64_INSN_BRANCH_LINK :
					      AARCH64_INSN_BRANCH_NOLINK;
	if (gen_branch_or_nop(branch_type, ip, new_addr, plt, &new_insn) < 0)
		return -EFAULT;

	if (is_long_jump(ip, new_addr))
		plt_target = (u64)new_addr;
	else if (is_long_jump(ip, old_addr))
		/* if the old target is a long jump and the new target is not,
		 * restore the plt target to dummy_tramp, so there is always a
		 * legal and harmless address stored in plt target, and we'll
		 * never jump from plt to an unknown place.
		 */
		plt_target = (u64)&dummy_tramp;

	/*
	 * non-zero plt_target indicates we're patching a bpf prog,
	 * which is read only. The prog may share its page in the bpf
	 * prog pack with other progs, so write the aligned target
	 * through the text patching fixmap without flipping the
	 * page permissions to avoid racing with concurrent pokers.
	 *
	 * since plt target points to either the new trampoline
	 * or dummy_tramp, even if another CPU reads the old plt
	 * target value before fetching the bl instruction to plt,
	 * it will be brought back by dummy_tramp, so no barrier is
	 * required here.
	 */
	if (plt_target &&
	    aarch64_insn_write_literal_u64(&plt->target, plt_target))
		return -EFAULT;

	/* if the old target and the new target are both long jumps, no
	 * patching is required
	 */
	if (old_insn == new_insn)
		return 0;

	mutex_lock(&text_mutex);
	if (aarch64_insn_read(ip, &replaced)) {
		ret = -EFAULT;
		goto out;
	}

	if (replaced != old_insn) {
		ret = -EFAULT;
		goto out;
	}

	/* We call aarch64_insn_patch_text_nosync() to replace instruction
	 * atomically, so no other CPUs will fetch a half-new and half-old
	 * instruction. But there is chance that another CPU executes the
	 * old instruction after the patching operation finishes (e.g.,
	 * pipeline not flushed, or icache not synchronized yet).
	 *
	 * 1. when a new trampoline is attached, it is not a problem for
	 *    different CPUs to jump to different trampolines temporarily.
	 *
	 * 2. when an old trampoline is freed, we should wait for all other
	 *    CPUs to exit the trampoline and make sure the trampoline is no
	 *    longer reachable, since bpf_tramp_image_put() function already
	 *    uses percpu_ref and task-based rcu to do the sync, no need to call
	 *    the sync version here, see bpf_tramp_image_put() for details.
	 *
	 * 3. when a detached prog is patched out of a trampoline, a CPU that
	 *    still executes the old nop calls the prog before it went through
	 *    a quiescent state, and the prog is freed after grace periods.
	 */
	ret = aarch64_insn_patch_text_nosync(ip, new_insn);
out:
	mutex_unlock(&text_mutex);

	return ret;
}

bool bpf_jit_supports_ptr_xchg(void)
{
	return true;
}

/* The JIT emits its own code to filter user addresses */
u64 bpf_arch_uaddress_limit(void)
{
	return 0;
}

bool bpf_jit_supports_arena(void)
{
	return true;
}

bool bpf_jit_supports_insn(struct bpf_insn *insn, bool in_arena)
{
	if (!in_arena)
		return true;
	switch (insn->code) {
	case BPF_STX | BPF_ATOMIC | BPF_W:
	case BPF_STX | BPF_ATOMIC | BPF_DW:
		if (!bpf_atomic_is_load_store(insn) &&
		    !cpus_have_cap(ARM64_HAS_LSE_ATOMICS))
			return false;
	}
	return true;
}

bool bpf_jit_supports_percpu_insn(void)
{
	return true;
}

bool bpf_jit_bypass_spec_v4(void)
{
	/* In case of arm64, we rely on the firmware mitigation of Speculative
	 * Store Bypass as controlled via the ssbd kernel parameter. Whenever
	 * the mitigation is enabled, it works for all of the kernel code with
	 * no need to provide any additional instructions. Therefore, skip
	 * inserting nospec insns against Spectre v4.
	 */
	return true;
}

bool bpf_jit_supports_timed_may_goto(void)
{
	return true;
}

bool bpf_jit_supports_may_goto_insn(void)
{
	return true;
}

bool bpf_jit_inlines_helper_call(s32 imm)
{
	switch (imm) {
	case BPF_FUNC_get_smp_processor_id:
	case BPF_FUNC_get_current_task:
	case BPF_FUNC_get_current_task_btf:
		return true;
	default:
		return false;
	}
}

void bpf_jit_free(struct bpf_prog *prog)
{
	if (prog->jited) {
		struct arm64_jit_data *jit_data = prog->aux->jit_data;
		struct bpf_binary_header *hdr;
		void __percpu *priv_stack_ptr;
		int priv_stack_alloc_sz;

		/*
		 * If we fail the final pass of JIT (from jit_subprogs),
		 * the program may not be finalized yet. Call finalize here
		 * before freeing it.
		 */
		if (jit_data) {
			bpf_jit_binary_pack_finalize(jit_data->ro_header, jit_data->header);
			kvfree(jit_data->ctx.offset);
			kvfree(jit_data->ctx.tb);
			kvfree(jit_data->ctx.landing_ex);
			kfree(jit_data);
		}
		prog->bpf_func = (void *)prog->bpf_func - cfi_get_offset();
		hdr = bpf_jit_binary_pack_hdr(prog);
		bpf_jit_binary_pack_free(hdr, NULL);
		priv_stack_ptr = prog->aux->priv_stack_ptr;
		if (priv_stack_ptr) {
			priv_stack_alloc_sz = round_up(prog->aux->stack_depth, 16) +
					      2 * PRIV_STACK_GUARD_SZ;
			priv_stack_check_guard(priv_stack_ptr, priv_stack_alloc_sz, prog);
			free_percpu(prog->aux->priv_stack_ptr);
		}
		WARN_ON_ONCE(!bpf_prog_kallsyms_verify_off(prog));
	}

	bpf_prog_unlock_free(prog);
}
