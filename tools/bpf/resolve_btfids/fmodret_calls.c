// SPDX-License-Identifier: GPL-2.0-only
/*
 * Prune the errnos which are unsafe to inject at some call site. That a function has an
 * error path does not say that each caller expects it to fail:
 *
 *	unregister(obj);	The result is ignored: prune all errors.
 *	kfree(obj);
 *
 *	WARN_ON(restore());	It must not fail: prune all errors.
 *
 *	err = lookup();		The error is a status, and after a skip it can be
 *	if (err == -ENOENT)	false: prune this error. See status_errnos[].
 *		err = create();
 *	return err;
 *
 * What holds for a function holds for each callee whose error it returns, unless the
 * callee is in a table.
 *
 * This is a heuristic. It prunes a call which is a best effort as well. It does not
 * see a caller in another image, or one which tests the result and then goes on.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include <linux/hashtable.h>
#include <linux/kernel.h>

#include "fmodret_scan.h"

#define ALL_ERRNOS	0

struct call_site {
	struct func *callee;
	u64 proto_hash, fptr_mask;	/* of an indirect call, see struct func */
	struct text_retval_use retval;
};

/* The call site which causes the pruning */
struct prune_ctx {
	const struct func *caller;
	const struct call_site *call;
	const char *reason;
	int error;	/* positive, or ALL_ERRNOS */
	bool verbose;
};

/*
 * A caller that tests for one of these errnos often continues. The numbers come from
 * asm-generic, because the errno.h of the build host can differ.
 */
static const int status_errnos[] = {
	2,	/* ENOENT */
	16,	/* EBUSY */
	28,	/* ENOSPC */
	74,	/* EBADMSG */
	116,	/* ESTALE */
	117,	/* EUCLEAN */
};

/* Possible targets of indirect calls, keyed by proto_hash */
static DEFINE_HASHTABLE(callbacks, 12);

/* A hash of type ID without typedefs and top-level qualifiers: u8 * is the same as uint8_t * */
static u64 hash_type(const struct btf *btf, u32 id)
{
	const struct btf_type *t = btf__type_by_id(btf, id);
	u64 kinds = 0;

	while (btf_is_ptr(t) || btf_is_mod(t) || btf_is_typedef(t)) {
		if (btf_is_ptr(t) || (kinds && btf_is_mod(t)))
			kinds = kinds * NR_BTF_KINDS + btf_kind(t);
		id = t->type;
		t = btf__type_by_id(btf, id);
	}
	return kinds << 32 | id;
}

/* A hash of the types in PROTO. Its id would depend on the names of the parameters too */
static u64 hash_proto(const struct btf *btf, const struct btf_type *proto)
{
	u64 hash = hash_type(btf, proto->type);
	unsigned int i;

	for (i = 0; i < btf_vlen(proto); i++)
		hash = hash * GOLDEN_RATIO_64 + hash_type(btf, btf_params(proto)[i].type);
	return hash;
}

/* Return type ID without modifiers and typedefs, or NULL if it is void */
static const struct btf_type *resolve_type(const struct btf *btf, u32 id)
{
	int type = btf__resolve_type(btf, id);

	return type < 0 ? NULL : btf__type_by_id(btf, type);
}

/*
 * Return the type which the pointer at OFF in a T points to, or NULL. Set INNER_OFF to
 * its offset in the innermost named struct, if there is one.
 */
static const struct btf_type *pointee_type(const struct btf *btf, const struct btf_type *t, u32 off,
					   u32 *inner_off)
{
	unsigned int i;

	if (t && btf_is_struct(t) && t->name_off)
		*inner_off = off;
	for (i = 0; t && btf_is_composite(t) && i < btf_vlen(t); i++) {
		u32 type = btf_members(t)[i].type;
		u32 rel_off = off - btf_member_bit_offset(t, i) / 8;

		if (rel_off < btf__resolve_size(btf, type))
			return pointee_type(btf, resolve_type(btf, type), rel_off, inner_off);
	}
	return t && btf_is_ptr(t) ? resolve_type(btf, t->type) : NULL;
}

/* Return an instruction before I from which the code goes to I */
static u32 prev_insn(const struct text_flow *flow, u32 i)
{
	u32 n;

	/* An unknown instruction may not fall through: the ud2 of BUG(), the int3 behind a ret */
	for (n = i; n--; )
		if (flow->insns[n].target == i ||
		    (text_flow_fallthrough(flow, n) == i && flow->insns[n].defs != TEXT_ALL_REGS))
			return n;
	/* Take it for the body of a loop, behind the jump to its test */
	return i - 1;
}

