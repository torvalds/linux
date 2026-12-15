/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __TEXT_INSN_H
#define __TEXT_INSN_H

#include <linux/types.h>

/*
 * What one machine instruction does to the integer registers and to the
 * control flow, in terms which do not depend on the arch. It is what a data
 * flow analysis of copies needs, see text_flow.h.
 *
 * A decoder looks at one instruction and keeps no state. It has to get right
 * the length, the kind and the registers which are written. An instruction
 * which it does not know is TEXT_OTHER and writes TEXT_ALL_REGS. It may leave
 * out a value which dst can get, and never names one which dst cannot get:
 * "dst = src or a value which is computed" is a TEXT_SELECT of src and src.
 */
enum text_insn_kind {
	TEXT_OTHER,
	TEXT_MOV_IMM,		/* dst = imm or imm2 */
	TEXT_ALU_IMM,		/* dst = src op imm */
	TEXT_AND_REG,		/* dst &= src */
	TEXT_MOV,		/* dst = src */
	TEXT_SEXT32,		/* dst = (s32)src */
	TEXT_SELECT,		/* dst = src or src2 */
	TEXT_SELECT_IMM,	/* dst = src or imm */
	TEXT_CMP_IMM,		/* the flags = src compared with imm, dst is not written */
	TEXT_BRANCH,		/* to imm, 0 if it is computed */
	TEXT_COND_BRANCH,	/* to imm or to the next instruction */
	TEXT_CALL,		/* of imm, 0 if it is computed */
	TEXT_RETURN,
};

enum text_alu_op {
	TEXT_AND,
	TEXT_XOR,
	TEXT_SUB,
};

/* The result of a compare. LT and GT are the signed order, BELOW and ABOVE the unsigned one */
enum text_cmp_result {
	TEXT_EQ		= 1 << 0,
	TEXT_LT_BELOW	= 1 << 1,
	TEXT_LT_ABOVE	= 1 << 2,
	TEXT_GT_BELOW	= 1 << 3,
	TEXT_GT_ABOVE	= 1 << 4,
	TEXT_LT		= TEXT_LT_BELOW | TEXT_LT_ABOVE,
	TEXT_BELOW	= TEXT_LT_BELOW | TEXT_GT_BELOW,
};

/* The arch numbers its registers */
#define TEXT_MAX_REGS	32
#define TEXT_ALL_REGS	(~0U)
#define TEXT_NO_INSN	(~0U)

struct text_insn {
	u8 kind;
	u8 len;
	u8 dst, src, src2;
	u8 op;		/* of TEXT_ALU_IMM */
	bool is32;	/* It works on the low 32 bits and zero extends the result */
	bool nop;	/* It does nothing */
	/* The registers which it writes, but for dst */
	u32 defs;
	/* The registers which it reads. TEXT_ALL_REGS if the decoder does not know it */
	u32 uses;
	bool load;	/* It reads memory */
	bool trap;	/* BUG() or WARN() */
	bool sets_flags;
	/*
	 * The compare results for which it branches, or selects src. 0 if that is not known.
	 * A branch which reads a register, like cbz, compares that one with 0.
	 */
	u8 cond;
	/* The address of a common load, store or add: the mask of a register, and an offset */
	u32 base;
	s32 off;
	bool store;	/* It writes there */
	u64 imm, imm2;
	/* For the user of the decoder */
	u64 addr;
	u32 target;	/* the index of the instruction at imm */
	/* The registers with pointers to objects which it, or its callee, changes */
	u32 pointers;
	bool no_args, noreturn, preserve_all;	/* Of a TEXT_CALL: what is known about the callee */
};

struct text_arch {
	u8 retval;		/* the register with the return value */
	u8 args[8], nr_args;	/* the registers with the arguments */
	/* How the parameters take them, as in struct bpf_jit_arg_abi */
	bool even_reg_align, backfill_after_stack;
	u32 caller_saved;	/* the registers which a call may write */
	u32 stack_pointer;	/* a mask, 0 if it is not one of the registers */
	/* A branch to this symbol is a return */
	const char *return_thunk;
	/* A call of symbol N, or a branch to it, goes to what register N holds */
	const char *indirect_thunks[TEXT_MAX_REGS];
	/* A call of this symbol is a WARN() */
	const char *warn_thunk;
	/*
	 * The build may leave a call of this symbol where ftrace patches a nop, at
	 * the entry of a function. It writes no register.
	 */
	const char *entry_hook;
	/*
	 * Describe the instruction at ADDR, whose bytes are at CODE. At most LEN
	 * bytes can be read. Return a negative value if it is not an instruction.
	 * Any thread can call it.
	 */
	int (*decode)(const void *code, unsigned int len, u64 addr, struct text_insn *insn);
};

#ifdef HAVE_LLVM_MC
/* Return the arch of the ELF machine MACHINE, or NULL, after a message, if it cannot be decoded */
const struct text_arch *text_arch_init(unsigned int machine);
#else
static inline const struct text_arch *text_arch_init(unsigned int machine)
{
	return NULL;
}
#endif

#endif
