// SPDX-License-Identifier: GPL-2.0-only
/* Track the return value of a failed call through the caller, see text_flow.h */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <linux/err.h>

#include "text_flow.h"

#define FLAGS_UNKNOWN	0xff
/* Pseudo register: the memory location where the error was last stored */
#define MEM_SLOT	BIT_ULL(TEXT_MAX_REGS)
/* Pseudo register, never clobbered: track a return value of 0 to the end of each path */
#define RETVAL_ZERO	(MEM_SLOT << 1)

struct path_state {
	u64 retval_regs;	/* the registers which hold the return value */
	u8 flags;		/* possible results of the last compare */
	bool err_branch;	/* the error determined the last conditional branch */
	const struct text_insn *last_store;	/* to MEM_SLOT */
};

struct walk_ctx {
	const struct text_flow *flow;
	struct text_retval_use *use;
	struct path_state *visited;	/* the union of the paths to each instruction */
	u32 arg_regs;
	u32 call_idx;
	u32 trap_idx;		/* first trap reached with the error live, or 0 */
};

/* Merge S into VISITED. Return true if that changed it and S still depends on the error */
static bool merge_state(struct path_state *visited, const struct path_state *s)
{
	bool changed = s->retval_regs & ~visited->retval_regs || s->flags & ~visited->flags ||
		       s->err_branch > visited->err_branch;

	visited->retval_regs |= s->retval_regs;
	visited->flags |= s->flags;
	visited->err_branch |= s->err_branch;
	return changed && (s->retval_regs || s->flags != FLAGS_UNKNOWN || s->err_branch);
}

/* Return the possible results of comparing the register with the mask REG to IMM */
static u8 eval_cmp(struct walk_ctx *w, const struct path_state *s, u32 reg, s32 imm)
{
	if (!(s->retval_regs & reg))
		return FLAGS_UNKNOWN;
	if (s->retval_regs & RETVAL_ZERO)
		return imm > 0 ? TEXT_LT_BELOW : imm ? TEXT_GT_BELOW : TEXT_EQ;
	if (imm >= 0 || imm <= -MAX_ERRNO) {
		w->use->used = true;
		return imm >= 0 ? TEXT_LT_ABOVE : TEXT_GT_ABOVE;
	}
	if (-imm < TEXT_NR_ERRNOS)
		__set_bit(-imm, w->use->cmp_errnos);
	/* IMM is another error */
	return TEXT_LT_BELOW | TEXT_GT_ABOVE;
}

/* Apply INSN to S. MAY_BE_TRUE and MAY_BE_FALSE refer to its condition */
static void simulate_insn(struct walk_ctx *w, struct path_state *s, const struct text_insn *insn,
			  bool may_be_true, bool may_be_false)
{
	u32 uses = insn->uses == TEXT_ALL_REGS || insn->nop ? 0 : insn->uses;
	u64 src_regs = 0, dst_regs = insn->preserve_all ? 0 : text_flow_defs(w->flow, insn);

	if (insn->sets_flags)
		s->flags = FLAGS_UNKNOWN;
	switch (insn->kind) {
	case TEXT_MOV:
	case TEXT_SEXT32:
	case TEXT_SELECT:
	case TEXT_SELECT_IMM:
		src_regs = (may_be_true ? BIT(insn->src) : 0) |
			   (may_be_false ? uses & ~BIT(insn->src) : 0);
		uses = 0;
		break;
	case TEXT_AND_REG:
		/* clang turns "err < 0 ? err : 0" into "err & (err >> 31)" */
		src_regs = uses;
		break;
	case TEXT_CMP_IMM:
		s->flags = eval_cmp(w, s, BIT(insn->src), insn->imm);
		return;
	case TEXT_BRANCH:
	case TEXT_COND_BRANCH:
	case TEXT_CALL:
		if (insn->target == TEXT_NO_INSN && !insn->no_args)
			uses |= w->arg_regs;
		break;
	case TEXT_RETURN:
		if (s->retval_regs & BIT(w->flow->arch->retval))
			w->use->returned = true;
		return;
	}
	if (s->retval_regs & uses)
		w->use->used = true;
	if (insn->store && insn->base && s->retval_regs & uses & ~insn->base)
		s->last_store = insn;
	if (s->last_store && insn->base == s->last_store->base &&
	    insn->off == s->last_store->off) {
		src_regs = insn->load ? MEM_SLOT : uses & ~insn->base;
		dst_regs = insn->store ? MEM_SLOT : dst_regs;
	}
	s->retval_regs = s->retval_regs & src_regs ? s->retval_regs | dst_regs :
						     s->retval_regs & ~dst_regs;
}

/* The trap of a CFI check comes right before the indirect call */
static bool is_cfi_trap(const struct text_flow *flow, u32 i)
{
	const struct text_insn *next = &flow->insns[i + 1];

	return i + 1 < flow->nr_insns && !next->imm &&
	       (next->kind == TEXT_CALL || next->kind == TEXT_BRANCH);
}

static void walk_path(struct walk_ctx *w, u32 i, struct path_state s)
{
	for (; i != TEXT_NO_INSN && merge_state(&w->visited[i], &s);
	     i = text_flow_fallthrough(w->flow, i)) {
		const struct text_insn *insn = &w->flow->insns[i];
		bool cond_branch = insn->kind == TEXT_COND_BRANCH;
		u8 flags = cond_branch && insn->uses ? eval_cmp(w, &s, insn->uses, 0) : s.flags;
		bool may_be_true = !insn->cond || flags & insn->cond;
		bool may_be_false = flags & ~insn->cond;

		/* "err == -N" does not tell the error from a success, "err < -N" may */
		if (insn->cond && flags != FLAGS_UNKNOWN && may_be_true && may_be_false)
			w->use->used = true;
		if (s.err_branch && (insn->trap || i == w->call_idx))
			w->use->trap_or_retry = true;
		if (s.retval_regs && insn->trap && !w->trap_idx && !is_cfi_trap(w->flow, i))
			w->trap_idx = i;
		if (cond_branch)
			s.err_branch = may_be_true != may_be_false;
		simulate_insn(w, &s, insn, may_be_true, may_be_false);
		if (may_be_true)
			walk_path(w, insn->target, s);
		if (cond_branch && !may_be_false)
			return;
	}
}

int text_flow_track_retval(const struct text_flow *flow, u32 call_idx, struct text_retval_use *use)
{
	struct path_state s = { .retval_regs = BIT(flow->arch->retval), .flags = FLAGS_UNKNOWN };
	struct walk_ctx w = { .flow = flow, .use = use, .call_idx = call_idx };
	unsigned int i;

	*use = (struct text_retval_use){ .returned = flow->insns[call_idx].kind != TEXT_CALL };
	if (use->returned)
		return 0;
	w.visited = calloc(flow->nr_insns, sizeof(*w.visited));
	if (!w.visited)
		return -ENOMEM;
	for (i = 0; i < flow->arch->nr_args; i++)
		w.arg_regs |= BIT(flow->arch->args[i]);
	walk_path(&w, text_flow_fallthrough(flow, call_idx), s);
	if (w.trap_idx) {
		struct text_retval_use unused = {};

		w.use = &unused;
		s.retval_regs |= RETVAL_ZERO;
		memset(w.visited, 0, flow->nr_insns * sizeof(*w.visited));
		walk_path(&w, text_flow_fallthrough(flow, call_idx), s);
		use->trap_on_error = !w.visited[w.trap_idx].retval_regs;
	}
	free(w.visited);
	return 0;
}
