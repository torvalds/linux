/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __TEXT_FLOW_H
#define __TEXT_FLOW_H

#include <linux/bitmap.h>

#include "text_insn.h"

/*
 * Which values does a function return? A backward may data flow analysis of
 * the machine code of one function.
 *
 * The fact at a point of the code is the set of registers whose value at that
 * point may become the return value: the return value register at a return,
 * and before "dst = src" the register src if dst is in the set behind it. The
 * join is the union. Branches are not evaluated, calls write what the ABI lets
 * them write, memory is not tracked.
 *
 * Only one condition counts: a register which is compared with -MAX_ERRNO, as
 * by IS_ERR(), leaves the set. The function returns no error which it tests.
 *
 * A copy may convert the value, and only the last conversion counts. So there
 * are three sets.
 */
struct text_facts {
	u32 same;	/* returned as it is */
	u32 zext;	/* the low 32 bits are returned, zero extended */
	u32 sext;	/* the low 32 bits are returned, sign extended */
};

/*
 * What has the function done to the objects of its caller when it returns a
 * value? An effect is a call or a store which changes an object through a
 * pointer that is based on a pointer argument, see text_insn.pointers. The
 * sets above stop at an effect: they are about the paths without one. A forward
 * may data flow analysis finds the effects, and the paths from the entry.
 */
enum text_path {
	TEXT_NO_PATH,		/* None shows in the code, see text_flow.insns */
	TEXT_EFFECT_PATH,	/* Each path has an effect */
	TEXT_CLEAN_PATH,
};

/* The facts before an instruction. The join is the union, and the better path */
struct text_reach {
	/*
	 * The registers which may hold a pointer that is based on a pointer argument:
	 * it is computed from the argument without a load, so it points into the
	 * same object. Memory is not tracked: a pointer which is spilled is lost.
	 */
	u32 based;
	u32 path;	/* from the entry to here */
};

struct text_flow {
	const struct text_arch *arch;
	u64 entry;	/* The address of the first instruction which runs ... */
	u32 args;	/* ... and the registers which hold pointer arguments there */
	/*
	 * All instructions of the function in the order of their addresses,
	 * whether they can be reached or not: the way to a block may be a jump
	 * which is patched in at run time, or an exception.
	 */
	struct text_insn *insns;
	u32 nr_insns;
	/* The result: the facts before each instruction */
	struct text_facts *facts;
	struct text_reach *reach;
};

/* More than asm-generic/errno.h has */
#define TEXT_NR_ERRNOS	192

/*
 * How a function uses the return value of a failed call. The value is an errno which
 * the code does not compare with, and is tracked through copies along direct branches.
 * A field is set if it holds on some path.
 */
struct text_retval_use {
	bool used;		/* tested, used as an operand, stored or passed to a call */
	bool returned;
	bool trap_or_retry;	/* its test leads straight to a trap, or back to the call */
	bool trap_on_error;	/* the first trap with the error live is not reachable with 0 */
	DECLARE_BITMAP(cmp_errnos, TEXT_NR_ERRNOS);	/* bit N: compared with -N */
};

/* Set the targets of the branches. That comes first */
void text_flow_resolve_branches(struct text_flow *flow);
/* Return the instruction which can run after I without a branch, or TEXT_NO_INSN */
u32 text_flow_fallthrough(const struct text_flow *flow, u32 i);
/* Return the registers which INSN, or its callee, is known to write */
u32 text_flow_defs(const struct text_flow *flow, const struct text_insn *insn);
/* Fill in USE for the call or tail call at CALL_IDX. Return 0 or -ENOMEM */
int text_flow_track_retval(const struct text_flow *flow, u32 call_idx, struct text_retval_use *use);
/*
 * Fold constants: "dst = imm or imm2" and a later "dst = src op imm" in the same
 * straight line of code give "dst = imm' or imm2'". Compilers select one of two
 * constants without a branch in this way.
 */
void text_flow_fold(struct text_flow *flow);
/* Compute the facts */
void text_flow_solve(struct text_flow *flow);
/* Return the facts behind instruction I, which is not a branch */
struct text_facts text_flow_out(const struct text_flow *flow, u32 i);

#endif
