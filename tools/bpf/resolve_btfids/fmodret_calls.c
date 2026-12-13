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
 * What holds for a function holds for each callee whose error it returns, unless the
 * callee is in a table.
 *
 * This is a heuristic. It prunes a call which is a best effort as well. It does not
 * see a caller in another image, or one which tests the result and then goes on.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "fmodret_scan.h"

struct call_site {
	struct func *callee;
	struct text_retval_use retval;
};

/* The call site which causes the pruning */
struct prune_ctx {
	const struct func *caller;
	const struct call_site *call;
	const char *reason;
	bool verbose;
};

/* Fill in where instruction I of F goes. Return false unless it calls something with a result */
static bool find_callee(const struct scan *s, const struct func *f, u32 i, struct call_site *call)
{
	const struct text_insn *insn = &s->flow.insns[i];

	if (insn->kind < TEXT_BRANCH || insn->kind == TEXT_RETURN || insn->target != TEXT_NO_INSN)
		return false;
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
		if (ctx->verbose)
			fprintf(stderr, "fmodret-prune: %s %d %s %s %s\n", f->sym->name,
				(s32)f->values[i], ctx->caller->sym->name, ctx->reason,
				ctx->call->callee->sym->name);
		f->values[i] = f->values[--f->nr_values];
	}
}

/* Prune the errors of F, which CALL goes to, and those which F returns for its callees */
static void prune_callee(const struct prune_ctx *ctx, const struct call_site *call, struct func *f)
{
	u32 i;

	/*
	 * The entry points are in tables: syscalls, and the handlers of ioctls, socket
	 * options and netlink. Do not give one up for a distant user in the kernel.
	 */
	if (f->fptr_mask && call != ctx->call)
		return;
	if (f->pruned)
		return;
	f->pruned = true;
	remove_errnos(ctx, f);
	for (i = 0; i < f->nr_calls; i++)
		if (f->calls[i].retval.returned)
			prune_callee(ctx, &f->calls[i], f->calls[i].callee);
}

static void check_call_site(const struct func *caller, const struct call_site *call, bool verbose)
{
	struct prune_ctx ctx = { .caller = caller, .call = call, .verbose = verbose };

	if (!call->retval.used && !call->retval.returned)
		ctx.reason = "ignored";
	else if (call->retval.trap_or_retry)
		ctx.reason = "trap_or_retry";
	if (ctx.reason)
		prune_callee(&ctx, call, call->callee);
}

void prune_errnos(const struct scan *s, bool verbose)
{
	const struct func *f;
	u32 i;

	for_each_func(s, f)
		for (i = 0; i < f->nr_calls; i++)
			check_call_site(f, &f->calls[i], verbose);
}