/*
 * Return the type which the register with the mask REG points into before instruction
 * I of F, and add to OFF how far. If REG is 0 it is about the pointer which I loads.
 * Follow one path back to a parameter, as in dev->ops->stop, and set FPTR_MASK to that
 * of the last load. Behind a global, a spill or container_of() the result is NULL.
 */
static const struct btf_type *backtrack_reg_type(const struct scan *s, const struct func *f,
						 u32 i, u32 reg, u32 *off, u64 *fptr_mask)
{
	const struct text_insn *insn = &s->flow.insns[i];
	u32 inner_off;

	while (reg && i && insn->addr != f->addr) {
		i = prev_insn(&s->flow, i);
		insn = &s->flow.insns[i];
		if (!(text_flow_defs(&s->flow, insn) & reg))
			continue;
		reg = insn->kind == TEXT_MOV ? BIT(insn->src) : insn->load ? 0 : insn->base;
		if (reg)
			*off += insn->off;
	}
	if (!reg && insn->base) {
		u32 load_off = insn->off;
		const struct btf_type *t;

		t = backtrack_reg_type(s, f, i, insn->base, &load_off, fptr_mask);
		inner_off = load_off;
		t = pointee_type(s->btf, t, load_off, &inner_off);
		/* An embedded struct is a part of a table, or a copy of one */
		*fptr_mask = FPTR_BIT(load_off) | FPTR_BIT(inner_off);
		return t;
	}
	if (insn->addr != f->addr || !(reg & f->pointers))
		return NULL;
	for (i = 0; i < btf_vlen(f->proto) && i < s->flow.arch->nr_args; i++) {
		u32 type = btf_params(f->proto)[i].type;

		/* From here on parameter N is not in register N */
		if (btf__resolve_size(s->btf, type) > 8)
			break;
		if (reg == BIT(s->flow.arch->args[i]))
			return pointee_type(s->btf, resolve_type(s->btf, type), 0, &inner_off);
	}
	return NULL;
}

/* Fill in where instruction I of F goes. Return false unless it calls something with a result */
static bool find_callee(const struct scan *s, const struct func *f, u32 i, struct call_site *call)
{
	const struct text_insn *insn = &s->flow.insns[i];
	u32 reg = insn->load ? 0 : insn->uses & ~s->flow.arch->stack_pointer, off = 0;
	const struct btf_type *proto;

	if (insn->kind < TEXT_BRANCH || insn->kind == TEXT_RETURN || insn->target != TEXT_NO_INSN)
		return false;
	if (!insn->imm) {
		proto = backtrack_reg_type(s, f, i, reg, &off, &call->fptr_mask);
		if (!proto || !btf_is_func_proto(proto) || !proto->type)
			return false;
		call->proto_hash = hash_proto(s->btf, proto);
		return true;
	}
	call->callee = scan_func_at(s, insn->imm);
	return call->callee && !returns_void(call->callee);
}

int collect_call_sites(const struct scan *s, struct func *f)
{
	u32 i;

	for (i = 0; i < s->flow.nr_insns; i++) {
		struct call_site call = {}, *calls;

		if (!find_callee(s, f, i, &call))
			continue;
		if (text_flow_track_retval(&s->flow, i, &call.retval))
			return -ENOMEM;
		if (returns_void(f))
			call.retval.returned = false;
		calls = realloc(f->calls, (f->nr_calls + 1) * sizeof(*calls));
		if (!calls)
			return -ENOMEM;
		f->calls = calls;
		f->calls[f->nr_calls++] = call;
	}
	return 0;
}

static void remove_errnos(const struct prune_ctx *ctx, struct func *f)
{
	u32 i;

	for (i = f->nr_values; i--; ) {
		if (ctx->error != ALL_ERRNOS && (s32)f->values[i] != -ctx->error)
			continue;
		if (ctx->verbose)
			fprintf(stderr, "fmodret-prune: %s %d %s %s %s\n", f->sym->name,
				(s32)f->values[i], ctx->caller->sym->name, ctx->reason,
				ctx->call->callee ? ctx->call->callee->sym->name : "(indirect)");
		f->values[i] = f->values[--f->nr_values];
	}
}

