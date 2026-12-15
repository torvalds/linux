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
 * callee is in a table. Only check_fs_commit() follows tables.
 *
 * This is a heuristic. It prunes a call which is a best effort as well. It does not
 * see a caller in another image, or one which tests the result and then goes on.
 * apply_heuristics() covers some of those.
 */

#include <errno.h>
#include <fnmatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
	bool skip_user_visible;
	bool follow_tables;	/* of the functions in tables, skip only the request handlers */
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

/* A request of user space comes in one of these */
static const char *const request_types[] = {
	"file", "kiocb", "io_kiocb", "fs_context", "drm_file", "uverbs_attr_bundle",
	"socket", "msghdr", "sockptr_t", "key_preparsed_payload",
	"nlmsghdr", "nlattr", "genl_info", "netlink_callback", "netlink_ext_ack", "nft_ctx",
	"ctl_table", "seq_file", "kernfs_open_file", "device_attribute", "kobj_attribute", NULL
};

/* Name tokens of teardown and completion functions, which are not retried on error */
static const char *const teardown_tokens[] = {
	"cleanup", "close", "dealloc", "deinit", "del", "delete", "dereg", "deregister", "destroy",
	"detach", "disconnect", "erase", "exit", "fini", "free", "release", "rem", "remove",
	"teardown", "unbind", "uninit", "unload", "unmap", "unreg", "unregister", "unwatch",
	"complete", "completion", "done", "end", "finish", NULL
};

/* A callback that runs on close() takes one of these. Its error does not go to user space */
static const char *const release_types[] = { "inode", "socket", "rdma_remove_reason", NULL };

/* An error in a transaction may abort the filesystem, one in writeback may lose data */
static const char *const fs_commit_types[] = {
	"btrfs_trans_handle", "handle_t", "xfs_trans", "xfs_trans_t",
	"writeback_control", "iomap_writepage_ctx", NULL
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
	if (f->fptr_mask && (call != ctx->call || ctx->error != ALL_ERRNOS) &&
	    (!ctx->follow_tables || f->request_handler))
		return;
	if (ctx->skip_user_visible && f->user_visible)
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
		if (f->proto_hash != call->proto_hash ||
		    (ctx->skip_user_visible && f->user_visible))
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

static bool str_in_list(const char *s, size_t len, const char *const *list)
{
	for (; *list; list++)
		if (!strncmp(*list, s, len) && !(*list)[len])
			return true;
	return false;
}

/* Is a token of LIST in the name of F, as "free" is in "__ida_free.part.0"? */
static bool name_has_token(const struct func *f, const char *const *list)
{
	const char *s = f->sym->name;

	do {
		size_t len = strcspn(s, "_.");

		if (str_in_list(s, len, list))
			return true;
		s += len;
	} while (*s++ == '_');
	return false;
}

/* Is a parameter of F one of TYPES, or a pointer to one? */
static bool has_param_type(const struct btf *btf, const struct func *f, const char *const *types)
{
	unsigned int i;

	for (i = 0; f->proto && i < btf_vlen(f->proto); i++) {
		const struct btf_type *t = btf__type_by_id(btf, btf_params(f->proto)[i].type);
		const char *name;

		while (btf_is_ptr(t) || btf_is_mod(t))
			t = btf__type_by_id(btf, t->type);
		name = btf__name_by_offset(btf, t->name_off);
		if (str_in_list(name, strlen(name), types))
			return true;
	}
	return false;
}

static bool returns_unsigned(const struct btf *btf, const struct func *f)
{
	const struct btf_type *t = f->proto ? resolve_type(btf, f->proto->type) : NULL;

	if (t && btf_is_any_enum(t))
		return !btf_kflag(t);
	return t && btf_is_int(t) && !(btf_int_encoding(t) & BTF_INT_SIGNED);
}

/* This holds for a user_visible function too: returning the error does not undo an abort */
static void check_fs_commit(const struct btf *btf, struct func *f, bool verbose)
{
	const struct call_site self_call = { .callee = f };
	const struct prune_ctx ctx = {
		.caller = f, .call = &self_call, .reason = "fs_commit", .follow_tables = true,
		.verbose = verbose
	};

	if (has_param_type(btf, f, fs_commit_types))
		prune_call_targets(&ctx, &self_call);
}

/* F runs a request of user space. Follow the direct calls whose error it returns */
static void mark_user_visible(struct func *f)
{
	u32 i;

	if (!f || f->user_visible)
		return;
	f->user_visible = true;
	for (i = 0; i < f->nr_calls; i++)
		if (f->calls[i].retval.returned)
			mark_user_visible(f->calls[i].callee);
}

/* Heuristics for the cases which check_call_site() cannot detect */
static void apply_heuristics(const struct btf *btf, struct func *f, bool verbose)
{
	const struct call_site self_call = { .callee = f };
	struct prune_ctx ctx = {
		.caller = f, .call = &self_call, .skip_user_visible = true, .verbose = verbose
	};
	bool teardown = name_has_token(f, teardown_tokens);
	u32 i;

	if (teardown &&
	    (!f->user_visible || (f->fptr_mask && has_param_type(btf, f, release_types))))
		ctx.reason = "teardown";
	else if (returns_unsigned(btf, f) && !f->user_visible)
		ctx.reason = "unsigned_return";
	if (ctx.reason) {
		/* prune_callee() skips a ->release(), which is user_visible */
		remove_errnos(&ctx, f);
		prune_call_targets(&ctx, &self_call);
	}

	for (i = 0; i < f->nr_calls; i++) {
		ctx.call = &f->calls[i];
		ctx.reason = NULL;
		if (!ctx.call->retval.returned && teardown)
			ctx.reason = "teardown";
		else if (!ctx.call->retval.returned && ctx.call->retval.trap_on_error)
			ctx.reason = "trap_on_error";
		if (ctx.reason)
			prune_call_targets(&ctx, ctx.call);
	}
}

void prune_errnos(const struct scan *s, bool verbose)
{
	struct func *f;
	u32 i;

	find_callbacks(s);
	for_each_func(s, f)
		f->request_handler = !fnmatch("__*_sys_*", f->sym->name, 0) ||
				     has_param_type(s->btf, f, request_types);
	/* Must be first: only it follows tables, and prune_callee() visits a function once */
	for_each_func(s, f)
		check_fs_commit(s->btf, f, verbose);
	for_each_func(s, f)
		for (i = 0; i < f->nr_calls; i++)
			check_call_site(f, &f->calls[i], verbose);
	apply_deny_list(s, verbose);
	for_each_func(s, f)
		if (f->request_handler)
			mark_user_visible(f);
	/* Must be last: it stops at user_visible, and prune_callee() visits a function once */
	for_each_func(s, f)
		if (f->nr_values || f->nr_calls)
			apply_heuristics(s->btf, f, verbose);
}