static void prune_call_targets(const struct prune_ctx *ctx, const struct call_site *call);

/* Prune the errors of F, which CALL goes to, and those which F returns for its callees */
static void prune_callee(const struct prune_ctx *ctx, const struct call_site *call, struct func *f)
{
	u32 i;

	/*
	 * The entry points are in tables: syscalls, and the handlers of ioctls, socket
	 * options and netlink. Do not give one up for a distant user in the kernel,
	 * or an error of one because a caller compares with it.
	 */
	if (f->fptr_mask && (call != ctx->call || ctx->error != ALL_ERRNOS))
		return;
	if (test_bit(ALL_ERRNOS, f->pruned) || __test_and_set_bit(ctx->error, f->pruned))
		return;
	remove_errnos(ctx, f);
	for (i = 0; i < f->nr_calls; i++)
		if (f->calls[i].retval.returned)
			prune_call_targets(ctx, &f->calls[i]);
}

/*
 * The targets of an indirect call are the callbacks with its prototype and table offset.
 * The prototype alone may match if the callback is in no table, or if the tables have that
 * prototype at one offset only. Such a match is inexact and is not pruned recursively.
 * An errno compare is ignored for indirect calls.
 */
static void prune_call_targets(const struct prune_ctx *ctx, const struct call_site *call)
{
	u64 mask = 0;
	struct func *f;

	if (call->callee)
		prune_callee(ctx, call, call->callee);
	if (call->callee || ctx->error != ALL_ERRNOS)
		return;
	hash_for_each_possible(callbacks, f, node, call->proto_hash)
		if (f->proto_hash == call->proto_hash)
			mask |= f->fptr_mask;
	hash_for_each_possible(callbacks, f, node, call->proto_hash) {
		if (f->proto_hash != call->proto_hash)
			continue;
		if (f->fptr_mask & call->fptr_mask)
			prune_callee(ctx, call, f);
		else if (!f->fptr_mask || (call == ctx->call && !(mask & (mask - 1))))
			remove_errnos(ctx, f);
	}
}

/* A callback is in a table. Or it has no direct caller, and parameters to know it by */
static void find_callbacks(const struct scan *s)
{
	struct func *f;
	u32 i;

	for_each_func(s, f)
		for (i = 0; i < f->nr_calls; i++)
			if (f->calls[i].callee)
				f->calls[i].callee->has_direct_caller = true;
	for_each_func(s, f) {
		if (!f->proto || (!f->fptr_mask && (f->has_direct_caller || !btf_vlen(f->proto))))
			continue;
		f->proto_hash = hash_proto(s->btf, f->proto);
		hash_add(callbacks, &f->node, f->proto_hash);
	}
}

/* Prune the errors of the functions in fmodret_deny.list, and those which they pass on */
static void apply_deny_list(const struct scan *s, bool verbose)
{
	static const char *const names[] = {
#include <fmodret_deny.h>
	};
	struct call_site self_call = {};
	struct prune_ctx ctx = { .call = &self_call, .reason = "deny_list", .verbose = verbose };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		const struct image_func *sym = image_func(s->img, names[i]);

		if (!sym)
			continue;
		self_call.callee = scan_func_at(s, sym->addr);
		ctx.caller = self_call.callee;
		prune_call_targets(&ctx, &self_call);
	}
}

static void check_call_site(const struct func *caller, const struct call_site *call, bool verbose)
{
	struct prune_ctx ctx = { .caller = caller, .call = call, .verbose = verbose };
	unsigned int i;

	if (!call->retval.used && !call->retval.returned)
		ctx.reason = "ignored";
	else if (call->retval.trap_or_retry)
		ctx.reason = "trap_or_retry";
	if (ctx.reason)
		prune_call_targets(&ctx, call);
	ctx.reason = "errno_compared";
	for (i = 0; i < ARRAY_SIZE(status_errnos); i++) {
		ctx.error = status_errnos[i];
		if (test_bit(ctx.error, call->retval.cmp_errnos))
			prune_call_targets(&ctx, call);
	}
}

void prune_errnos(const struct scan *s, bool verbose)
{
	const struct func *f;
	u32 i;

	find_callbacks(s);
	for_each_func(s, f)
		for (i = 0; i < f->nr_calls; i++)
			check_call_site(f, &f->calls[i], verbose);
	apply_deny_list(s, verbose);
}
