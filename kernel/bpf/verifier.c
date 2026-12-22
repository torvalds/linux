// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2011-2014 PLUMgrid, http://plumgrid.com
 * Copyright (c) 2016 Facebook
 * Copyright (c) 2018 Covalent IO, Inc. http://covalent.io
 */
#include <uapi/linux/btf.h>
#include <linux/bpf-cgroup.h>
#include <linux/count_zeros.h>
#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/bpf.h>
#include <linux/bpf_unwind.h>
#include <linux/btf.h>
#include <linux/bpf_verifier.h>
#include <linux/filter.h>
#include <net/netlink.h>
#include <linux/file.h>
#include <linux/vmalloc.h>
#include <linux/stringify.h>
#include <linux/bsearch.h>
#include <linux/jhash.h>
#include <linux/sort.h>
#include <linux/perf_event.h>
#include <linux/ctype.h>
#include <linux/error-injection.h>
#include <linux/bpf_lsm.h>
#include <linux/security.h>
#include <linux/verification.h>
#include <linux/keyctl.h>
#include <linux/btf_ids.h>
#include <linux/poison.h>
#include <linux/random.h>
#include <linux/module.h>
#include <linux/cpumask.h>
#include <linux/cnum.h>
#include <linux/gcd.h>
#include <linux/unaligned.h>
#include <linux/bpf_mem_alloc.h>
#include <net/xdp.h>
#include <linux/trace_events.h>
#include <linux/kallsyms.h>

#include "diagnostics.h"
#include "disasm.h"

static const struct bpf_verifier_ops * const bpf_verifier_ops[] = {
#define BPF_PROG_TYPE(_id, _name, prog_ctx_type, kern_ctx_type) \
	[_id] = & _name ## _verifier_ops,
#define BPF_MAP_TYPE(_id, _ops)
#define BPF_LINK_TYPE(_id, _name)
#include <linux/bpf_types.h>
#undef BPF_PROG_TYPE
#undef BPF_MAP_TYPE
#undef BPF_LINK_TYPE
};

enum bpf_features {
	BPF_FEAT_RDONLY_CAST_TO_VOID = 0,
	BPF_FEAT_STREAMS	     = 1,
	__MAX_BPF_FEAT,
};

struct bpf_mem_alloc bpf_global_percpu_ma;
static bool bpf_global_percpu_ma_set;

/* bpf_check() is a static code analyzer that walks eBPF program
 * instruction by instruction and updates register/stack state.
 *
 * The first pass is depth-first-search over the control flow graph.
 * It rejects the following programs:
 * - if loop is present (detected via back-edge) and the program is unprivileged
 * - unreachable insns exist (shouldn't be a forest. program = one function)
 * - out of bounds or malformed jumps
 * The second pass goes from basic block to basic block, starting at the 1st
 * insn. States that meet at the start of a block are joined, so the length of
 * the analysis follows the size of the program and not the number of paths
 * through it. See flow.c.
 *
 * On entry to each instruction, each register has a type, and the instruction
 * changes the types of the registers depending on instruction semantics.
 * If instruction is BPF_MOV64_REG(BPF_REG_1, BPF_REG_5), then type of R5 is
 * copied to R1.
 *
 * All registers are 64-bit.
 * R0 - return register
 * R1-R5 argument passing registers
 * R6-R9 callee saved registers
 * R10 - frame pointer read-only
 *
 * At the start of BPF program the register R1 contains a pointer to bpf_context
 * and has type PTR_TO_CTX.
 *
 * Verifier tracks arithmetic operations on pointers in case:
 *    BPF_MOV64_REG(BPF_REG_1, BPF_REG_10),
 *    BPF_ALU64_IMM(BPF_ADD, BPF_REG_1, -20),
 * 1st insn copies R10 (which has FRAME_PTR) type into R1
 * and 2nd arithmetic instruction is pattern matched to recognize
 * that it wants to construct a pointer to some element within stack.
 * So after 2nd insn, the register R1 has type PTR_TO_STACK
 * (and -20 constant is saved for further stack bounds checking).
 * Meaning that this reg is a pointer to stack plus known immediate constant.
 *
 * Most of the time the registers have SCALAR_VALUE type, which
 * means the register has some value, but it's not a valid pointer.
 * (like pointer plus pointer becomes SCALAR_VALUE type)
 *
 * When verifier sees load or store instructions the type of base register
 * can be: PTR_TO_MAP_VALUE, PTR_TO_CTX, PTR_TO_STACK, PTR_TO_SOCKET. These are
 * four pointer types recognized by check_mem_access() function.
 *
 * PTR_TO_MAP_VALUE means that this register is pointing to 'map element value'
 * and the range of [ptr, ptr + map's value_size) is accessible.
 *
 * registers used to pass values to function calls are checked against
 * function argument constraints.
 *
 * ARG_PTR_TO_MAP_KEY is one of such argument constraints.
 * It means that the register type passed to this function must be
 * PTR_TO_STACK and it will be used inside the function as
 * 'pointer to map element key'
 *
 * For example the argument constraints for bpf_map_lookup_elem():
 *   .ret_type = RET_PTR_TO_MAP_VALUE_OR_NULL,
 *   .arg1_type = ARG_CONST_MAP_PTR,
 *   .arg2_type = ARG_PTR_TO_MAP_KEY,
 *
 * ret_type says that this function returns 'pointer to map elem value or null'
 * function expects 1st argument to be a const pointer to 'struct bpf_map' and
 * 2nd argument should be a pointer to stack, which will be used inside
 * the helper function as a pointer to map element key.
 *
 * On the kernel side the helper function looks like:
 * u64 bpf_map_lookup_elem(u64 r1, u64 r2, u64 r3, u64 r4, u64 r5)
 * {
 *    struct bpf_map *map = (struct bpf_map *) (unsigned long) r1;
 *    void *key = (void *) (unsigned long) r2;
 *    void *value;
 *
 *    here kernel can access 'key' and 'map' pointers safely, knowing that
 *    [key, key + map->key_size) bytes are valid and were initialized on
 *    the stack of eBPF program.
 * }
 *
 * Corresponding eBPF program may look like:
 *    BPF_MOV64_REG(BPF_REG_2, BPF_REG_10),  // after this insn R2 type is FRAME_PTR
 *    BPF_ALU64_IMM(BPF_ADD, BPF_REG_2, -4), // after this insn R2 type is PTR_TO_STACK
 *    BPF_LD_MAP_FD(BPF_REG_1, map_fd),      // after this insn R1 type is CONST_PTR_TO_MAP
 *    BPF_RAW_INSN(BPF_JMP | BPF_CALL, 0, 0, 0, BPF_FUNC_map_lookup_elem),
 * here verifier looks at prototype of map_lookup_elem() and sees:
 * .arg1_type == ARG_CONST_MAP_PTR and R1->type == CONST_PTR_TO_MAP, which is ok,
 * Now verifier knows that this map has key of R1->map_ptr->key_size bytes
 *
 * Then .arg2_type == ARG_PTR_TO_MAP_KEY and R2->type == PTR_TO_STACK, ok so far,
 * Now verifier checks that [R2, R2 + map's key_size) are within stack limits
 * and were initialized prior to this call.
 * If it's ok, then verifier allows this BPF_CALL insn and looks at
 * .ret_type which is RET_PTR_TO_MAP_VALUE_OR_NULL, so it sets
 * R0->type = PTR_TO_MAP_VALUE_OR_NULL which means bpf_map_lookup_elem() function
 * returns either pointer to map value or NULL.
 *
 * When type PTR_TO_MAP_VALUE_OR_NULL passes through 'if (reg != 0) goto +off'
 * insn, the register holding that pointer in the true branch changes state to
 * PTR_TO_MAP_VALUE and the same register changes state to CONST_IMM in the false
 * branch. See check_cond_jmp_op().
 *
 * After the call R0 is set to return type of the function and registers R1-R5
 * are set to NOT_INIT to indicate that they are no longer readable.
 *
 * The following reference types represent a potential reference to a kernel
 * resource which, after first being allocated, must be checked and freed by
 * the BPF program:
 * - PTR_TO_SOCKET_OR_NULL, PTR_TO_SOCKET
 *
 * When the verifier sees a helper call return a reference type, it allocates a
 * pointer id for the reference and stores it in the current function state.
 * Similar to the way that PTR_TO_MAP_VALUE_OR_NULL is converted into
 * PTR_TO_MAP_VALUE, PTR_TO_SOCKET_OR_NULL becomes PTR_TO_SOCKET when the type
 * passes through a NULL-check conditional. For the branch wherein the state is
 * changed to CONST_IMM, the verifier releases the reference.
 *
 * For each helper function that allocates a reference, such as
 * bpf_sk_lookup_tcp(), there is a corresponding release function, such as
 * bpf_sk_release(). When a reference type passes into the release function,
 * the verifier also releases the reference. If any unchecked or unreleased
 * reference remains at the end of the program, the verifier rejects it.
 */

/*
 * verifier_state + insn_idx are pushed to stack when branch is encountered.
 * It's emptied after every insn, see flow_drain().
 */
struct bpf_verifier_stack_elem {
	/* verifier state is 'st'
	 * before processing instruction 'insn_idx'
	 * and after processing instruction 'prev_insn_idx'
	 */
	struct bpf_verifier_state st;
	int insn_idx; /* -1: the state leaves its frame at 'prev_insn_idx', see unwind_frame() */
	int prev_insn_idx;
	enum bpf_site_kind site_kind; /* the kind of the site at 'prev_insn_idx' */
	bool again;	/* see bpf_flow_deliver() */
	struct bpf_verifier_stack_elem *next;
};

#define BPF_GLOBAL_PERCPU_MA_MAX_SIZE  512

#define BPF_PRIV_STACK_MIN_SIZE		64

static int acquire_reference(struct bpf_verifier_env *env, int insn_idx, int parent_id);
static int __release_reference_nomark(struct bpf_verifier_state *state, int id);
static int release_reference_nomark(struct bpf_verifier_env *env, int id);
static int release_reference(struct bpf_verifier_env *env, int id);
static int invalidate_reference(struct bpf_verifier_env *env, int id);
static u32 reg_lifetime_id(struct bpf_verifier_env *env,
			   const struct bpf_reg_state *reg);
static void invalidate_non_owning_refs(struct bpf_verifier_env *env);
static void invalidate_rcu_protected_refs(struct bpf_verifier_env *env);
static bool in_rbtree_lock_required_cb(struct bpf_verifier_env *env);
static bool is_tracing_prog_type(enum bpf_prog_type type);
static int ref_set_non_owning(struct bpf_verifier_env *env,
			      struct bpf_reg_state *reg);
static bool is_trusted_reg(struct bpf_verifier_env *env, const struct bpf_reg_state *reg);
static inline bool in_sleepable_context(struct bpf_verifier_env *env);
static bool in_rcu_callback(struct bpf_verifier_env *env);
static const char *non_sleepable_context_description(struct bpf_verifier_env *env);
static int check_arena_site(struct bpf_verifier_env *env, const struct bpf_reg_state *reg);
static int check_may_goto_site(struct bpf_verifier_env *env);
static void stuck_frame_calls(struct bpf_verifier_env *env, int subprog);

static void bpf_map_ptr_store(struct bpf_insn_aux_data *aux,
			      struct bpf_map *map,
			      bool unpriv, bool poison)
{
	unpriv |= bpf_map_ptr_unpriv(aux);
	aux->map_ptr_state.unpriv = unpriv;
	aux->map_ptr_state.poison = poison;
	aux->map_ptr_state.map_ptr = map;
}

static void bpf_map_key_store(struct bpf_insn_aux_data *aux, u64 state)
{
	bool poisoned = bpf_map_key_poisoned(aux);

	aux->map_key_state = state | BPF_MAP_KEY_SEEN |
			     (poisoned ? BPF_MAP_KEY_POISON : 0ULL);
}

static void update_ref_obj(struct ref_obj_desc *ref_obj, struct bpf_reg_state *reg)
{
	ref_obj->id = reg->id;
	ref_obj->parent_id = reg->parent_id;
	ref_obj->cnt++;
}

static int validate_ref_obj(struct bpf_verifier_env *env, struct ref_obj_desc *ref_obj)
{
	if (ref_obj->cnt > 1) {
		verifier_bug(env, "function expects only one referenced object but got %d\n",
			     ref_obj->cnt);
		return -EFAULT;
	}

	return 0;
}

struct bpf_kfunc_meta {
	struct btf *btf;
	const struct btf_type *proto;
	const char *name;
	const u32 *flags;
	s32 id;
};

struct btf *btf_vmlinux;

typedef struct argno {
	int argno;
} argno_t;

static argno_t argno_from_reg(u32 regno)
{
	return (argno_t){ .argno = regno };
}

static argno_t argno_from_arg(u32 arg)
{
	return (argno_t){ .argno = -arg };
}

static int reg_from_argno(argno_t a)
{
	if (a.argno >= 0)
		return a.argno;
	if (a.argno >= -MAX_BPF_FUNC_REG_ARGS)
		return -a.argno;
	return -1;
}

static int arg_from_argno(argno_t a)
{
	if (a.argno < 0)
		return -a.argno;
	return -1;
}

/* Normalize helper register numbers and kfunc argument numbers to ABI slots. */
static u32 arg_slot_from_argno(argno_t a)
{
	return abs(a.argno) - 1;
}

static const char *btf_type_name(const struct btf *btf, u32 id)
{
	return btf_name_by_offset(btf, btf_type_by_id(btf, id)->name_off);
}

static DEFINE_MUTEX(bpf_verifier_lock);
static DEFINE_MUTEX(btf_vmlinux_lock);
static DEFINE_MUTEX(bpf_percpu_ma_lock);

__printf(2, 3) static void verbose(void *private_data, const char *fmt, ...)
{
	struct bpf_verifier_env *env = private_data;
	va_list args;

	if (!bpf_verifier_log_needed(&env->log))
		return;

	va_start(args, fmt);
	bpf_verifier_vlog(&env->log, fmt, args);
	va_end(args);
}

static void verbose_invalid_scalar(struct bpf_verifier_env *env,
				   struct bpf_reg_state *reg,
				   struct bpf_retval_range range, const char *ctx,
				   const char *reg_name)
{
	bool unknown = true;

	verbose(env, "%s the register %s has", ctx, reg_name);
	if (reg_smin(reg) > S64_MIN) {
		verbose(env, " smin=%lld", reg_smin(reg));
		unknown = false;
	}
	if (reg_smax(reg) < S64_MAX) {
		verbose(env, " smax=%lld", reg_smax(reg));
		unknown = false;
	}
	if (unknown)
		verbose(env, " unknown scalar value");
	verbose(env, " should have been in [%d, %d]\n", range.minval, range.maxval);
}

static bool offset_is_far(const struct bpf_reg_state *reg)
{
	return reg_smin(reg) <= -BPF_MAX_VAR_OFF || reg_smax(reg) >= BPF_MAX_VAR_OFF;
}

static bool reg_not_null(struct bpf_verifier_env *env, const struct bpf_reg_state *reg)
{
	enum bpf_reg_type type;

	type = reg->type;
	if (type_may_be_null(type))
		return false;

	/*
	 * The types below guarantee a non-NULL base, an unbounded offset can
	 * still wrap base + offset to zero.
	 */
	if (offset_is_far(reg))
		return false;

	type = base_type(type);
	return type == PTR_TO_SOCKET ||
		type == PTR_TO_TCP_SOCK ||
		type == PTR_TO_XDP_SOCK ||
		type == PTR_TO_BUF ||
		type == PTR_TO_MAP_VALUE ||
		type == PTR_TO_MAP_KEY ||
		type == PTR_TO_SOCK_COMMON ||
		(type == PTR_TO_BTF_ID && is_trusted_reg(env, reg)) ||
		(type == PTR_TO_MEM && !(reg->type & PTR_UNTRUSTED)) ||
		type == CONST_PTR_TO_MAP;
}

static struct btf_record *reg_btf_record(const struct bpf_reg_state *reg)
{
	struct btf_record *rec = NULL;
	struct btf_struct_meta *meta;

	if (reg->type == PTR_TO_MAP_VALUE) {
		rec = reg->map_ptr->record;
	} else if (type_is_ptr_alloc_obj(reg->type)) {
		meta = btf_find_struct_meta(reg->btf, reg->btf_id);
		if (meta)
			rec = meta->record;
	}
	return rec;
}

bool bpf_subprog_is_global(const struct bpf_verifier_env *env, int subprog)
{
	struct bpf_func_info_aux *aux = env->prog->aux->func_info_aux;

	return aux && aux[subprog].linkage == BTF_FUNC_GLOBAL;
}

/* Not struct_group(): what a tracing prog reads from a union is not trusted */
#define aux_fields(aux, first)	((void *)(aux) + offsetof(struct bpf_prog_aux, first))
#define aux_fields_size(first, last) \
	(offsetofend(struct bpf_prog_aux, last) - offsetof(struct bpf_prog_aux, first))

#define attach_point(aux)	aux_fields(aux, attach_btf_id)
#define ATTACH_POINT_SIZE	aux_fields_size(attach_btf_id, recursion_detected)

static void swap_attach_point(struct bpf_verifier_env *env, struct bpf_main_prog *main)
{
	struct bpf_prog *a = env->prog, *b = main->prog;
	bool sleepable = a->sleepable;
	u8 tmp[ATTACH_POINT_SIZE];

	a->sleepable = b->sleepable;
	b->sleepable = sleepable;
	swap(a->expected_attach_type, b->expected_attach_type);
	memcpy(tmp, attach_point(a->aux), sizeof(tmp));
	memcpy(attach_point(a->aux), attach_point(b->aux), sizeof(tmp));
	memcpy(attach_point(b->aux), tmp, sizeof(tmp));
}

/*
 * The checks of insns ask env->prog where the program is attached.
 * Let it answer for main prog @idx. It has to be undone with @idx 0.
 */
static void enter_main(struct bpf_verifier_env *env, u32 idx)
{
	if (env->cur_main)
		swap_attach_point(env, &env->mains[env->cur_main]);
	env->cur_main = idx;
	if (idx)
		swap_attach_point(env, &env->mains[idx]);
}

static const struct btf_type *subprog_ret_type(struct bpf_verifier_env *env, int subprog)
{
	const struct btf_type *func, *func_proto;
	const struct btf *btf = env->prog->aux->btf;
	u32 btf_id;

	if (!btf || !env->prog->aux->func_info)
		return NULL;

	btf_id = env->prog->aux->func_info[subprog].type_id;

	/* Both already validated by prepare_btf_func() at prog load. */
	func = btf_type_by_id(btf, btf_id);
	func_proto = btf_type_by_id(btf, func->type);

	return btf_type_skip_modifiers(btf, func_proto->type, NULL);
}

static bool subprog_returns_void(struct bpf_verifier_env *env, int subprog)
{
	const struct btf_type *type = subprog_ret_type(env, subprog);

	return type && btf_type_is_void(type);
}

static u32 ret_regs_cnt(u32 size)
{
	return size > 8 && size <= 16 ? 2 : 1;
}

/* Registers holding a function return value, in order. See ret_regs_cnt(). */
static const int ret_regs[] = { BPF_REG_0, BPF_REG_2 };

static int bpf_compute_subprog_ret_regs(struct bpf_verifier_env *env)
{
	const struct btf *btf = env->prog->aux->btf;
	const struct btf_type *type;
	int subprog;
	u32 size;

	if (!env->prog->jit_requested || bpf_prog_is_offloaded(env->prog->aux))
		return 0;

	/*
	 * Skip the main program: its return value is the program's exit code,
	 * read out of R0, so it never uses the register pair. An extension does
	 * have a real prototype for subprog 0, but btf_check_func_type_match()
	 * refuses to replace a function returning more than 8 bytes.
	 */
	for (subprog = 1; subprog < env->subprog_cnt; subprog++) {
		type = subprog_ret_type(env, subprog);
		if (!type || btf_type_is_void(type) || bpf_subprog_is_main(env, subprog))
			continue;
		if (verifier_bug_if(IS_ERR(btf_resolve_size(btf, type, &size)), env,
				    "cannot size return type of subprog %d", subprog))
			return -EFAULT;
		if (ret_regs_cnt(size) > 1) {
			subprog_info(env, subprog)->ret_reg_pair = true;
			subprog_aux(env, subprog)->ret_reg_pair = true;
			env->prog->jit_required = 1;
		}
	}

	return 0;
}

const char *bpf_subprog_name(const struct bpf_verifier_env *env, int subprog)
{
	struct bpf_func_info *info;

	if (!env->prog->aux->func_info)
		return "";

	info = &env->prog->aux->func_info[subprog];
	return btf_type_name(env->prog->aux->btf, info->type_id);
}

static void mark_subprog_exc_cb(struct bpf_verifier_env *env, int subprog)
{
	struct bpf_subprog_info *info = subprog_info(env, subprog);

	info->is_cb = true;
	info->is_async_cb = true;
	info->is_exception_cb = true;
	/* The landing pads of the main program call it. */
	info->is_called = true;
}

static bool subprog_is_exc_cb(struct bpf_verifier_env *env, int subprog)
{
	return subprog_info(env, subprog)->is_exception_cb;
}

static bool reg_may_point_to_spin_lock(const struct bpf_reg_state *reg)
{
	return btf_record_has_field(reg_btf_record(reg), BPF_SPIN_LOCK | BPF_RES_SPIN_LOCK);
}

static bool type_is_rdonly_mem(u32 type)
{
	return type & MEM_RDONLY;
}

static bool is_acquire_function(enum bpf_func_id func_id,
				const struct bpf_map *map)
{
	enum bpf_map_type map_type = map ? map->map_type : BPF_MAP_TYPE_UNSPEC;

	if (func_id == BPF_FUNC_sk_lookup_tcp ||
	    func_id == BPF_FUNC_sk_lookup_udp ||
	    func_id == BPF_FUNC_skc_lookup_tcp ||
	    func_id == BPF_FUNC_ringbuf_reserve ||
	    func_id == BPF_FUNC_kptr_xchg)
		return true;

	if (func_id == BPF_FUNC_map_lookup_elem &&
	    (map_type == BPF_MAP_TYPE_SOCKMAP ||
	     map_type == BPF_MAP_TYPE_SOCKHASH))
		return true;

	return false;
}

static bool is_ptr_cast_function(enum bpf_func_id func_id)
{
	return func_id == BPF_FUNC_tcp_sock ||
		func_id == BPF_FUNC_sk_fullsock ||
		func_id == BPF_FUNC_skc_to_tcp_sock ||
		func_id == BPF_FUNC_skc_to_tcp6_sock ||
		func_id == BPF_FUNC_skc_to_udp6_sock ||
		func_id == BPF_FUNC_skc_to_mptcp_sock ||
		func_id == BPF_FUNC_skc_to_tcp_timewait_sock ||
		func_id == BPF_FUNC_skc_to_tcp_request_sock;
}

static bool is_sync_callback_calling_kfunc(u32 btf_id);
static bool insn_has_cb_pad(const struct bpf_insn *insn);
static bool is_async_callback_calling_kfunc(u32 btf_id);
static bool is_call_rcu_kfunc(u32 btf_id);
static bool is_callback_calling_kfunc(u32 btf_id);

static bool is_bpf_wq_set_callback_kfunc(u32 btf_id);
static bool is_task_work_add_kfunc(u32 func_id);

static bool is_sync_callback_calling_function(enum bpf_func_id func_id)
{
	return func_id == BPF_FUNC_for_each_map_elem ||
	       func_id == BPF_FUNC_find_vma ||
	       func_id == BPF_FUNC_loop ||
	       func_id == BPF_FUNC_user_ringbuf_drain;
}

static bool is_async_callback_calling_function(enum bpf_func_id func_id)
{
	return func_id == BPF_FUNC_timer_set_callback;
}

static bool is_callback_calling_function(enum bpf_func_id func_id)
{
	return is_sync_callback_calling_function(func_id) ||
	       is_async_callback_calling_function(func_id);
}

bool bpf_is_sync_callback_calling_insn(struct bpf_insn *insn)
{
	return (bpf_helper_call(insn) && is_sync_callback_calling_function(insn->imm)) ||
	       (bpf_pseudo_kfunc_call(insn) && is_sync_callback_calling_kfunc(insn->imm));
}

bool bpf_is_async_callback_calling_insn(struct bpf_insn *insn)
{
	return (bpf_helper_call(insn) && is_async_callback_calling_function(insn->imm)) ||
	       (bpf_pseudo_kfunc_call(insn) && is_async_callback_calling_kfunc(insn->imm));
}

static bool is_async_cb_sleepable(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	/* bpf_timer callbacks are never sleepable. */
	if (bpf_helper_call(insn) && insn->imm == BPF_FUNC_timer_set_callback)
		return false;

	/* bpf_call_rcu and bpf_call_rcu_tasks_trace callbacks are never sleepable. */
	if (bpf_pseudo_kfunc_call(insn) && insn->off == 0 && is_call_rcu_kfunc(insn->imm))
		return false;

	/* bpf_wq and bpf_task_work callbacks are always sleepable. */
	if (bpf_pseudo_kfunc_call(insn) && insn->off == 0 &&
	    (is_bpf_wq_set_callback_kfunc(insn->imm) || is_task_work_add_kfunc(insn->imm)))
		return true;

	verifier_bug(env, "unhandled async callback in is_async_cb_sleepable");
	return false;
}

/* From here on the maps of the program count it as a sleepable user. */
static void mark_sleepable_async_cb(struct bpf_verifier_env *env)
{
	int i;

	if (bpf_prog_runs_sleepable(env->prog))
		return;

	env->prog->aux->sleepable_async_cb = true;
	for (i = 0; i < env->used_map_cnt; i++)
		atomic64_inc(&env->used_maps[i]->sleepable_refcnt);
}

bool bpf_is_may_goto_insn(struct bpf_insn *insn)
{
	return insn->code == (BPF_JMP | BPF_JCOND) && insn->src_reg == BPF_MAY_GOTO;
}

static bool is_spi_bounds_valid(struct bpf_func_state *state, int spi, int nr_slots)
{
	int allocated_slots = bpf_stack_nr_slots(state);

	/*
	 * We need to check that slots between [spi - nr_slots + 1, spi] are
	 * within [0, allocated_stack).
	 *
	 * Please note that the spi grows downwards. For example, a dynptr
	 * takes the size of two stack slots; the first slot will be at
	 * spi and the second slot will be at spi - 1.
	 */
	return spi - nr_slots + 1 >= 0 && spi < allocated_slots;
}

static int stack_slot_obj_get_spi(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			          const char *obj_kind, int nr_slots)
{
	int off, spi;

	if (!tnum_is_const(reg->var_off)) {
		verbose(env, "%s has to be at a constant offset\n", obj_kind);
		return -EINVAL;
	}

	off = reg->var_off.value;
	if (off >= 0 || off % BPF_REG_SIZE) {
		verbose(env, "cannot pass in %s at an offset=%d\n", obj_kind, off);
		return -EINVAL;
	}

	spi = bpf_get_spi(off);
	if (spi + 1 < nr_slots) {
		verbose(env, "cannot pass in %s at an offset=%d\n", obj_kind, off);
		return -EINVAL;
	}

	if (!is_spi_bounds_valid(bpf_func(env, reg), spi, nr_slots))
		return -ERANGE;
	return spi;
}

static int dynptr_get_spi(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	return stack_slot_obj_get_spi(env, reg, "dynptr", BPF_DYNPTR_NR_SLOTS);
}

static int iter_get_spi(struct bpf_verifier_env *env, struct bpf_reg_state *reg, int nr_slots)
{
	return stack_slot_obj_get_spi(env, reg, "iter", nr_slots);
}

static int irq_flag_get_spi(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	return stack_slot_obj_get_spi(env, reg, "irq_flag", 1);
}

static enum bpf_dynptr_type arg_to_dynptr_type(enum bpf_arg_type arg_type)
{
	switch (arg_type & DYNPTR_TYPE_FLAG_MASK) {
	case DYNPTR_TYPE_LOCAL:
		return BPF_DYNPTR_TYPE_LOCAL;
	case DYNPTR_TYPE_RINGBUF:
		return BPF_DYNPTR_TYPE_RINGBUF;
	case DYNPTR_TYPE_SKB:
		return BPF_DYNPTR_TYPE_SKB;
	case DYNPTR_TYPE_XDP:
		return BPF_DYNPTR_TYPE_XDP;
	case DYNPTR_TYPE_SKB_META:
		return BPF_DYNPTR_TYPE_SKB_META;
	case DYNPTR_TYPE_FILE:
		return BPF_DYNPTR_TYPE_FILE;
	default:
		return BPF_DYNPTR_TYPE_INVALID;
	}
}

static enum bpf_type_flag get_dynptr_type_flag(enum bpf_dynptr_type type)
{
	switch (type) {
	case BPF_DYNPTR_TYPE_LOCAL:
		return DYNPTR_TYPE_LOCAL;
	case BPF_DYNPTR_TYPE_RINGBUF:
		return DYNPTR_TYPE_RINGBUF;
	case BPF_DYNPTR_TYPE_SKB:
		return DYNPTR_TYPE_SKB;
	case BPF_DYNPTR_TYPE_XDP:
		return DYNPTR_TYPE_XDP;
	case BPF_DYNPTR_TYPE_SKB_META:
		return DYNPTR_TYPE_SKB_META;
	case BPF_DYNPTR_TYPE_FILE:
		return DYNPTR_TYPE_FILE;
	default:
		return 0;
	}
}

static bool dynptr_type_referenced(enum bpf_dynptr_type type)
{
	return type == BPF_DYNPTR_TYPE_RINGBUF || type == BPF_DYNPTR_TYPE_FILE;
}

static void __mark_dynptr_reg(struct bpf_reg_state *reg,
			      enum bpf_dynptr_type type,
			      bool first_slot, int id, int parent_id);

static void mark_dynptr_stack_regs(struct bpf_verifier_env *env,
				   struct bpf_reg_state *sreg1,
				   struct bpf_reg_state *sreg2,
				   enum bpf_dynptr_type type, int parent_id)
{
	int id = bpf_new_id(env);

	__mark_dynptr_reg(sreg1, type, true, id, parent_id);
	__mark_dynptr_reg(sreg2, type, false, id, parent_id);
}

static void mark_dynptr_cb_reg(struct bpf_verifier_env *env,
			       struct bpf_reg_state *reg,
			       enum bpf_dynptr_type type)
{
	__mark_dynptr_reg(reg, type, true, bpf_new_id(env), 0);
}

static int destroy_if_dynptr_stack_slot(struct bpf_verifier_env *env,
				        struct bpf_func_state *state, int spi);

static int destroy_dynptrs_in_stack_slots(struct bpf_verifier_env *env,
					  struct bpf_func_state *state,
					  int first_spi, int last_spi)
{
	int spi, err;

	for (spi = first_spi; spi <= last_spi; spi++) {
		err = destroy_if_dynptr_stack_slot(env, state, spi);
		if (err)
			return err;
	}

	return 0;
}

static int mark_stack_slots_dynptr(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				   enum bpf_arg_type arg_type, int insn_idx,
				   struct ref_obj_desc *ref_obj, struct bpf_dynptr_desc *dynptr)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int spi, i, err, parent_id = 0;
	enum bpf_dynptr_type type;

	spi = dynptr_get_spi(env, reg);
	if (spi < 0)
		return spi;

	/* We cannot assume both spi and spi - 1 belong to the same dynptr,
	 * hence we need to destroy dynptrs in both slots,
	 * to ensure that for the following example:
	 *	[d1][d1][d2][d2]
	 * spi    3   2   1   0
	 * So marking spi = 2 should lead to destruction of both d1 and d2. In
	 * case they do belong to same dynptr, second call won't see slot_type
	 * as STACK_DYNPTR and will simply skip destruction.
	 */
	err = destroy_dynptrs_in_stack_slots(env, state, spi - 1, spi);
	if (err)
		return err;

	for (i = 0; i < BPF_REG_SIZE; i++) {
		bpf_stack_slot(state, spi)->slot_type[i] = STACK_DYNPTR;
		bpf_stack_slot(state, spi - 1)->slot_type[i] = STACK_DYNPTR;
	}

	type = arg_to_dynptr_type(arg_type);
	if (type == BPF_DYNPTR_TYPE_INVALID)
		return -EINVAL;

	if (dynptr->type == BPF_DYNPTR_TYPE_INVALID) { /* dynptr constructors */
		err = validate_ref_obj(env, ref_obj);
		if (err)
			return err;

		/* All non-clone constructors take their backing object in R1. */
		parent_id = reg_lifetime_id(env, &cur_regs(env)[BPF_REG_1]);

		if (dynptr_type_referenced(type)) {
			int id;

			/*
			 * Create an intermediate reference that tracks the referenced
			 * object for the referenced dynptr. Freeing a referenced dynptr
			 * through helpers/kfuncs will invalidate all clones.
			 */
			id = acquire_reference(env, insn_idx, parent_id);
			if (id < 0)
				return id;

			parent_id = id;
		}
	} else { /* bpf_dynptr_clone() */
		parent_id = dynptr->parent_id;
	}

	mark_dynptr_stack_regs(env, &bpf_stack_slot(state, spi)->spilled_ptr,
			       &bpf_stack_slot(state, spi - 1)->spilled_ptr, type, parent_id);

	/* Either a dynptr or its clone releases their reference, so no hidden slot can track it. */
	if (dynptr_type_referenced(type) && dynptr->type != BPF_DYNPTR_TYPE_INVALID)
		bpf_pad_no_slots(env, BPF_PAD_GROUP_REFS);
	else if (dynptr_type_referenced(type))
		bpf_pad_note_acquire(env, reg);

	return 0;
}

static void invalidate_dynptr(struct bpf_verifier_env *env, struct bpf_stack_state *stack)
{
	int i;

	for (i = 0; i < BPF_REG_SIZE; i++) {
		stack[0].slot_type[i] = STACK_INVALID;
		stack[1].slot_type[i] = STACK_INVALID;
	}

	bpf_mark_reg_not_init(env, &stack[0].spilled_ptr);
	bpf_mark_reg_not_init(env, &stack[1].spilled_ptr);
}

static int unmark_stack_slots_dynptr(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int spi;

	spi = dynptr_get_spi(env, reg);
	if (spi < 0)
		return spi;

	/*
	 * For referenced dynptr, release the parent ref which cascades to
	 * all clones and derived slices. For non-referenced dynptr, only
	 * the dynptr and slices derived from it will be invalidated.
	 */
	reg = &bpf_stack_slot(state, spi)->spilled_ptr;
	return release_reference(env, dynptr_type_referenced(reg->dynptr.type)
				      ? reg->parent_id
				      : reg->id);
}

static void mark_reg_invalid(const struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	if (!env->allow_ptr_leaks)
		bpf_mark_reg_not_init(env, reg);
	else
		bpf_mark_reg_unknown(reg);
}

static int dynptr_ref_cnt(struct bpf_verifier_env *env, int v_parent_id)
{
	struct bpf_stack_state *stack;
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	int ref_cnt = 0;

	bpf_for_each_reg_in_vstate_mask(env->cur_state, state, reg, stack, 1 << STACK_DYNPTR, ({
		if (!stack || stack->slot_type[0] != STACK_DYNPTR)
			continue;
		if (!stack->spilled_ptr.dynptr.first_slot)
			continue;
		if (stack->spilled_ptr.parent_id == v_parent_id)
			ref_cnt++;
	}));

	return ref_cnt;
}

static int destroy_if_dynptr_stack_slot(struct bpf_verifier_env *env,
				        struct bpf_func_state *state, int spi)
{
	struct bpf_stack_state *slot = bpf_stack_slot(state, spi);
	int err = 0;

	/* We always ensure that STACK_DYNPTR is never set partially,
	 * hence just checking for slot_type[0] is enough. This is
	 * different for STACK_SPILL, where it may be only set for
	 * 1 byte, so code has to use is_spilled_reg.
	 */
	if (slot->slot_type[0] != STACK_DYNPTR)
		return 0;

	/* Reposition spi to first slot */
	if (!slot->spilled_ptr.dynptr.first_slot) {
		spi = spi + 1;
		slot = bpf_stack_slot(state, spi);
	}

	/*
	 * A referenced dynptr can be overwritten only if there is at
	 * least one other dynptr sharing the same virtual ref parent,
	 * ensuring the reference can still be properly released.
	 */
	if (dynptr_type_referenced(slot->spilled_ptr.dynptr.type) &&
	    dynptr_ref_cnt(env, slot->spilled_ptr.parent_id) <= 1) {
		verbose(env, "cannot overwrite referenced dynptr\n");
		bpf_diag_res(
			env, env->insn_idx, "referenced dynptr overwrite",
			"This stack slot contains a dynptr that owns or protects a referenced resource. Overwriting the last dynptr for that resource would lose the verifier-tracked release path.",
			"Release or clone the dynptr so another live dynptr still tracks the referenced resource before overwriting this stack slot.");
		return -EINVAL;
	}

	/* Invalidate the dynptr and any derived slices */
	err = release_reference(env, slot->spilled_ptr.id);
	if (!err) {
		mark_stack_slot_scratched(env, spi);
		mark_stack_slot_scratched(env, spi - 1);
	}

	return err;
}

static bool is_dynptr_reg_valid_uninit(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	int spi;

	if (reg->type == CONST_PTR_TO_DYNPTR)
		return false;

	spi = dynptr_get_spi(env, reg);

	/* -ERANGE (i.e. spi not falling into allocated stack slots) isn't an
	 * error because this just means the stack state hasn't been updated yet.
	 * We will do check_mem_access to check and update stack bounds later.
	 */
	if (spi < 0 && spi != -ERANGE)
		return false;

	/* We don't need to check if the stack slots are marked by previous
	 * dynptr initializations because we allow overwriting existing unreferenced
	 * STACK_DYNPTR slots, see mark_stack_slots_dynptr which calls
	 * destroy_if_dynptr_stack_slot to ensure dynptr objects at the slots we are
	 * touching are completely destructed before we reinitialize them for a new
	 * one. For referenced ones, destroy_if_dynptr_stack_slot returns an error early
	 * instead of delaying it until the end where the user will get "Unreleased
	 * reference" error.
	 */
	return true;
}

static bool is_dynptr_reg_valid_init(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *slot;
	int i, spi;

	/* This already represents first slot of initialized bpf_dynptr.
	 *
	 * CONST_PTR_TO_DYNPTR already has fixed and var_off as 0 due to
	 * check_func_arg_reg_off's logic, so we don't need to check its
	 * offset and alignment.
	 */
	if (reg->type == CONST_PTR_TO_DYNPTR)
		return true;

	spi = dynptr_get_spi(env, reg);
	if (spi < 0)
		return false;
	slot = bpf_stack_slot(state, spi);
	if (!slot->spilled_ptr.dynptr.first_slot)
		return false;

	for (i = 0; i < BPF_REG_SIZE; i++) {
		if (slot->slot_type[i] != STACK_DYNPTR ||
		    bpf_stack_slot(state, spi - 1)->slot_type[i] != STACK_DYNPTR)
			return false;
	}

	return true;
}

static enum bpf_dynptr_type dynptr_reg_type(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_func_state *state;
	int spi;

	if (reg->type == CONST_PTR_TO_DYNPTR)
		return reg->dynptr.type;

	spi = dynptr_get_spi(env, reg);
	if (spi < 0)
		return BPF_DYNPTR_TYPE_INVALID;
	state = bpf_func(env, reg);
	return bpf_stack_slot(state, spi)->spilled_ptr.dynptr.type;
}

static bool dynptr_write_changes_pkt_data(enum bpf_dynptr_type type)
{
	return type == BPF_DYNPTR_TYPE_SKB || type == BPF_DYNPTR_TYPE_SKB_META;
}

/* The data of the other types is contiguous: bpf_dynptr_slice() does not use the buffer. */
static bool dynptr_slice_may_be_buffer(enum bpf_dynptr_type type)
{
	return type != BPF_DYNPTR_TYPE_LOCAL && type != BPF_DYNPTR_TYPE_RINGBUF &&
	       type != BPF_DYNPTR_TYPE_SKB_META;
}

static bool is_dynptr_type_expected(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				    enum bpf_arg_type arg_type)
{
	/*
	 * ARG_PTR_TO_DYNPTR without a type flag takes any type of dynptr.
	 * Test the flags rather than the whole arg_type, which may carry
	 * unrelated ones such as PTR_MAYBE_NULL.
	 */
	if (!(arg_type & DYNPTR_TYPE_FLAG_MASK))
		return true;

	return dynptr_reg_type(env, reg) == arg_to_dynptr_type(arg_type);
}

static void __mark_reg_known_zero(struct bpf_reg_state *reg);

static bool in_rcu_cs(struct bpf_verifier_env *env);

static bool is_kfunc_rcu_protected(struct bpf_call_arg_meta *meta);

/* The number of loops that the frames of @st below @frameno are in */
static u32 nr_loops_below(const struct bpf_verifier_state *st, u32 frameno)
{
	u32 fr, nr = 0;

	for (fr = 0; fr < frameno; fr++)
		nr += st->frame[fr]->loop_stack_cnt;
	return nr;
}

static int mark_stack_slots_iter(struct bpf_verifier_env *env,
				 struct bpf_call_arg_meta *meta,
				 struct bpf_reg_state *reg, int insn_idx,
				 struct btf *btf, u32 btf_id, int nr_slots)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int spi, i, j, id;

	spi = iter_get_spi(env, reg, nr_slots);
	if (spi < 0)
		return spi;

	id = acquire_reference(env, insn_idx, 0);
	if (id < 0)
		return id;

	for (i = 0; i < nr_slots; i++) {
		struct bpf_stack_state *slot = bpf_stack_slot(state, spi - i);
		struct bpf_reg_state *st = &slot->spilled_ptr;

		__mark_reg_known_zero(st);
		st->type = PTR_TO_STACK; /* we don't have dedicated reg type */
		if (is_kfunc_rcu_protected(meta)) {
			if (in_rcu_cs(env))
				st->type |= MEM_RCU;
			else
				st->type |= PTR_UNTRUSTED;
		}
		st->id = i == 0 ? id : 0;
		st->iter.btf = btf;
		st->iter.btf_id = btf_id;
		st->iter.state = BPF_ITER_STATE_ACTIVE;
		st->iter.loops = nr_loops_below(env->cur_state, env->cur_state->curframe + 1);

		for (j = 0; j < BPF_REG_SIZE; j++)
			slot->slot_type[j] = STACK_ITER;

		mark_stack_slot_scratched(env, spi - i);
	}
	bpf_pad_note_acquire(env, reg);

	return 0;
}

static int unmark_stack_slots_iter(struct bpf_verifier_env *env,
				   struct bpf_reg_state *reg, int nr_slots)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int spi, i, j, err;

	spi = iter_get_spi(env, reg, nr_slots);
	if (spi < 0)
		return spi;

	for (i = 0; i < nr_slots; i++) {
		struct bpf_stack_state *slot = bpf_stack_slot(state, spi - i);
		struct bpf_reg_state *st = &slot->spilled_ptr;

		if (i == 0) {
			err = release_reference(env, st->id);
			if (err)
				return err;
		}

		bpf_mark_reg_not_init(env, st);

		for (j = 0; j < BPF_REG_SIZE; j++)
			slot->slot_type[j] = STACK_INVALID;

		mark_stack_slot_scratched(env, spi - i);
	}

	return 0;
}

static bool is_iter_reg_valid_uninit(struct bpf_verifier_env *env,
				     struct bpf_reg_state *reg, int nr_slots)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int spi, i, j;

	/* For -ERANGE (i.e. spi not falling into allocated stack slots), we
	 * will do check_mem_access to check and update stack bounds later, so
	 * return true for that case.
	 */
	spi = iter_get_spi(env, reg, nr_slots);
	if (spi == -ERANGE)
		return true;
	if (spi < 0)
		return false;

	for (i = 0; i < nr_slots; i++) {
		struct bpf_stack_state *slot = bpf_stack_slot(state, spi - i);

		for (j = 0; j < BPF_REG_SIZE; j++)
			if (slot->slot_type[j] == STACK_ITER)
				return false;
	}

	return true;
}

/* Returns 0 if the @nr_slots stack slots of @state from @spi down hold an iterator of @btf_id. */
int bpf_iter_slots_valid_init(const struct bpf_func_state *state, int spi, const struct btf *btf,
			      u32 btf_id, int nr_slots)
{
	int i, j;

	for (i = 0; i < nr_slots; i++) {
		struct bpf_stack_state *slot = bpf_stack_slot(state, spi - i);
		struct bpf_reg_state *st = &slot->spilled_ptr;

		if (st->type & PTR_UNTRUSTED)
			return -EPROTO;
		/* only main (first) slot has id set */
		if (i == 0 && !st->id)
			return -EINVAL;
		if (i != 0 && st->id)
			return -EINVAL;
		if (st->iter.btf != btf || st->iter.btf_id != btf_id)
			return -EINVAL;

		for (j = 0; j < BPF_REG_SIZE; j++)
			if (slot->slot_type[j] != STACK_ITER)
				return -EINVAL;
	}

	return 0;
}

static int is_iter_reg_valid_init(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				   struct btf *btf, u32 btf_id, int nr_slots)
{
	int spi = iter_get_spi(env, reg, nr_slots);

	if (spi < 0)
		return -EINVAL;
	return bpf_iter_slots_valid_init(bpf_func(env, reg), spi, btf, btf_id, nr_slots);
}

static int acquire_irq_state(struct bpf_verifier_env *env, int insn_idx);
static int release_irq_state(struct bpf_verifier_env *env, int id);

static int mark_stack_slot_irq_flag(struct bpf_verifier_env *env,
				     struct bpf_call_arg_meta *meta,
				     struct bpf_reg_state *reg, int insn_idx,
				     int kfunc_class)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *slot;
	struct bpf_reg_state *st;
	int spi, i, id;

	spi = irq_flag_get_spi(env, reg);
	if (spi < 0)
		return spi;

	id = acquire_irq_state(env, insn_idx);
	if (id < 0)
		return id;

	slot = bpf_stack_slot(state, spi);
	st = &slot->spilled_ptr;

	__mark_reg_known_zero(st);
	st->type = PTR_TO_STACK; /* we don't have dedicated reg type */
	st->id = id;
	st->irq.kfunc_class = kfunc_class;

	for (i = 0; i < BPF_REG_SIZE; i++)
		slot->slot_type[i] = STACK_IRQ_FLAG;

	mark_stack_slot_scratched(env, spi);
	/* Irq flags that bpf_res_spin_lock_irqsave() saves are recorded with the lock. */
	if (kfunc_class == IRQ_NATIVE_KFUNC)
		bpf_pad_note_acquire(env, reg);
	return 0;
}

static int unmark_stack_slot_irq_flag(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				      int kfunc_class)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *slot;
	struct bpf_reg_state *st;
	int spi, i, err;

	spi = irq_flag_get_spi(env, reg);
	if (spi < 0)
		return spi;

	slot = bpf_stack_slot(state, spi);
	st = &slot->spilled_ptr;

	if (st->irq.kfunc_class != kfunc_class) {
		const char *flag_kfunc = st->irq.kfunc_class == IRQ_NATIVE_KFUNC ? "native" : "lock";
		const char *used_kfunc = kfunc_class == IRQ_NATIVE_KFUNC ? "native" : "lock";
		const char *reason;

		verbose(env, "irq flag acquired by %s kfuncs cannot be restored with %s kfuncs\n",
			flag_kfunc, used_kfunc);
		reason = bpf_diag_fmt(env,
				      "This IRQ flag was saved by %s IRQ kfuncs, but the restore call "
			"belongs to the %s IRQ kfunc family. Save and restore operations "
			"must use the same family.",
			flag_kfunc, used_kfunc);
		bpf_diag_irq(env, env->insn_idx, "IRQ flag restore mismatch", reason,
			     "Restore the flag with the matching IRQ restore kfunc for the save "
			     "operation that created it.",
			     bpf_diag_irq_depth(env->cur_state));
		return -EINVAL;
	}

	err = release_irq_state(env, st->id);
	WARN_ON_ONCE(err && err != -EACCES);
	if (err) {
		int insn_idx = 0;

		for (int i = 0; i < env->cur_state->acquired_refs; i++) {
			if (env->cur_state->refs[i].id == env->cur_state->active_irq_id) {
				insn_idx = env->cur_state->refs[i].insn_idx;
				break;
			}
		}

		verbose(env, "cannot restore irq state out of order, expected id=%d acquired at insn_idx=%d\n",
			env->cur_state->active_irq_id, insn_idx);
		bpf_diag_irq(env, env->insn_idx, "IRQ flag restore out of order",
			     "IRQ-disabled regions must be restored in last-in, first-out order, "
			     "but this restore does not match the currently active IRQ flag.",
			     "Restore nested IRQ flags in the reverse order they were saved.",
			     bpf_diag_irq_depth(env->cur_state));
		return err;
	}

	bpf_mark_reg_not_init(env, st);

	for (i = 0; i < BPF_REG_SIZE; i++)
		slot->slot_type[i] = STACK_INVALID;

	mark_stack_slot_scratched(env, spi);
	return 0;
}

static bool is_irq_flag_reg_valid_uninit(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *slot;
	int spi, i;

	/* For -ERANGE (i.e. spi not falling into allocated stack slots), we
	 * will do check_mem_access to check and update stack bounds later, so
	 * return true for that case.
	 */
	spi = irq_flag_get_spi(env, reg);
	if (spi == -ERANGE)
		return true;
	if (spi < 0)
		return false;

	slot = bpf_stack_slot(state, spi);

	for (i = 0; i < BPF_REG_SIZE; i++)
		if (slot->slot_type[i] == STACK_IRQ_FLAG)
			return false;
	return true;
}

static int is_irq_flag_reg_valid_init(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *slot;
	struct bpf_reg_state *st;
	int spi, i;

	spi = irq_flag_get_spi(env, reg);
	if (spi < 0)
		return -EINVAL;

	slot = bpf_stack_slot(state, spi);
	st = &slot->spilled_ptr;

	if (!st->id)
		return -EINVAL;

	for (i = 0; i < BPF_REG_SIZE; i++)
		if (slot->slot_type[i] != STACK_IRQ_FLAG)
			return -EINVAL;
	return 0;
}

/* Check if given stack slot is "special":
 *   - spilled register state (STACK_SPILL);
 *   - dynptr state (STACK_DYNPTR);
 *   - iter state (STACK_ITER).
 *   - irq flag state (STACK_IRQ_FLAG)
 */
static bool is_stack_slot_special(const struct bpf_stack_state *stack)
{
	enum bpf_stack_slot_type type = stack->slot_type[BPF_REG_SIZE - 1];

	switch (type) {
	case STACK_SPILL:
	case STACK_DYNPTR:
	case STACK_ITER:
	case STACK_IRQ_FLAG:
		return true;
	case STACK_INVALID:
	case STACK_POISON:
	case STACK_MISC:
	case STACK_ZERO:
		return false;
	default:
		WARN_ONCE(1, "unknown stack slot type %d\n", type);
		return true;
	}
}

/* The reg state of a pointer or a bounded scalar was saved when
 * it was spilled to the stack.
 */

/*
 * Mark stack slot as STACK_MISC, unless it is already:
 * - STACK_INVALID, in which case they are equivalent.
 * - STACK_ZERO, in which case we preserve more precise STACK_ZERO.
 * - STACK_POISON, which truly forbids access to the slot.
 * Regardless of allow_ptr_leaks setting (i.e., privileged or unprivileged
 * mode), we won't promote STACK_INVALID to STACK_MISC. In privileged case it is
 * unnecessary as both are considered equivalent when loading data and comparing states,
 * in case of unprivileged mode it will be incorrect to allow reads of invalid
 * slots.
 */
static void mark_stack_slot_misc(struct bpf_verifier_env *env, u8 *stype)
{
	if (*stype == STACK_ZERO)
		return;
	if (*stype == STACK_INVALID || *stype == STACK_POISON)
		return;
	*stype = STACK_MISC;
}

static void scrub_spilled_slot(u8 *stype)
{
	if (*stype != STACK_INVALID && *stype != STACK_POISON)
		*stype = STACK_MISC;
}

/* copy array src of length n * size bytes to dst. dst is reallocated if it's too
 * small to hold src. This is different from krealloc since we don't want to preserve
 * the contents of dst.
 *
 * Leaves dst untouched if src is NULL or length is zero. Returns NULL if memory could
 * not be allocated.
 */
static void *copy_array(void *dst, const void *src, size_t n, size_t size, gfp_t flags)
{
	size_t alloc_bytes;
	void *orig = dst;
	size_t bytes;

	if (ZERO_OR_NULL_PTR(src))
		goto out;

	if (unlikely(check_mul_overflow(n, size, &bytes)))
		return NULL;

	alloc_bytes = max(ksize(orig), kmalloc_size_roundup(bytes));
	dst = krealloc(orig, alloc_bytes, flags);
	if (!dst) {
		kfree(orig);
		return NULL;
	}

	memcpy(dst, src, bytes);
out:
	return dst ? dst : ZERO_SIZE_PTR;
}

/* resize an array from old_n items to new_n items. the array is reallocated if it's too
 * small to hold new_n items. new items are zeroed out if the array grows.
 *
 * Contrary to krealloc_array, does not free arr if new_n is zero.
 */
static void *realloc_array(void *arr, size_t old_n, size_t new_n, size_t size)
{
	size_t alloc_size;
	void *new_arr;

	if (!new_n || old_n == new_n)
		goto out;

	alloc_size = kmalloc_size_roundup(size_mul(new_n, size));
	new_arr = krealloc(arr, alloc_size, BPF_VERIFIER_GFP);
	if (!new_arr) {
		kfree(arr);
		return NULL;
	}
	arr = new_arr;

	if (new_n > old_n)
		memset(arr + old_n * size, 0, (new_n - old_n) * size);

out:
	return arr ? arr : ZERO_SIZE_PTR;
}

static int copy_reference_state(struct bpf_verifier_state *dst, const struct bpf_verifier_state *src)
{
	dst->refs = copy_array(dst->refs, src->refs, src->acquired_refs,
			       sizeof(struct bpf_reference_state), BPF_VERIFIER_GFP);
	if (!dst->refs)
		return -ENOMEM;

	dst->held = src->held;
	return 0;
}

static int copy_stack_state(struct bpf_func_state *dst, const struct bpf_func_state *src)
{
	size_t n = bpf_stack_nr_slots(src);

	dst->stack = copy_array(dst->stack, src->stack, n, sizeof(struct bpf_stack_state),
				BPF_VERIFIER_GFP);
	if (!dst->stack)
		return -ENOMEM;

	dst->allocated_stack = src->allocated_stack;

	/* copy stack args state */
	n = src->out_stack_arg_cnt;
	if (n) {
		dst->stack_arg_regs = copy_array(dst->stack_arg_regs, src->stack_arg_regs, n,
						 sizeof(struct bpf_reg_state),
						 BPF_VERIFIER_GFP);
		if (!dst->stack_arg_regs)
			return -ENOMEM;
	}

	dst->out_stack_arg_cnt = src->out_stack_arg_cnt;
	return 0;
}

static int resize_reference_state(struct bpf_verifier_state *state, size_t n)
{
	state->refs = realloc_array(state->refs, state->acquired_refs, n,
				    sizeof(struct bpf_reference_state));
	if (!state->refs)
		return -ENOMEM;

	state->acquired_refs = n;
	return 0;
}

/* Possibly update state->allocated_stack to be at least size bytes. Also
 * possibly update the function's high-water mark in its bpf_subprog_info.
 */
static int grow_stack_state(struct bpf_verifier_env *env, struct bpf_func_state *state, int size)
{
	size_t old_n = bpf_stack_nr_slots(state), n;

	/* The stack size is always a multiple of BPF_REG_SIZE. */
	size = round_up(size, BPF_REG_SIZE);
	n = size / BPF_REG_SIZE;

	if (old_n >= n)
		return 0;

	state->stack = realloc_array(state->stack, old_n, n, sizeof(struct bpf_stack_state));
	if (!state->stack)
		return -ENOMEM;

	state->allocated_stack = size;

	/* update known max for given subprogram */
	if (env->subprog_info[state->subprogno].stack_depth < size) {
		env->subprog_info[state->subprogno].stack_depth = size;
		env->subprog_info[state->subprogno].deepest_insn = env->insn_idx;
	}

	return 0;
}

static int grow_stack_arg_slots(struct bpf_verifier_env *env,
				struct bpf_func_state *state, int cnt)
{
	size_t old_n = state->out_stack_arg_cnt;

	if (old_n >= cnt)
		return 0;

	state->stack_arg_regs = realloc_array(state->stack_arg_regs, old_n, cnt,
					      sizeof(struct bpf_reg_state));
	if (!state->stack_arg_regs)
		return -ENOMEM;

	state->out_stack_arg_cnt = cnt;
	return 0;
}

/* Acquire a pointer id from the env and update the state->refs to include
 * this new pointer reference.
 * On success, returns a valid pointer id to associate with the register
 * On failure, returns a negative errno.
 */
static struct bpf_reference_state *acquire_reference_state(struct bpf_verifier_env *env, int insn_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	int new_ofs = state->acquired_refs;
	int err;

	err = resize_reference_state(state, state->acquired_refs + 1);
	if (err)
		return NULL;
	state->refs[new_ofs].insn_idx = insn_idx;
	state->refs[new_ofs].origin = insn_idx;

	return &state->refs[new_ofs];
}

static int acquire_reference(struct bpf_verifier_env *env, int insn_idx, int parent_id)
{
	struct bpf_reference_state *s;

	s = acquire_reference_state(env, insn_idx);
	if (!s)
		return -ENOMEM;
	s->type = REF_TYPE_PTR;
	s->id = bpf_new_id(env);
	s->parent_id = parent_id;
	bpf_diag_record_ref_acquire(env, s);
	return s->id;
}

static int acquire_lock_state(struct bpf_verifier_env *env, int insn_idx, enum ref_state_type type,
			      int id, void *ptr)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_reference_state *s;

	s = acquire_reference_state(env, insn_idx);
	if (!s)
		return -ENOMEM;
	s->type = type;
	s->id = id;
	s->ptr = ptr;

	state->active_locks++;
	state->active_lock_id = id;
	state->active_lock_ptr = ptr;
	bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_LOCK, true,
				state->active_locks);
	return 0;
}

static int acquire_irq_state(struct bpf_verifier_env *env, int insn_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_reference_state *s;

	s = acquire_reference_state(env, insn_idx);
	if (!s)
		return -ENOMEM;
	s->type = REF_TYPE_IRQ;
	s->id = bpf_new_id(env);

	state->active_irq_id = s->id;
	bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_IRQ, true,
				bpf_diag_irq_depth(state));
	return s->id;
}

static void release_reference_state(struct bpf_verifier_state *state, int idx)
{
	struct bpf_func_state *frame;
	int last_idx, fr, i;
	size_t rem;

	/* the frames that were entered with it don't hold it ever since */
	for (fr = 0; fr <= state->curframe; fr++) {
		frame = state->frame[fr];
		if (idx < frame->entry_refs)
			frame->entry_refs--;
		/* arg_refs[] has 1 + an index of refs[]: clear the released one, shift the rest */
		for (i = 0; i < MAX_BPF_FUNC_REG_ARGS; i++) {
			if (frame->arg_refs[i] == idx + 1)
				frame->arg_refs[i] = 0;
			else if (frame->arg_refs[i] > idx + 1)
				frame->arg_refs[i]--;
		}
	}

	/* IRQ state requires the relative ordering of elements remaining the
	 * same, since it relies on the refs array to behave as a stack, so that
	 * it can detect out-of-order IRQ restore. Hence use memmove to shift
	 * the array instead of swapping the final element into the deleted idx.
	 */
	last_idx = state->acquired_refs - 1;
	rem = state->acquired_refs - idx - 1;
	if (last_idx && idx != last_idx)
		memmove(&state->refs[idx], &state->refs[idx + 1], sizeof(*state->refs) * rem);
	memset(&state->refs[last_idx], 0, sizeof(*state->refs));
	state->acquired_refs--;
	return;
}

/* bpf_rcu_read_unlock() or bpf_preempt_enable() is done, see release_reference_state() */
static void release_context_state(struct bpf_verifier_state *state)
{
	struct bpf_func_state *frame;
	int fr;

	for (fr = 0; fr <= state->curframe; fr++) {
		frame = state->frame[fr];
		frame->entry_rcu_locks = min(frame->entry_rcu_locks, state->active_rcu_locks);
		frame->entry_preempt_locks = min(frame->entry_preempt_locks,
						 state->active_preempt_locks);
	}
}

static bool find_reference_state(struct bpf_verifier_state *state, int id)
{
	int i;

	for (i = 0; i < state->acquired_refs; i++) {
		if (state->refs[i].type != REF_TYPE_PTR)
			continue;
		if (state->refs[i].id == id)
			return true;
	}

	return false;
}

static bool reg_is_referenced(struct bpf_verifier_env *env, const struct bpf_reg_state *reg)
{
	return find_reference_state(env->cur_state, reg->id);
}

static u32 reg_lifetime_id(struct bpf_verifier_env *env,
			   const struct bpf_reg_state *reg)
{
	return reg_is_referenced(env, reg) ? reg->id : reg->parent_id;
}

static int release_lock_state(struct bpf_verifier_env *env, int type, int id, void *ptr)
{
	struct bpf_verifier_state *state = env->cur_state;
	void *prev_ptr = NULL;
	u32 prev_id = 0;
	int i;

	for (i = 0; i < state->acquired_refs; i++) {
		if (state->refs[i].type == type && state->refs[i].id == id &&
		    state->refs[i].ptr == ptr) {
			bpf_pad_note_release(env, i);
			release_reference_state(state, i);
			state->active_locks--;
			/* Reassign active lock (id, ptr). */
			state->active_lock_id = prev_id;
			state->active_lock_ptr = prev_ptr;
			bpf_diag_record_context(env, env->insn_idx, BPF_DIAG_CONTEXT_LOCK,
						false, state->active_locks);
			return 0;
		}
		if (state->refs[i].type & REF_TYPE_LOCK_MASK) {
			prev_id = state->refs[i].id;
			prev_ptr = state->refs[i].ptr;
		}
	}
	return -EINVAL;
}

static int release_irq_state(struct bpf_verifier_env *env, int id)
{
	struct bpf_verifier_state *state = env->cur_state;
	u32 prev_id = 0;
	int i;

	if (id != state->active_irq_id)
		return -EACCES;

	for (i = 0; i < state->acquired_refs; i++) {
		if (state->refs[i].type != REF_TYPE_IRQ)
			continue;
		if (state->refs[i].id == id) {
			bpf_pad_note_release(env, i);
			release_reference_state(state, i);
			state->active_irq_id = prev_id;
			bpf_diag_record_context(env, env->insn_idx, BPF_DIAG_CONTEXT_IRQ,
						false, bpf_diag_irq_depth(state));
			return 0;
		} else {
			prev_id = state->refs[i].id;
		}
	}
	return -EINVAL;
}

static struct bpf_reference_state *find_lock_state(struct bpf_verifier_state *state, enum ref_state_type type,
						   int id, void *ptr)
{
	int i;

	for (i = 0; i < state->acquired_refs; i++) {
		struct bpf_reference_state *s = &state->refs[i];

		if (!(s->type & type))
			continue;

		if (s->id == id && s->ptr == ptr)
			return s;
	}
	return NULL;
}

static void leave_loops(struct bpf_func_state *state, u32 cnt)
{
	while (state->loop_stack_cnt > cnt)
		bpf_flow_put_header_state(&state->loop_stack[--state->loop_stack_cnt]);
}

static void free_func_state(struct bpf_func_state *state)
{
	if (!state)
		return;
	leave_loops(state, 0);
	kfree(state->loop_stack);
	kfree(state->stack_arg_regs);
	kfree(state->stack);
	kfree(state);
}

/* @st is new or has grown */
void bpf_charge_state(struct bpf_verifier_env *env, struct bpf_verifier_state *st)
{
	/* with the struct that holds it */
	u32 bytes = 2 * sizeof(*st) + ksize(st->refs), fr;
	struct bpf_func_state *f;

	bytes += bpf_equations_bytes(&st->equations);
	for (fr = 0; fr <= st->curframe && (f = st->frame[fr]); fr++)
		bytes += kmalloc_size_roundup(sizeof(*f)) + ksize(f->stack) +
			 ksize(f->stack_arg_regs) + ksize(f->loop_stack);
	env->mem += bytes - (s64)st->bytes;
	st->bytes = bytes;
}

void bpf_free_verifier_state(struct bpf_verifier_env *env, struct bpf_verifier_state *state,
			     bool free_self)
{
	int i;

	env->mem -= state->bytes;
	state->bytes = 0;
	for (i = 0; i <= state->curframe; i++) {
		free_func_state(state->frame[i]);
		state->frame[i] = NULL;
	}
	kfree(state->refs);
	bpf_equations_free(&state->equations);
	if (free_self)
		kfree(state);
}

/* copy verifier state from src to dst growing dst stack space
 * when necessary to accommodate larger src stack
 */
static int copy_func_state(struct bpf_func_state *dst,
			   const struct bpf_func_state *src)
{
	u32 i;

	leave_loops(dst, 0);
	memcpy(dst, src, offsetof(struct bpf_func_state, stack));
	/* Instruction accounting is path-local, not part of verifier state. */
	dst->insns_subtotal = 0;
	dst->loop_stack_cnt = 0;
	dst->loop_stack = copy_array(dst->loop_stack, src->loop_stack, src->loop_stack_cnt,
				     sizeof(*src->loop_stack), BPF_VERIFIER_GFP);
	if (!dst->loop_stack)
		return -ENOMEM;
	dst->loop_stack_cnt = src->loop_stack_cnt;
	for (i = 0; i < src->loop_stack_cnt; i++)
		if (src->loop_stack[i].header_state)
			src->loop_stack[i].header_state->refcnt++;
	return copy_stack_state(dst, src);
}

int bpf_copy_verifier_state(struct bpf_verifier_env *env, struct bpf_verifier_state *dst_state,
			    const struct bpf_verifier_state *src)
{
	struct bpf_func_state *dst;
	int i, err;

	/* if dst has more stack frames then src frame, free them */
	for (i = src->curframe + 1; i <= dst_state->curframe; i++) {
		free_func_state(dst_state->frame[i]);
		dst_state->frame[i] = NULL;
	}
	err = copy_reference_state(dst_state, src) ?:
	      bpf_equations_copy(env, &dst_state->equations, &src->equations);
	if (err)
		return err;
	bpf_add_cost(env, bpf_xreg_cnt(src) + src->acquired_refs, BPF_COST_COPY);
	dst_state->speculative = src->speculative;
	dst_state->infeasible = src->infeasible;
	dst_state->max_held_cnt = src->max_held_cnt;
	dst_state->suspect_loops = src->suspect_loops;
	dst_state->join_key = src->join_key;
	dst_state->instance_id = src->instance_id;
	dst_state->insn_idx = src->insn_idx;
	dst_state->last_insn_idx = src->last_insn_idx;
	for (i = 0; i <= src->curframe; i++) {
		dst = dst_state->frame[i];
		if (!dst) {
			dst = kzalloc_obj(*dst, BPF_VERIFIER_GFP);
			if (!dst)
				return -ENOMEM;
			dst_state->frame[i] = dst;
		}
		err = copy_func_state(dst, src->frame[i]);
		if (err)
			return err;
	}
	bpf_charge_state(env, dst_state);
	return 0;
}

/*
 * A check failed, so the insn is unproven in this state. The program is not rejected: a later
 * pass can prove the insn. This pass continues, to find the other unproven insns.
 */
static bool error_is_recoverable(int err)
{
	return err == -EPERM || err == -EACCES || err == -EINVAL;
}

static struct bpf_verifier_state *push_stack(struct bpf_verifier_env *env,
					     int insn_idx, int prev_insn_idx,
					     bool speculative)
{
	struct bpf_verifier_state *cur = env->cur_state;
	struct bpf_verifier_stack_elem *elem;
	int err;

	elem = kzalloc_obj(struct bpf_verifier_stack_elem, BPF_VERIFIER_GFP);
	if (!elem)
		return ERR_PTR(-ENOMEM);

	elem->insn_idx = insn_idx;
	elem->prev_insn_idx = prev_insn_idx;
	elem->next = env->head;
	env->head = elem;
	err = bpf_copy_verifier_state(env, &elem->st, cur) ?: bpf_check_limits(env);
	if (err)
		return ERR_PTR(err);
	elem->st.speculative |= speculative;
	return &elem->st;
}

static const char *reg_arg_name(struct bpf_verifier_env *env, argno_t argno)
{
	char *buf = env->tmp_arg_name;
	int len = sizeof(env->tmp_arg_name);
	int arg, regno = reg_from_argno(argno);

	if (regno >= 0) {
		snprintf(buf, len, "R%d", regno);
	} else {
		arg = arg_from_argno(argno);
		snprintf(buf, len, "*(R11-%u)", (arg - MAX_BPF_FUNC_REG_ARGS) * BPF_REG_SIZE);
	}

	return buf;
}

static const int caller_saved[CALLER_SAVED_REGS] = {
	BPF_REG_0, BPF_REG_1, BPF_REG_2, BPF_REG_3, BPF_REG_4, BPF_REG_5
};

static void bpf_diag_record_caller_saved(struct bpf_verifier_env *env,
					 struct bpf_reg_state *regs)
{
	int i;

	for (i = 1; i < CALLER_SAVED_REGS; i++) {
		bpf_diag_record_scrub(env, &regs[caller_saved[i]],
				      BPF_DIAG_MOD_CALLER_SAVED);
	}
}

static void scalar_step_reset(struct scalar *s)
{
	s->base = 0;
	s->step = 1;
}

static void scalar_step_add(struct scalar *dst, const struct scalar *a, const struct scalar *b)
{
	s64 amount, tmp;
	u16 step;

	if (tnum_is_const(a->var_off) && !tnum_is_const(b->var_off))
		swap(a, b);
	/* b is d + k * step. A constant has no step. */
	amount = tnum_is_const(b->var_off) ? b->var_off.value : b->base;
	step = tnum_is_const(b->var_off) ? a->step : gcd(a->step, b->step);

	/*
	 * Let x be a possible signed value of the register,
	 * d = amount, s = step, and b = a->base mod s.
	 * Then x mod s = b, with s > 0 and 0 <= b < s.
	 * If the addition causes signed underflow, the resulting value
	 * is x + d + 2**64.
	 *
	 * Taking the result modulo s and substituting x mod s = b gives:
	 *   (x + d + 2**64) mod s = (b + d + (2**64 mod s)) mod s      (1)
	 * Keeping the step s and updating the base to (b + d) mod s
	 * requires (1) to equal (b + d) mod s, which holds if and only
	 * if 2**64 mod s = 0.
	 * Signed overflow subtracts 2**64 and has the same requirement.
	 *
	 * Conservatively reset the stride if either wrap is possible.
	 */
	if (step == 1 || check_add_overflow(cnum64_smin(a->r64), cnum64_smin(b->r64), &tmp) ||
	    check_add_overflow(cnum64_smax(a->r64), cnum64_smax(b->r64), &tmp)) {
		scalar_step_reset(dst);
		return;
	}

	dst->base = (a->base + imod(amount, step)) % step;
	dst->step = step;
}

/*
 * dst = a + b in each of the four parts. @dst can be @a or @b.
 * The sum of reduced scalars is not always reduced: the caller calls scalar_bounds_sync().
 */
void scalar_add(struct scalar *dst, const struct scalar *a, const struct scalar *b)
{
	scalar_step_add(dst, a, b);
	dst->r32 = cnum32_add(a->r32, b->r32);
	dst->r64 = cnum64_add(a->r64, b->r64);
	dst->var_off = tnum_add(a->var_off, b->var_off);
}

/* The step of @dst * @amount. The ranges are those before the product. */
void scalar_step_scale(struct scalar *dst, s64 amount)
{
	u64 factor = amount < 0 ? -(u64)amount : amount;
	u16 step;
	s64 tmp;

	/*
	 * Using the same notation as scalar_step_add(), with d > 0,
	 * the scaled value satisfies (x * d) mod (s * d) = b * d.
	 * If the multiplication wraps, its signed result can be represented
	 * as x * d - n * 2**64 for some nonzero integer n.
	 *
	 * Taking the result modulo s * d gives:
	 *   (x * d - n * 2**64) mod (s * d) =
	 *   (b * d - (n * 2**64 mod (s * d))) mod (s * d)              (1)
	 * Updating dst->base to b * d and dst->step to s * d
	 * requires (1) to equal b * d, which holds if and only if
	 * n * 2**64 mod (s * d) = 0.
	 *
	 * Conservatively reset the stride if a wrap is possible.
	 */
	if (amount == 0 || check_mul_overflow(dst->step, factor, &step) ||
	    check_mul_overflow(cnum64_smin(dst->r64), amount, &tmp) ||
	    check_mul_overflow(cnum64_smax(dst->r64), amount, &tmp)) {
		scalar_step_reset(dst);
		return;
	}
	/*
	 * The above established that `step = dst->step * |amount|`
	 * does not overflow. For d < 0 the same holds modulo s * -d.
	 */
	dst->base = imod(dst->base * amount, step);
	dst->step = step;
}

/*
 * Let x be a possible signed value of the register,
 * s = reg->step, and b = reg->base.
 * Then x mod s = b, with s > 0 and 0 <= b < s.
 * Truncating to N bits and then zero- or sign-extending x
 * is equivalent to computing x + k * 2**N for some integer k.
 * For example, sign-extending the low 8 bits of x = 255 can
 * be expressed as 255 - 2**8 = -1.
 *
 * Taking the result modulo s and substituting x mod s = b gives:
 *   (x + k * 2**N) mod s = (b + (k * 2**N mod s)) mod s
 * Keeping reg->base = b and reg->step = s requires this to equal b,
 * which holds if and only if k * 2**N mod s = 0.
 * Continuing the example with s = 3 and b = 0, we have 255 mod 3 = 0,
 * but (-1) mod 3 = 2, so the original base and step no longer hold.
 *
 * Conservatively reset the stride unless all possible values fit in
 * the range where the conversion leaves them unchanged.
 * Call before updating the register's bounds. Requires 0 < bits < 64.
 */
static void scalar_step_check_unsigned(struct scalar *s, u32 bits)
{
	if (cnum64_umax(s->r64) >= (1ULL << bits))
		scalar_step_reset(s);
}

/* Nothing is known about the value, or about the variable part of the offset of a pointer. */
void scalar_set_unknown(struct scalar *s)
{
	s->var_off = tnum_unknown;
	s->r64 = CNUM64_UNBOUNDED;
	s->r32 = CNUM32_UNBOUNDED;
	scalar_step_reset(s);
}

void scalar_set_const(struct scalar *s, u64 imm)
{
	s->var_off = tnum_const(imm);
	s->r64 = cnum64_const(imm);
	s->r32 = cnum32_const(imm);
	scalar_step_reset(s);
}

/* Mark the unknown part of a register (variable offset or scalar value) as
 * known to have the value @imm.
 */
static void __mark_reg_known(struct bpf_reg_state *reg, u64 imm)
{
	/* Clear union(map_ptr, range) */
	memset(&reg->raw, 0, sizeof(reg->raw));
	reg->id = 0;
	reg->parent_id = 0;
	reg->map_uid = 0;
	scalar_set_const(scalar_of(reg), imm);
}

void bpf_mark_reg_known_scalar(struct bpf_reg_state *reg, u64 imm)
{
	__mark_reg_known(reg, imm);
	reg->type = SCALAR_VALUE;
}

static void __mark_scalar32_known(struct scalar *s, u64 imm)
{
	s->var_off = tnum_const_subreg(s->var_off, imm);
	s->r32 = cnum32_const(imm);
}

/* Mark the 'variable offset' part of a register as zero.  This should be
 * used only on registers holding a pointer type.
 */
static void __mark_reg_known_zero(struct bpf_reg_state *reg)
{
	__mark_reg_known(reg, 0);
}

static void __mark_reg_const_zero(struct bpf_reg_state *reg)
{
	__mark_reg_known(reg, 0);
	reg->type = SCALAR_VALUE;
}

static void mark_reg_known_zero(struct bpf_verifier_env *env,
				struct bpf_reg_state *regs, u32 regno)
{
	__mark_reg_known_zero(regs + regno);
}

static void __mark_dynptr_reg(struct bpf_reg_state *reg, enum bpf_dynptr_type type,
			      bool first_slot, int id, int parent_id)
{
	/* reg->type has no meaning for STACK_DYNPTR, but when we set reg for
	 * callback arguments, it does need to be CONST_PTR_TO_DYNPTR, so simply
	 * set it unconditionally as it is ignored for STACK_DYNPTR anyway.
	 */
	__mark_reg_known_zero(reg);
	reg->type = CONST_PTR_TO_DYNPTR;
	/* Give each dynptr a unique id to uniquely associate slices to it. */
	reg->id = id;
	reg->parent_id = parent_id;
	reg->dynptr.type = type;
	reg->dynptr.first_slot = first_slot;
}

/*
 * Refine the return type of the bpf_map_lookup_elem() for special map types:
 * map-in-map, xskmap, sockmap and sockhash.
 */
static void refine_map_lookup_value(struct bpf_reg_state *reg)
{
	enum bpf_type_flag maybe_null = reg->type & PTR_MAYBE_NULL;
	const struct bpf_map *map = reg->map_ptr;

	if (map->inner_map_meta) {
		reg->type = CONST_PTR_TO_MAP | maybe_null;
		reg->map_ptr = map->inner_map_meta;
		/*
		 * transfer reg's id which is unique for every map_lookup_elem
		 * as UID of the inner map.
		 */
		reg->map_uid = reg->id;
	} else if (map->map_type == BPF_MAP_TYPE_XSKMAP) {
		reg->type = PTR_TO_XDP_SOCK | maybe_null;
		reg->map_uid = 0;
	} else if (map->map_type == BPF_MAP_TYPE_SOCKMAP ||
		   map->map_type == BPF_MAP_TYPE_SOCKHASH) {
		reg->type = PTR_TO_SOCKET | maybe_null;
		reg->map_uid = 0;
	}
}

static void mark_ptr_not_null_reg(struct bpf_reg_state *reg)
{
	reg->type &= ~PTR_MAYBE_NULL;
}

static void mark_reg_graph_node(struct bpf_reg_state *regs, u32 regno,
				struct btf_field_graph_root *ds_head)
{
	__mark_reg_known(&regs[regno], ds_head->node_offset);
	regs[regno].type = PTR_TO_BTF_ID | MEM_ALLOC;
	regs[regno].btf = ds_head->btf;
	regs[regno].btf_id = ds_head->value_btf_id;
}

static bool reg_is_pkt_pointer(const struct bpf_reg_state *reg)
{
	return type_is_pkt_pointer(reg->type);
}

static bool reg_is_pkt_pointer_any(const struct bpf_reg_state *reg)
{
	return reg_is_pkt_pointer(reg) ||
	       reg->type == PTR_TO_PACKET_END;
}

static bool reg_is_dynptr_slice_pkt(const struct bpf_reg_state *reg)
{
	return base_type(reg->type) == PTR_TO_MEM &&
	       (reg->type &
		(DYNPTR_TYPE_SKB | DYNPTR_TYPE_XDP | DYNPTR_TYPE_SKB_META));
}

/* Unmodified PTR_TO_PACKET[_META,_END] register from ctx access. */
static bool reg_is_init_pkt_pointer(const struct bpf_reg_state *reg,
				    enum bpf_reg_type which)
{
	/* The register can already have a range from prior markings.
	 * This is fine as long as it hasn't been advanced from its
	 * origin.
	 */
	return reg->type == which &&
	       reg->id == 0 &&
	       tnum_equals_const(reg->var_off, 0);
}

static void __mark_scalar32_unbounded(struct scalar *s)
{
	s->r32 = CNUM32_UNBOUNDED;
}

static void __mark_scalar64_unbounded(struct scalar *s)
{
	s->r64 = CNUM64_UNBOUNDED;
}

/* Reset the min/max bounds */
static void __mark_scalar_unbounded(struct scalar *s)
{
	__mark_scalar64_unbounded(s);
	__mark_scalar32_unbounded(s);
}

static void reset_scalar64_and_tnum(struct scalar *s)
{
	__mark_scalar64_unbounded(s);
	s->var_off = tnum_unknown;
}

static void reset_scalar32_and_tnum(struct scalar *s)
{
	__mark_scalar32_unbounded(s);
	s->var_off = tnum_unknown;
}

static struct cnum32 cnum32_from_tnum(struct tnum tnum)
{
	tnum = tnum_subreg(tnum);
	if ((tnum.mask & S32_MIN) || (tnum.value & S32_MIN))
		/* min signed is max(sign bit) | min(other bits) */
		/* max signed is min(sign bit) | max(other bits) */
		return cnum32_from_srange(tnum.value | (tnum.mask & S32_MIN),
					  tnum.value | (tnum.mask & S32_MAX));
	else
		return cnum32_from_urange(tnum.value, (tnum.value | tnum.mask));
}

static struct cnum64 cnum64_from_tnum(struct tnum tnum)
{
	if ((tnum.mask & S64_MIN) || (tnum.value & S64_MIN))
		/* min signed is max(sign bit) | min(other bits) */
		/* max signed is min(sign bit) | max(other bits) */
		return cnum64_from_srange(tnum.value | (tnum.mask & S64_MIN),
					  tnum.value | (tnum.mask & S64_MAX));
	else
		return cnum64_from_urange(tnum.value, (tnum.value | tnum.mask));
}

static void __update_scalar32_bounds(struct scalar *s)
{
	cnum32_intersect_with(&s->r32, cnum32_from_tnum(s->var_off));
}

static void __update_scalar64_bounds(struct scalar *s)
{
	u64 tnum_next, tmax;
	bool umin_in_tnum;

	cnum64_intersect_with(&s->r64, cnum64_from_tnum(s->var_off));

	/* Check if u64 and tnum overlap in a single value */
	tnum_next = tnum_step(s->var_off, cnum64_umin(s->r64));
	umin_in_tnum = (cnum64_umin(s->r64) & ~s->var_off.mask) == s->var_off.value;
	tmax = s->var_off.value | s->var_off.mask;
	if (umin_in_tnum && tnum_next > cnum64_umax(s->r64)) {
		/* The u64 range and the tnum only overlap in umin.
		 * u64:  ---[xxxxxx]-----
		 * tnum: --xx----------x-
		 */
		scalar_set_const(s, cnum64_umin(s->r64));
	} else if (!umin_in_tnum && tnum_next == tmax) {
		/* The u64 range and the tnum only overlap in the maximum value
		 * represented by the tnum, called tmax.
		 * u64:  ---[xxxxxx]-----
		 * tnum: xx-----x--------
		 */
		scalar_set_const(s, tmax);
	} else if (!umin_in_tnum && tnum_next <= cnum64_umax(s->r64) &&
		   tnum_step(s->var_off, tnum_next) > cnum64_umax(s->r64)) {
		/* The u64 range and the tnum only overlap in between umin
		 * (excluded) and umax.
		 * u64:  ---[xxxxxx]-----
		 * tnum: xx----x-------x-
		 */
		scalar_set_const(s, tnum_next);
	}
}

static void __update_scalar_bounds(struct scalar *s)
{
	__update_scalar32_bounds(s);
	__update_scalar64_bounds(s);
}

static void deduce_bounds_32_from_64(struct scalar *s)
{
	cnum32_intersect_with(&s->r32, cnum32_from_cnum64(s->r64));
}

static void deduce_bounds_64_from_32(struct scalar *s)
{
	s->r64 = cnum64_cnum32_intersect(s->r64, s->r32);
}

static void __scalar_deduce_bounds(struct scalar *s)
{
	deduce_bounds_32_from_64(s);
	deduce_bounds_64_from_32(s);
}

/* Attempts to improve var_off based on unsigned min/max information */
static void __scalar_bound_offset(struct scalar *s)
{
	struct tnum var64_off = tnum_intersect(s->var_off,
					       tnum_range(cnum64_umin(s->r64),
							  cnum64_umax(s->r64)));
	struct tnum var32_off = tnum_intersect(tnum_subreg(var64_off),
					       tnum_range(cnum32_umin(s->r32),
							  cnum32_umax(s->r32)));
	u32 trailing_zero_bits;
	u16 base = s->base;
	u16 step = s->step;

	s->var_off = tnum_or(tnum_clear_subreg(var64_off), var32_off);

	if (base == 0)
		trailing_zero_bits = count_trailing_zeros(step);
	else
		trailing_zero_bits = min(count_trailing_zeros(base),
					 count_trailing_zeros(step));
	s->var_off = tnum_and(s->var_off, tnum_const(~0ULL << trailing_zero_bits));
}

static void __update_bounds_from_step(struct scalar *s)
{
	s->r64 = cnum64_intersect_linear(s->r64, s->base, s->step);
	deduce_bounds_32_from_64(s);
}

static bool range_bounds_violation(const struct scalar *s);

void scalar_bounds_sync(struct scalar *s)
{
	/* If the input reg_state is invalid, we can exit early */
	if (range_bounds_violation(s))
		return;
	/* We might have learned new bounds from the var_off. */
	__update_scalar_bounds(s);
	/* We might have learned something about the sign bit. */
	__scalar_deduce_bounds(s);
	__scalar_deduce_bounds(s);
	/* We might have learned some bits from the bounds. */
	__scalar_bound_offset(s);
	/* Intersecting with the old var_off might have improved our bounds
	 * slightly, e.g. if umax was 0x7f...f and var_off was (0; 0xf...fc),
	 * then new var_off is (0; 0x7f...fc) which improves our umax.
	 */
	__update_scalar_bounds(s);
	/*
	 * Both tnum and base+step define a sequence of points,
	 * potentially w/o intersection, or intersecting after N
	 * tnum_step()'s, where N can be large. On the other hand,
	 * step+base *must* be in sync with r64 in order for
	 * array traversal logic starting at reg_smin() to be sound.
	 * Hence, place this as a final step in the scalar_bounds_sync().
	 */
	__update_bounds_from_step(s);
}

static void reg_bounds_sync(struct bpf_reg_state *reg)
{
	scalar_bounds_sync(scalar_of(reg));
}

static bool const_tnum_range_mismatch(const struct scalar *s)
{
	if (!tnum_is_const(s->var_off))
		return false;

	return !cnum64_is_const(s->r64) || s->r64.base != s->var_off.value;
}

static bool const_tnum_range_mismatch_32(const struct scalar *s)
{
	if (!tnum_subreg_is_const(s->var_off))
		return false;

	return !cnum32_is_const(s->r32) || s->r32.base != tnum_subreg(s->var_off).value;
}

static bool range_bounds_violation(const struct scalar *s)
{
	return cnum32_is_empty(s->r32) || cnum64_is_empty(s->r64);
}

/* Do @t and [min, max] overlap: is a member of @t in the range? */
static bool tnum_overlaps_urange(struct tnum t, u64 min, u64 max)
{
	u64 tnum_next = tnum_step(t, min);

	return (min & ~t.mask) == t.value || (tnum_next > min && tnum_next <= max);
}

/* The same for the cnum [@base, @base + @size]. It wraps around at @ut_max. */
static bool tnum_overlaps_cnum(struct tnum t, u64 base, u64 size, u64 ut_max)
{
	u64 end = (base + size) & ut_max;

	if (base <= end)
		return tnum_overlaps_urange(t, base, end);
	return tnum_overlaps_urange(t, base, ut_max) || tnum_overlaps_urange(t, 0, end);
}

/*
 * A range and var_off don't overlap. reg_bounds_sync() compares var_off with umin and umax: it
 * doesn't see that [-2, 1], which crosses 0, has no member with 5 in its low three bits.
 */
static bool scalar_is_empty(const struct scalar *s)
{
	return range_bounds_violation(s) ||
	       !tnum_overlaps_cnum(s->var_off, s->r64.base, s->r64.size, U64_MAX) ||
	       !tnum_overlaps_cnum(tnum_subreg(s->var_off), s->r32.base, s->r32.size,
				   U32_MAX);
}

static bool reg_is_empty(const struct bpf_reg_state *reg)
{
	return scalar_is_empty(scalar_of(reg));
}

/*
 * var_off, r64, r32 and the line base + step * k are a product that reg_bounds_sync() doesn't
 * reduce to the end. The verifier can take an infeasible path with a register that has no value
 * while each part looks sane, and a later insn finds it out. That is not a verifier bug: no WARN,
 * a line in the log, the ranges are forgotten. A malformed base or step is a bug.
 */
static int reg_bounds_sanity_check(struct bpf_verifier_env *env,
				   struct bpf_reg_state *reg, const char *ctx)
{
	struct scalar *s = scalar_of(reg);
	const char *msg;

	if (range_bounds_violation(s)) {
		msg = "range bounds violation";
		goto out;
	}

	if (const_tnum_range_mismatch(s)) {
		msg = "const tnum out of sync with range bounds";
		goto out;
	}

	if (const_tnum_range_mismatch_32(s)) {
		msg = "const subreg tnum out of sync with range bounds";
		goto out;
	}

	if (verifier_bug_if(reg->step == 0 || reg->base >= reg->step, env, "%s", ctx)) {
		msg = "invalid base/step";
		goto out;
	}

	return 0;
out:
	if (env->test_reg_invariants)
		bpf_note_bug(env);
	verbose(env, "REG INVARIANTS VIOLATION (%s): %s r64={.base=%#llx, .size=%#llx} "
		"r32={.base=%#x, .size=%#x} var_off=(%#llx, %#llx) step=%u+%u\n",
		ctx, msg,
		reg->r64.base, reg->r64.size,
		reg->r32.base, reg->r32.size,
		reg->var_off.value, reg->var_off.mask,
		reg->base, reg->step);
	if (env->test_reg_invariants)
		return -EFAULT;
	env->cur_state->infeasible = true;
	__mark_scalar_unbounded(s);
	scalar_step_reset(s);
	return 0;
}

/* Mark a register as having a completely unknown (scalar) value. */
void bpf_mark_reg_unknown(struct bpf_reg_state *reg)
{
	memset(reg, 0, sizeof(*reg));
	reg->type = SCALAR_VALUE;
	scalar_set_unknown(scalar_of(reg));
}

static void mark_reg_unknown(struct bpf_verifier_env *env,
			     struct bpf_reg_state *regs, u32 regno)
{
	bpf_mark_reg_unknown(regs + regno);
}

static int __mark_reg_s32_range(struct bpf_verifier_env *env,
				struct bpf_reg_state *regs,
				u32 regno,
				s32 s32_min,
				s32 s32_max)
{
	struct bpf_reg_state *reg = regs + regno;

	reg_set_srange32(reg,
			 max_t(s32, reg_s32_min(reg), s32_min),
			 min_t(s32, reg_s32_max(reg), s32_max));
	reg_set_srange64(reg,
			 max_t(s64, reg_smin(reg), s32_min),
			 min_t(s64, reg_smax(reg), s32_max));

	reg_bounds_sync(reg);

	return reg_bounds_sanity_check(env, reg, "s32_range");
}

void bpf_mark_reg_not_init(const struct bpf_verifier_env *env,
			   struct bpf_reg_state *reg)
{
	bpf_mark_reg_unknown(reg);
	reg->type = NOT_INIT;
}

static int mark_btf_ld_reg(struct bpf_verifier_env *env,
			   struct bpf_reg_state *regs, u32 regno,
			   enum bpf_reg_type reg_type,
			   struct btf *btf, u32 btf_id,
			   enum bpf_type_flag flag)
{
	switch (reg_type) {
	case SCALAR_VALUE:
		mark_reg_unknown(env, regs, regno);
		return 0;
	case PTR_TO_BTF_ID:
		mark_reg_known_zero(env, regs, regno);
		regs[regno].type = PTR_TO_BTF_ID | flag;
		regs[regno].btf = btf;
		regs[regno].btf_id = btf_id;
		if (type_may_be_null(flag))
			regs[regno].id = bpf_new_id(env);
		return 0;
	case PTR_TO_MEM:
		mark_reg_known_zero(env, regs, regno);
		regs[regno].type = PTR_TO_MEM | flag;
		regs[regno].mem_size = 0;
		return 0;
	default:
		verifier_bug(env, "unexpected reg_type %d in %s\n", reg_type, __func__);
		return -EFAULT;
	}
}

static void init_reg_state(struct bpf_verifier_env *env,
			   struct bpf_func_state *state)
{
	struct bpf_reg_state *regs = state->regs;
	int i;

	for (i = 0; i < MAX_BPF_REG; i++) {
		bpf_mark_reg_not_init(env, &regs[i]);
	}

	/* frame pointer */
	regs[BPF_REG_FP].type = PTR_TO_STACK;
	mark_reg_known_zero(env, regs, BPF_REG_FP);
	regs[BPF_REG_FP].frameno = state->frameno;
}

static struct bpf_retval_range retval_range(s32 minval, s32 maxval)
{
	/*
	 * return_32bit is set to false by default and set explicitly
	 * by the caller when necessary.
	 */
	return (struct bpf_retval_range){ minval, maxval, false };
}

static void init_func_state(struct bpf_verifier_env *env,
			    struct bpf_func_state *state,
			    int callsite, int frameno, int subprogno)
{
	state->callsite = callsite;
	state->frameno = frameno;
	bpf_diag_init_frame(env, state);
	state->subprogno = subprogno;
	state->callback_ret_range = retval_range(0, 0);
	init_reg_state(env, state);
	mark_verifier_state_scratched(env);
}

/* Similar to push_stack(), but for async callbacks */
static struct bpf_verifier_state *push_async_cb(struct bpf_verifier_env *env,
						int insn_idx, int prev_insn_idx,
						int subprog, bool is_sleepable)
{
	struct bpf_verifier_stack_elem *elem;
	struct bpf_func_state *frame;

	elem = kzalloc_obj(struct bpf_verifier_stack_elem, BPF_VERIFIER_GFP);
	if (!elem)
		return ERR_PTR(-ENOMEM);

	elem->insn_idx = insn_idx;
	elem->prev_insn_idx = prev_insn_idx;
	elem->next = env->head;
	env->head = elem;
	/* Unlike push_stack() do not bpf_copy_verifier_state().
	 * The caller state doesn't matter.
	 * This is async callback. It starts in a fresh stack.
	 * Initialize it similar to do_check_common().
	 */
	elem->st.in_sleepable = is_sleepable;
	elem->st.suspect_loops = env->cur_state->suspect_loops;
	frame = kzalloc_obj(*frame, BPF_VERIFIER_GFP);
	if (!frame)
		return ERR_PTR(-ENOMEM);
	init_func_state(env, frame,
			BPF_MAIN_FUNC /* callsite */,
			0 /* frameno within this callchain */,
			subprog /* subprog number within this prog */);
	elem->st.frame[0] = frame;
	return &elem->st;
}

/* Find subprogram that contains instruction at 'off' */
struct bpf_subprog_info *bpf_find_containing_subprog(struct bpf_verifier_env *env, int off)
{
	struct bpf_subprog_info *vals = env->subprog_info;
	int l, r, m;

	if (off >= env->prog->len || off < 0 || env->subprog_cnt == 0)
		return NULL;

	l = 0;
	r = env->subprog_cnt - 1;
	while (l < r) {
		m = l + (r - l + 1) / 2;
		if (vals[m].start <= off)
			l = m;
		else
			r = m - 1;
	}
	return &vals[l];
}

/* Find subprogram that starts exactly at 'off' */
int bpf_find_subprog(struct bpf_verifier_env *env, int off)
{
	struct bpf_subprog_info *p;

	p = bpf_find_containing_subprog(env, off);
	if (!p || p->start != off)
		return -ENOENT;
	return p - env->subprog_info;
}

static int add_subprog(struct bpf_verifier_env *env, unsigned long *starts, int off)
{
	if (off >= env->prog->len || off < 0) {
		verbose(env, "call to invalid destination\n");
		return -EINVAL;
	}
	__set_bit(off, starts);
	return 0;
}

static int bpf_find_exception_callback_insn_off(struct bpf_verifier_env *env)
{
	struct bpf_prog_aux *aux = env->prog->aux;
	struct btf *btf = aux->btf;
	const struct btf_type *t;
	u32 main_btf_id, id;
	const char *name;
	int ret, i;

	/* Non-zero func_info_cnt implies valid btf */
	if (!aux->func_info_cnt)
		return 0;
	main_btf_id = aux->func_info[0].type_id;

	t = btf_type_by_id(btf, main_btf_id);
	if (!t) {
		verbose(env, "invalid btf id for main subprog in func_info\n");
		return -EINVAL;
	}

	name = btf_find_decl_tag_value(btf, t, -1, "exception_callback:");
	if (IS_ERR(name)) {
		ret = PTR_ERR(name);
		/* If there is no tag present, there is no exception callback */
		if (ret == -ENOENT)
			ret = 0;
		else if (ret == -EEXIST)
			verbose(env, "multiple exception callback tags for main subprog\n");
		return ret;
	}

	ret = btf_find_by_name_kind(btf, name, BTF_KIND_FUNC);
	if (ret < 0) {
		verbose(env, "exception callback '%s' could not be found in BTF\n", name);
		return ret;
	}
	id = ret;
	t = btf_type_by_id(btf, id);
	if (btf_func_linkage(t) != BTF_FUNC_GLOBAL) {
		verbose(env, "exception callback '%s' must have global linkage\n", name);
		return -EINVAL;
	}
	ret = 0;
	for (i = 0; i < aux->func_info_cnt; i++) {
		if (aux->func_info[i].type_id != id)
			continue;
		ret = aux->func_info[i].insn_off;
		/* Further func_info and subprog checks will also happen
		 * later, so assume this is the right insn_off for now.
		 */
		if (!ret) {
			verbose(env, "invalid exception callback insn_off in func_info: 0\n");
			ret = -EINVAL;
		}
	}
	if (!ret) {
		verbose(env, "exception callback type id not found in func_info\n");
		ret = -EINVAL;
	}
	return ret;
}

struct bpf_kfunc_btf {
	struct btf *btf;
	struct module *module;
};

struct bpf_kfunc_btf_tab {
	struct bpf_kfunc_btf *descs;
	u32 nr_descs;
};

/* The key of env->kfunc_index. The BTF of a module has func_id 0. */
static u64 kfunc_key(u32 func_id, u16 offset, bool specialized)
{
	return func_id | (u64)offset << 32 | (u64)specialized << 48;
}

static struct bpf_kfunc_desc *
find_kfunc_desc(struct bpf_verifier_env *env, u32 func_id, u16 offset)
{
	int i = bpf_index_find(&env->kfunc_index, kfunc_key(func_id, offset, false));

	return func_id && i >= 0 ? &env->prog->aux->kfunc_tab->descs[i] : NULL;
}

int bpf_get_kfunc_addr(const struct bpf_prog *prog, u32 func_id,
		       u16 desc_idx, u8 **func_addr)
{
	struct bpf_kfunc_desc_tab *tab;
	const struct bpf_kfunc_desc *desc;

	tab = prog->aux->kfunc_tab;
	if (desc_idx >= tab->nr_descs)
		return -EFAULT;
	desc = &tab->descs[desc_idx];
	if (desc->func_id != func_id)
		return -EFAULT;

	*func_addr = (u8 *)desc->addr;
	return 0;
}

#define BPF_FD_SLOT_BTF	1UL

static void fd_slot_set_map(struct bpf_fd_array *slot, struct bpf_map *map)
{
	slot->val = (unsigned long)map;
}

static void fd_slot_set_btf(struct bpf_fd_array *slot, struct btf *btf)
{
	slot->val = (unsigned long)btf | BPF_FD_SLOT_BTF;
}

static struct bpf_map *fd_slot_map(struct bpf_fd_array slot)
{
	if (slot.val & BPF_FD_SLOT_BTF)
		return NULL;
	return (struct bpf_map *)slot.val;
}

static struct btf *fd_slot_btf(struct bpf_fd_array slot)
{
	if (!(slot.val & BPF_FD_SLOT_BTF))
		return NULL;
	return (struct btf *)(slot.val & ~BPF_FD_SLOT_BTF);
}

static struct btf *
fd_array_get_btf_continuous(struct bpf_verifier_env *env, u32 idx)
{
	struct btf *btf;

	if (idx >= env->fd_array_cnt) {
		verbose(env, "kfunc fd_idx %u out of bounds, fd_array_cnt %u\n",
			idx, env->fd_array_cnt);
		return ERR_PTR(-EINVAL);
	}
	btf = fd_slot_btf(env->fd_array[idx]);
	if (!btf) {
		verbose(env, "kfunc fd_idx %u is not a module BTF\n", idx);
		return ERR_PTR(-EINVAL);
	}
	btf_get(btf);
	return btf;
}

static struct btf *
fd_array_get_btf_sparse(struct bpf_verifier_env *env, u32 idx)
{
	struct btf *btf;
	int btf_fd;

	if (copy_from_bpfptr_offset(&btf_fd, env->fd_array_raw,
				    (size_t)idx * sizeof(btf_fd), sizeof(btf_fd)))
		return ERR_PTR(-EFAULT);
	btf = btf_get_by_fd(btf_fd);
	if (IS_ERR(btf)) {
		verbose(env, "invalid module BTF fd specified\n");
		return btf;
	}
	return btf;
}

static struct btf *fd_array_get_btf(struct bpf_verifier_env *env, u32 idx)
{
	if (env->signature) {
		verbose(env, "signed program cannot bind any BTF\n");
		return ERR_PTR(-EACCES);
	}
	if (env->fd_array)
		return fd_array_get_btf_continuous(env, idx);
	if (!bpfptr_is_null(env->fd_array_raw))
		return fd_array_get_btf_sparse(env, idx);

	verbose(env, "kfunc offset > 0 without fd_array is invalid\n");
	return ERR_PTR(-EPROTO);
}

static struct btf *__find_kfunc_desc_btf(struct bpf_verifier_env *env,
					 s16 offset)
{
	struct bpf_kfunc_btf_tab *tab = env->prog->aux->kfunc_btf_tab;
	int i = bpf_index_find(&env->kfunc_index, kfunc_key(0, offset, false));
	struct bpf_kfunc_btf *b;
	struct module *mod;
	struct btf *btf;

	if (i >= 0)
		return tab->descs[i].btf;

	b = bpf_table_next(tab->descs, tab->nr_descs);
	if (!b)
		return ERR_PTR(-ENOMEM);

	btf = fd_array_get_btf(env, offset);
	if (IS_ERR(btf))
		return btf;
	if (!btf_is_module(btf)) {
		verbose(env, "BTF fd for kfunc is not a module BTF\n");
		btf_put(btf);
		return ERR_PTR(-EINVAL);
	}

	mod = btf_try_get_module(btf);
	if (!mod) {
		btf_put(btf);
		return ERR_PTR(-ENXIO);
	}

	b->btf = btf;
	b->module = mod;
	if (bpf_index_add(&env->kfunc_index, kfunc_key(0, offset, false), tab->nr_descs++))
		return ERR_PTR(-ENOMEM);
	return btf;
}

void bpf_free_kfunc_btf_tab(struct bpf_kfunc_btf_tab *tab)
{
	if (!tab)
		return;

	while (tab->nr_descs--) {
		module_put(tab->descs[tab->nr_descs].module);
		btf_put(tab->descs[tab->nr_descs].btf);
	}
	kvfree(tab->descs);
	kfree(tab);
}

static struct btf *find_kfunc_desc_btf(struct bpf_verifier_env *env, s16 offset)
{
	if (offset) {
		if (offset < 0) {
			/* In the future, this can be allowed to increase limit
			 * of fd index into fd_array, interpreted as u16.
			 */
			verbose(env, "negative offset disallowed for kernel module function call\n");
			return ERR_PTR(-EINVAL);
		}

		return __find_kfunc_desc_btf(env, offset);
	}
	return btf_vmlinux ?: ERR_PTR(-ENOENT);
}

static struct btf *find_kfunc_desc_btf_cached(struct bpf_verifier_env *env, s16 offset)
{
	int i = bpf_index_find(&env->kfunc_index, kfunc_key(0, offset, false));

	if (!offset)
		return btf_vmlinux ?: ERR_PTR(-ENOENT);
	if (offset < 0)
		return ERR_PTR(-EINVAL);

	return i >= 0 ? env->prog->aux->kfunc_btf_tab->descs[i].btf : ERR_PTR(-ENOENT);
}

#define KF_IMPL_SUFFIX "_impl"

static const struct btf_type *find_kfunc_impl_proto(struct bpf_verifier_log *log,
						    struct btf *btf,
						    const char *func_name)
{
	const struct btf_type *func;
	char buf[KSYM_NAME_LEN];
	s32 impl_id;
	int len;

	len = snprintf(buf, sizeof(buf), "%s%s", func_name, KF_IMPL_SUFFIX);
	if (len < 0 || len >= sizeof(buf)) {
		bpf_log(log, "function name %s%s is too long\n",
			func_name, KF_IMPL_SUFFIX);
		return NULL;
	}

	impl_id = btf_find_by_name_kind(btf, buf, BTF_KIND_FUNC);
	if (impl_id <= 0) {
		bpf_log(log, "cannot find function %s in BTF\n", buf);
		return NULL;
	}

	func = btf_type_by_id(btf, impl_id);

	return btf_type_by_id(btf, func->type);
}

static int fetch_kfunc_meta(struct bpf_verifier_env *env,
			    s32 func_id,
			    s16 offset,
			    struct bpf_kfunc_meta *kfunc)
{
	const struct btf_type *func, *func_proto;
	const char *func_name;
	u32 *kfunc_flags;
	struct btf *btf;

	if (func_id <= 0) {
		verbose(env, "invalid kernel function btf_id %d\n", func_id);
		return -EINVAL;
	}

	btf = find_kfunc_desc_btf(env, offset);
	if (IS_ERR(btf)) {
		verbose(env, "failed to find BTF for kernel function\n");
		return PTR_ERR(btf);
	}

	/*
	 * Note that kfunc_flags may be NULL at this point, which
	 * means that we couldn't find func_id in any relevant
	 * kfunc_id_set. This most likely indicates an invalid kfunc
	 * call.  However we don't fail with an error here,
	 * and let the caller decide what to do with NULL kfunc->flags.
	 */
	kfunc_flags = btf_kfunc_flags(btf, func_id, env->prog);

	func = btf_type_by_id(btf, func_id);
	if (!func || !btf_type_is_func(func)) {
		verbose(env, "kernel btf_id %d is not a function\n", func_id);
		return -EINVAL;
	}

	func_name = btf_name_by_offset(btf, func->name_off);

	/*
	 * An actual prototype of a kfunc with KF_IMPLICIT_ARGS flag
	 * can be found through the counterpart _impl kfunc.
	 */
	if (kfunc_flags && (*kfunc_flags & KF_IMPLICIT_ARGS))
		func_proto = find_kfunc_impl_proto(&env->log, btf, func_name);
	else
		func_proto = btf_type_by_id(btf, func->type);

	if (!func_proto || !btf_type_is_func_proto(func_proto)) {
		verbose(env, "kernel function btf_id %d does not have a valid func_proto\n",
			func_id);
		return -EINVAL;
	}

	memset(kfunc, 0, sizeof(*kfunc));
	kfunc->btf = btf;
	kfunc->id = func_id;
	kfunc->name = func_name;
	kfunc->proto = func_proto;
	kfunc->flags = kfunc_flags;

	return 0;
}

static int gen_kfunc_arg_proto(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
			       const struct btf_func_model *fm, struct bpf_func_proto *proto);

int bpf_add_kfunc_call(struct bpf_verifier_env *env, u32 func_id, u16 offset)
{
	struct bpf_call_arg_meta meta;
	struct bpf_kfunc_btf_tab *btf_tab;
	struct btf_func_model func_model;
	struct bpf_kfunc_desc_tab *tab;
	struct bpf_prog_aux *prog_aux;
	struct bpf_kfunc_meta kfunc;
	struct bpf_kfunc_desc *desc;
	unsigned long addr;
	int err;

	prog_aux = env->prog->aux;
	tab = prog_aux->kfunc_tab;
	btf_tab = prog_aux->kfunc_btf_tab;
	if (!tab) {
		if (!btf_vmlinux) {
			verbose(env, "calling kernel function is not supported without CONFIG_DEBUG_INFO_BTF\n");
			return -ENOTSUPP;
		}

		if (!env->prog->jit_requested) {
			verbose(env, "JIT is required for calling kernel function\n");
			return -ENOTSUPP;
		}

		if (!bpf_jit_supports_kfunc_call()) {
			verbose(env, "JIT does not support calling kernel function\n");
			return -ENOTSUPP;
		}

		if (!env->prog->gpl_compatible) {
			verbose(env, "cannot call kernel function from non-GPL compatible program\n");
			return -EINVAL;
		}

		tab = kzalloc_obj(*tab, BPF_VERIFIER_GFP);
		if (!tab)
			return -ENOMEM;
		prog_aux->kfunc_tab = tab;
	}

	env->prog->jit_required = 1;

	/* func_id == 0 is always invalid, but instead of returning an error, be
	 * conservative and wait until the code elimination pass before returning
	 * error, so that invalid calls that get pruned out can be in BPF programs
	 * loaded from userspace.  It is also required that offset be untouched
	 * for such calls.
	 */
	if (!func_id && !offset)
		return 0;

	if (!btf_tab && offset) {
		btf_tab = kzalloc_obj(*btf_tab, BPF_VERIFIER_GFP);
		if (!btf_tab)
			return -ENOMEM;
		prog_aux->kfunc_btf_tab = btf_tab;
	}

	if (find_kfunc_desc(env, func_id, offset))
		return 0;

	err = fetch_kfunc_meta(env, func_id, offset, &kfunc);
	if (err)
		return err;

	addr = kallsyms_lookup_name(kfunc.name);
	if (!addr) {
		verbose(env, "cannot find address for kernel function %s\n", kfunc.name);
		return -EINVAL;
	}

	if (bpf_dev_bound_kfunc_id(func_id)) {
		err = bpf_dev_bound_kfunc_check(&env->log, prog_aux);
		if (err)
			return err;
	}

	err = btf_distill_func_proto(&env->log, kfunc.btf, kfunc.proto, kfunc.name, &func_model);
	if (err)
		return err;
	if (func_model.ret_size > 8) {
		if (kfunc.flags && (*kfunc.flags & KF_FASTCALL)) {
			verbose(env, "kfunc %s with >8-byte return is not supported with KF_FASTCALL\n",
				kfunc.name);
			return -EOPNOTSUPP;
		}
		if (!bpf_jit_supports_kfunc_ret_reg_pair()) {
			verbose(env, "kfunc %s with >8-byte return is not supported by JIT\n",
				kfunc.name);
			return -EOPNOTSUPP;
		}
	}

	memset(&meta, 0, sizeof(meta));
	meta.btf = kfunc.btf;
	meta.func_id = kfunc.id;
	meta.func_proto = kfunc.proto;
	meta.func_name = kfunc.name;
	meta.kfunc_flags = kfunc.flags ? *kfunc.flags : 0;

	desc = bpf_table_next(tab->descs, tab->nr_descs);
	if (!desc)
		return -ENOMEM;
	memset(desc, 0, sizeof(*desc));

	err = gen_kfunc_arg_proto(env, &meta, &func_model, &desc->proto);
	if (err)
		return err;

	desc->func_id = func_id;
	desc->offset = offset;
	desc->addr = addr;
	desc->func_model = func_model;
	return bpf_index_add(&env->kfunc_index, kfunc_key(func_id, offset, false), tab->nr_descs++);
}

static int add_subprogs(struct bpf_verifier_env *env)
{
	int i, cnt, ret, insn_cnt = env->prog->len, ex_cb_insn;
	unsigned long *starts __free(kvfree) = NULL;
	struct bpf_insn *insn = env->prog->insnsi;
	const char *operation, *suggestion;
	struct bpf_subprog_info *subprog;

	starts = kvcalloc(BITS_TO_LONGS(insn_cnt), sizeof(long), BPF_VERIFIER_GFP);
	if (!starts)
		return -ENOMEM;
	/* Add entry function. */
	__set_bit(0, starts);

	for (i = 0; i < insn_cnt; i++, insn++) {
		if (!bpf_pseudo_func(insn) && !bpf_pseudo_call(insn))
			continue;

		if (!env->bpf_capable) {
			if (bpf_pseudo_func(insn)) {
				operation = "BPF function reference";
				suggestion = "Load this program with the required capability, or avoid BPF function references in unprivileged programs.";
			} else {
				operation = "BPF-to-BPF function call";
				suggestion = "Load this program with the required capability, or avoid BPF-to-BPF function calls in unprivileged programs.";
			}
			verbose(env, "loading/calling other bpf or kernel functions are allowed for CAP_BPF and CAP_SYS_ADMIN\n");
			bpf_diag_policy(
				env, i, operation,
				"loading or calling other BPF functions requires CAP_BPF or CAP_SYS_ADMIN",
				suggestion);
			return -EPERM;
		}

		ret = add_subprog(env, starts, i + insn->imm + 1);
		if (ret < 0)
			return ret;
	}

	/*
	 * func_info describes all functions of the program. Those that are
	 * referenced only from data, e.g. from a table of functions to be
	 * called via callx, are not seen by the loop above. They are possible
	 * callees that have to be known upfront as well.
	 */
	if (env->bpf_capable) {
		struct bpf_prog_aux *aux = env->prog->aux;

		for (i = 1; i < aux->func_info_cnt; i++) {
			ret = add_subprog(env, starts, aux->func_info[i].insn_off);
			if (ret < 0)
				return ret;
		}
	}

	ret = bpf_find_exception_callback_insn_off(env);
	if (ret < 0)
		return ret;
	ex_cb_insn = ret;

	/* If ex_cb_insn > 0, this means that the main program has a subprog
	 * marked using BTF decl tag to serve as the exception callback.
	 */
	ret = add_subprog(env, starts, ex_cb_insn);
	if (ret < 0)
		return ret;

	/* + 1 for the fake subprog */
	cnt = bitmap_weight(starts, insn_cnt);
	subprog = env->subprog_info = kvcalloc(cnt + 1, sizeof(*subprog), BPF_VERIFIER_GFP);
	env->subprog_topo_order = kvcalloc(cnt, sizeof(int), BPF_VERIFIER_GFP);
	if (!subprog || !env->subprog_topo_order)
		return -ENOMEM;

	/* Determine subprog starts. The end is one before the next starts. */
	for_each_set_bit(i, starts, insn_cnt) {
		subprog[env->subprog_cnt].start = i;
		subprog[env->subprog_cnt++].exit_idx = U32_MAX;
	}

	/* Add a fake 'exit' subprog which could simplify subprog iteration
	 * logic. 'subprog_cnt' should not be increased.
	 */
	subprog[cnt].start = insn_cnt;

	env->mains = kvzalloc_objs(*env->mains, env->prog->aux->entry_cnt ?: 1, BPF_VERIFIER_GFP);
	if (!env->mains)
		return -ENOMEM;
	subprog[0].main = env->main_cnt = 1;

	if (ex_cb_insn) {
		env->exception_callback_subprog = bpf_find_subprog(env, ex_cb_insn);
		mark_subprog_exc_cb(env, env->exception_callback_subprog);
	}

	if (env->log.level & BPF_LOG_LEVEL2)
		for (i = 0; i < env->subprog_cnt; i++)
			verbose(env, "func#%d @%d\n", i, subprog[i].start);

	return 0;
}

/* func_info has been checked: it describes all subprogs */
static int add_entries(struct bpf_verifier_env *env)
{
	struct bpf_prog *prog = env->prog, *entry;
	struct bpf_prog_aux *aux = prog->aux;
	const char *what = NULL;
	int i, s, off;

	if (!aux->entry_cnt)
		return 0;
	if (bpf_prog_is_dev_bound(aux))
		what = "device bound programs";
	else if (env->signature)
		what = "signed programs";
	else if (!aux->func_info)
		what = "programs without BTF";
	else if (!prog->jit_requested)
		what = "programs that are not JITed";
	else if (!bpf_jit_supports_unwind() ||
		 (IS_ENABLED(CONFIG_X86) && !IS_ENABLED(CONFIG_UNWINDER_ORC)))
		what = "programs for a JIT that cannot walk the stack";
	else if (env->exception_callback_subprog)
		what = "programs with an exception callback";
	for (s = 0; s < env->subprog_cnt; s++)
		if (env->subprog_info[s].has_tail_call)
			what = "programs with tail calls";
	for (i = 0; i < aux->entry_cnt; i++)
		if (aux->entries[i]->type == BPF_PROG_TYPE_TRACING ||
		    aux->entries[i]->type == BPF_PROG_TYPE_LSM ||
		    aux->entries[i]->type == BPF_PROG_TYPE_EXT)
			what = "tracing, LSM and extension programs";
	if (what) {
		verbose(env, "%s cannot have entries\n", what);
		return -EOPNOTSUPP;
	}
	prog->jit_required = 1;

	for (i = 0; i < aux->entry_cnt; i++) {
		if (bpf_must_abort())
			return -EINTR;
		entry = aux->entries[i];
		off = entry->aux->subprog_start;
		s = off >= 0 && off < prog->len ? bpf_find_subprog(env, off) : -ENOENT;
		if (s < 0 || (i && bpf_subprog_is_main(env, s))) {
			verbose(env, "entry %s: invalid insn_off %u\n", entry->aux->name, off);
			return -EINVAL;
		}
		if (entry->aux->token != aux->token) {
			verbose(env, "entry %s: token is not that of %s\n",
				entry->aux->name, aux->name);
			return -EPERM;
		}
		env->mains[i].prog = entry;
		env->mains[i].subprog = s;
		env->subprog_info[s].main = env->main_cnt = i + 1;
	}
	return 0;
}

static int add_kfuncs(struct bpf_verifier_env *env)
{
	struct bpf_insn *insn = env->prog->insnsi;
	int i, ret, insn_cnt = env->prog->len;

	for (i = 0; i < insn_cnt; i++, insn++) {
		if (!bpf_pseudo_kfunc_call(insn))
			continue;

		if (!env->bpf_capable) {
			verbose(env, "loading/calling other bpf or kernel functions are allowed for CAP_BPF and CAP_SYS_ADMIN\n");
			bpf_diag_policy(
				env, i, "kernel function call",
				"calling kernel functions requires CAP_BPF or CAP_SYS_ADMIN",
				"Load this program with the required capability, or avoid kernel function calls in unprivileged programs.");
			return -EPERM;
		}

		ret = bpf_must_abort() ? -EINTR : bpf_add_kfunc_call(env, insn->imm, insn->off);
		if (ret < 0)
			return ret;
	}

	return 0;
}

/* Before the main pass all insns count, after it those that were 'seen' */
static void find_subprog_properties(struct bpf_verifier_env *env, bool seen)
{
	struct bpf_subprog_info *subprog = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int cur_subprog;

	for (cur_subprog = 0; cur_subprog < env->subprog_cnt; cur_subprog++) {
		int i;

		subprog[cur_subprog].has_tail_call = false;
		subprog[cur_subprog].tail_call_reachable = false;
		subprog[cur_subprog].has_ld_abs = false;
		for (i = subprog[cur_subprog].start;
		     i < subprog[cur_subprog + 1].start; i++) {
			u8 code = insn[i].code;

			if (seen && !env->insn_aux_data[i].seen)
				continue;
			if (code == (BPF_JMP | BPF_CALL) &&
			    insn[i].src_reg == 0 &&
			    insn[i].imm == BPF_FUNC_tail_call) {
				subprog[cur_subprog].has_tail_call = true;
				subprog[cur_subprog].tail_call_reachable = true;
			}
			if (BPF_CLASS(code) == BPF_LD &&
			    (BPF_MODE(code) == BPF_ABS || BPF_MODE(code) == BPF_IND))
				subprog[cur_subprog].has_ld_abs = true;
			if (bpf_is_callx(&insn[i]))
				env->has_callx = true;
		}
	}
}

static int check_subprogs(struct bpf_verifier_env *env)
{
	int i, subprog_start, subprog_end, off, cur_subprog = 0;
	struct bpf_subprog_info *subprog = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int insn_cnt = env->prog->len;

	/* now check that all jumps are within the same subprog */
	subprog_start = subprog[cur_subprog].start;
	subprog_end = subprog[cur_subprog + 1].start;
	for (i = 0; i < insn_cnt; i++) {
		u8 code = insn[i].code;

		if (BPF_CLASS(code) != BPF_JMP && BPF_CLASS(code) != BPF_JMP32)
			goto next;
		if (BPF_OP(code) == BPF_CALL) {
			/* exit_idx is a call of bpf_throw() if the subprog has no exit insn */
			if (bpf_is_throw_kfunc(&insn[i]) && subprog[cur_subprog].exit_idx == U32_MAX)
				subprog[cur_subprog].exit_idx = i;
			goto next;
		}
		if (BPF_OP(code) == BPF_EXIT) {
			subprog[cur_subprog].exit_idx = i;
			goto next;
		}
		if (insn_is_gotox(&insn[i]))
			goto next;
		off = i + bpf_jmp_offset(&insn[i]) + 1;
		if (off < subprog_start || off >= subprog_end) {
			verbose(env, "jump out of range from insn %d to %d\n", i, off);
			bpf_diag_program_structure(
				env, i, "jump out of range",
				"Keep branch targets within the same subprogram, or use an explicit subprogram call.",
				"Instruction %d jumps to instruction %d, but subprogram %d only contains instructions %d through %d. "
				"A branch target must stay inside the same subprogram.",
				i, off, cur_subprog, subprog_start, subprog_end - 1);
			return -EINVAL;
		}
next:
		if (i == subprog_end - 1) {
			/*
			 * To avoid fall-through from one subprog into another,
			 * the last insn of the subprog should be either exit
			 * or unconditional jump back or bpf_throw call.
			 */
			if (code != (BPF_JMP | BPF_EXIT) &&
			    code != (BPF_JMP32 | BPF_JA) &&
			    code != (BPF_JMP | BPF_JA) &&
			    !insn_is_gotox(&insn[i])) {
				verbose(env, "last insn is not an exit or jmp\n");
				bpf_diag_program_structure(
					env, i, "subprogram can fall through",
					"End each subprogram with an exit or an explicit jump that keeps control flow inside the subprogram.",
					"Subprogram %d reaches its last instruction %d without an exit or jump, so control could continue into the next subprogram.",
					cur_subprog, i);
				return -EINVAL;
			}
			subprog_start = subprog_end;
			cur_subprog++;
			if (cur_subprog < env->subprog_cnt)
				subprog_end = subprog[cur_subprog + 1].start;
		}
	}
	return 0;
}

/*
 * The callee of callx is known to the main verification pass only, which
 * records the 'caller' -> 'callee' edge of the call graph for the checks
 * that follow it: recursion that was not seen coming and the maximum stack depth.
 */
static int record_callx_edge(struct bpf_verifier_env *env, int caller, int callee)
{
	u32 *first = &env->subprog_info[caller].callx_edge, cnt = env->callx_cnt;
	u64 key = (u64)caller << 32 | callee;

	if (bpf_index_find(&env->callx_index, key) >= 0)
		return 0;
	if (!bpf_table_next(env->callx_edges, cnt) || bpf_index_add(&env->callx_index, key, cnt))
		return -ENOMEM;
	env->callx_edges[cnt] = (struct bpf_callx_edge){ callee, *first };
	*first = ++env->callx_cnt;
	return 0;
}

/*
 * callx, or the call of a helper that has an unwind label for its callback. Both leave the way
 * their callee leaves, and only the main pass knows the callee, see record_callx_edge().
 */
static bool is_indirect_call(const struct bpf_insn *insn)
{
	return bpf_is_callx(insn) || insn_has_cb_pad(insn);
}

/*
 * The helper or kfunc at this insn cannot pass on a callback that unwinds, so its callback @subprog
 * must not leave with unwind_exit or cancel_exit. Mark @subprog 'stuck': its may_goto jumps and its
 * accesses to arena are skipped. Fails if @subprog already left at a site without such a fallback.
 */
static int subprog_cannot_unwind(struct bpf_verifier_env *env, int subprog)
{
	struct bpf_subprog_info *sub = &env->subprog_info[subprog];
	bool did_unwind = (sub->did_unwind || sub->did_cancel) && sub->bail_unwinds;
	int err;

	err = did_unwind ? bpf_pads_must_unwind(env) : 0;
	if (err)
		return err;
	if (did_unwind && (sub->must_unwind || sub->must_cancel)) {
		verbose(env, "callback cannot unwind at insn %d: %s() does\n",
			env->insn_idx, bpf_subprog_name(env, subprog));
		return -EINVAL;
	}
	/* If a state left @subprog or a frame of it made a call before, the pass is repeated. */
	env->faults_late |= did_unwind || ((sub->soft_unwinds || sub->made_calls) && !sub->stuck);
	sub->bail_unwinds = false;
	bpf_subprog_set_stuck(sub, BPF_STUCK_NO_PAD, env->insn_idx);
	return 0;
}

/*
 * Did a callee of an indirect call of @caller leave with cancel_exit (@kernel) or with unwind_exit?
 * Only the callees that the pass has recorded so far are known.
 */
static bool callx_did_unwind(struct bpf_verifier_env *env, const struct bpf_subprog_info *caller,
			     bool kernel)
{
	const struct bpf_subprog_info *sub;
	u32 e;

	for (e = caller->callx_edge; e; e = env->callx_edges[e - 1].next) {
		sub = &env->subprog_info[env->callx_edges[e - 1].callee];
		if (kernel ? sub->did_cancel : sub->did_unwind)
			return true;
	}
	return false;
}

/*
 * Pass did_unwind and did_cancel on from callees to callers. A caller unwinds in turn if it has no
 * unwind_goto after the call. A cancellation goes through every caller, because it never takes an
 * unwind_goto of the program. All callers are marked at once, so a chain of global subprogs costs
 * one more pass and not one per subprog, see unwind_frame().
 */
static int mark_unwind_above(struct bpf_verifier_env *env)
{
	bool changed, unwinds, cancels, did, did_cancel, xdid, xdid_cancel, asked;
	struct bpf_subprog_info *si = env->subprog_info, *caller;
	const struct bpf_insn *insn = env->prog->insnsi;
	/* the first insns of the subprogs with did_unwind, and of those with did_cancel */
	unsigned long *starts, *cancel_starts;
	int i, k, err = 0;

	starts = bitmap_zalloc(env->prog->len, BPF_VERIFIER_GFP);
	cancel_starts = bitmap_zalloc(env->prog->len, BPF_VERIFIER_GFP);
	if (!starts || !cancel_starts) {
		err = -ENOMEM;
		goto out;
	}
	for (k = 0; k < env->subprog_cnt; k++) {
		if (si[k].did_unwind)
			__set_bit(si[k].start, starts);
		if (si[k].did_cancel)
			__set_bit(si[k].start, cancel_starts);
	}
	do {
		changed = false;
		err = bpf_add_cost_and_check(env, env->prog->len + env->callx_index.cnt,
					     BPF_COST_SCAN);
		if (err)
			break;
		for (k = 0; k < env->subprog_cnt; k++) {
			caller = &si[env->subprog_topo_order[k]];
			unwinds = caller->did_unwind;
			cancels = caller->did_cancel;
			xdid = xdid_cancel = asked = false;
			for (i = caller->start; i < caller[1].start && !(unwinds && cancels); i++) {
				if (bpf_pseudo_call(&insn[i])) {
					did = test_bit(i + insn[i].imm + 1, starts);
					did_cancel = test_bit(i + insn[i].imm + 1, cancel_starts);
				} else if (is_indirect_call(&insn[i])) {
					if (!asked) {
						xdid = callx_did_unwind(env, caller, false);
						xdid_cancel = callx_did_unwind(env, caller, true);
						asked = true;
					}
					did = xdid;
					did_cancel = xdid_cancel;
				} else {
					continue;
				}
				unwinds |= did && !bpf_is_unwind_goto(&insn[i + 1]);
				cancels |= did_cancel;
			}
			if (unwinds == caller->did_unwind && cancels == caller->did_cancel)
				continue;
			changed = true;
			caller->did_unwind = unwinds;
			caller->did_cancel = cancels;
			if (unwinds)
				__set_bit(caller->start, starts);
			if (cancels)
				__set_bit(caller->start, cancel_starts);
		}
	} while (changed);
out:
	bitmap_free(starts);
	bitmap_free(cancel_starts);
	return err;
}

/*
 * A global subprog that has a may_goto of the program, or that calls a subprog which has one, is
 * cancelled there when the time is up, see check_may_goto_site(). Its callers are verified before
 * it. Mark it before the first pass, so that the pass does not have to start again to tell them.
 */
static int expect_may_goto_unwinds(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int i, k, s, c, cnt = env->subprog_cnt, err = 0;
	unsigned long *soft;
	bool changed;

	if (!env->prog->jit_requested || !bpf_jit_supports_timed_may_goto() ||
	    bpf_prog_is_offloaded(env->prog->aux))
		return 0;
	soft = bitmap_zalloc(cnt, BPF_VERIFIER_GFP);
	if (!soft)
		return -ENOMEM;
	for (i = 0; i < env->prog->len; i++)
		if (bpf_is_may_goto_insn(&insn[i]) && !env->insn_aux_data[i].may_goto_nop)
			__set_bit(bpf_find_containing_subprog(env, i) - si, soft);
	/* Callees come first in the order, so only a cycle of calls needs a second round. */
	do {
		changed = false;
		err = bpf_add_cost_and_check(env, env->prog->len, BPF_COST_SCAN);
		for (k = 0; k < cnt && !err; k++) {
			c = env->subprog_topo_order[k];
			for (i = si[c].start; i < si[c + 1].start && !test_bit(c, soft); i++) {
				if (!bpf_pseudo_call(&insn[i]))
					continue;
				s = bpf_find_subprog(env, i + insn[i].imm + 1);
				if (s < 0 || !test_bit(s, soft))
					continue;
				__set_bit(c, soft);
				changed = true;
			}
		}
	} while (changed);
	for_each_set_bit(s, soft, cnt)
		si[s].did_cancel |= si[s].bail_unwinds && bpf_subprog_is_global(env, s);
	bitmap_free(soft);
	return err;
}

/*
 * 'call foo; unwind_goto pad' goes to the pad when foo left with unwind_exit.
 * JITs don't emit a branch for it. unwind_exit finds the pad by its return
 * address. So unwind_goto has to follow the call and nothing may jump to it.
 * The call can be of a helper or a kfunc that calls a callback: it leaves the
 * way the callback does, see check_cb_unwind().
 */
static int check_unwind_insns(struct bpf_verifier_env *env)
{
	struct bpf_insn *insn = env->prog->insnsi;
	bool seen = false;
	int i;

	for (i = 0; i < env->prog->len; i++, insn++) {
		if (bpf_is_ldimm64(insn)) {
			i++;
			insn++;
			continue;
		}
		if (bpf_is_unwind_exit(insn)) {
			bpf_find_containing_subprog(env, i)->can_unwind = true;
			seen = true;
		}
		/* bpf_throw() cancels the program through landing pads, see kernel/bpf/pads.c */
		if (bpf_is_throw_kfunc(insn)) {
			env->has_throw = true;
			seen = true;
		}
		if (!bpf_is_unwind_goto(insn))
			continue;
		seen = true;
		if (!i || !(bpf_pseudo_call(insn - 1) || bpf_is_callx(insn - 1) ||
			    bpf_is_sync_callback_calling_insn(insn - 1))) {
			verbose(env,
				"unwind_goto at insn %d doesn't follow a call of a subprog or of a helper with a callback\n",
				i);
			return -EINVAL;
		}
		if (bpf_is_jump_target(env, i)) {
			verbose(env, "jump to unwind_goto at insn %d\n", i);
			return -EINVAL;
		}
	}
	if (!seen)
		return 0;
	if (!bpf_may_unwind(env)) {
		verbose(env, "CAP_PERFMON is required to unwind\n");
		return -EPERM;
	}
	if (!bpf_jit_supports_unwind() || bpf_prog_is_offloaded(env->prog->aux)) {
		verbose(env, "JIT does not support unwinding\n");
		return -ENOTSUPP;
	}
	/* An extension must not unwind into the program that it extends. */
	if (env->prog->type == BPF_PROG_TYPE_EXT && env->subprog_info[0].can_unwind) {
		verbose(env, "unwind_exit in the main program of an extension\n");
		return -EINVAL;
	}
	env->prog->jit_required = 1;
	env->prog->aux->can_unwind = env->subprog_info[0].can_unwind;
	return 0;
}

/*
 * Sort subprogs in topological order so that leaf subprogs come first and
 * their callers come later. This is a DFS post-order traversal of the call
 * graph. Scan only reachable instructions (those in the computed postorder) of
 * the current subprog to discover callees (direct subprogs and sync
 * callbacks).
 *
 * The callees of callx are not known before the main verification pass: callx
 * is no edge here. The order within a cycle is arbitrary. For recursion see
 * mark_recursive_subprogs() and check_recursion().
 */
static int sort_subprogs_topo(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *si = env->subprog_info;
	int *insn_postorder = env->cfg.insn_postorder;
	struct bpf_insn *insn = env->prog->insnsi;
	int cnt = env->subprog_cnt, i, j, idx, ret;
	struct bpf_call_graph cg;

	ret = bpf_call_graph_init(&cg, cnt);
	for (i = 0; i < cnt; i++) {
		for (j = si[i].postorder_start; j < si[i + 1].postorder_start && !ret; j++) {
			idx = insn_postorder[j];
			if (!bpf_pseudo_call(&insn[idx]) && !bpf_pseudo_func(&insn[idx]))
				continue;
			/*
			 * The call that is its own target never returns. It is
			 * also what libbpf leaves in place of a call that it
			 * could not resolve.
			 */
			if (bpf_pseudo_call(&insn[idx]) && insn[idx].imm == -1) {
				verbose(env, "call at insn %d calls itself\n", idx);
				ret = -EINVAL;
				break;
			}
			ret = bpf_call_graph_add(&cg, i,
						 bpf_find_subprog(env, idx + insn[idx].imm + 1));
		}
	}
	if (ret)
		goto out;
	bpf_call_graph_sort(&cg, 0);
	memcpy(env->subprog_topo_order, cg.postorder, cnt * sizeof(u32));

	if (env->log.level & BPF_LOG_LEVEL2)
		for (i = 0; i < cnt; i++)
			verbose(env, "topo_order[%d] = %s\n",
				i, bpf_subprog_name(env, env->subprog_topo_order[i]));
out:
	env->calls = cg;
	return ret;
}

static void mark_stack_slots_scratched(struct bpf_verifier_env *env,
				       int spi, int nr_slots)
{
	int i;

	for (i = 0; i < nr_slots; i++)
		mark_stack_slot_scratched(env, spi - i);
}

static int __check_reg_arg(struct bpf_verifier_env *env, struct bpf_reg_state *regs, u32 regno,
			   enum bpf_reg_arg_type t)
{
	struct bpf_reg_state *reg;

	mark_reg_scratched(env, regno);

	reg = &regs[regno];
	if (t == SRC_OP) {
		/* check whether register used as source operand can be read */
		if (reg->type == NOT_INIT) {
			verbose(env, "R%d !read_ok\n", regno);
			bpf_diag_unreadable_reg(env, env->insn_idx, regno);
			return -EACCES;
		}
		/* We don't need to worry about FP liveness because it's read-only */
		if (regno == BPF_REG_FP)
			return 0;

		return 0;
	} else {
		/* check whether register used as dest operand can be written to */
		if (regno == BPF_REG_FP) {
			verbose(env, "frame pointer is read only\n");
			return -EACCES;
		}
		if (t == DST_OP)
			mark_reg_unknown(env, regs, regno);
	}
	return 0;
}

static int check_reg_arg(struct bpf_verifier_env *env, u32 regno,
			 enum bpf_reg_arg_type t)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];

	return __check_reg_arg(env, state->regs, regno, t);
}

static void mark_indirect_target(struct bpf_verifier_env *env, int idx)
{
	env->insn_aux_data[idx].indirect_target = true;
}

static void mark_non_stack_access(struct bpf_verifier_env *env, int idx)
{
	env->insn_aux_data[idx].non_stack_access = true;
}

const char *bpf_disasm_kfunc_name(void *data, const struct bpf_insn *insn)
{
	const struct btf_type *func;
	struct btf *desc_btf;

	if (insn->src_reg != BPF_PSEUDO_KFUNC_CALL)
		return NULL;

	desc_btf = find_kfunc_desc_btf_cached(data, insn->off);
	if (IS_ERR(desc_btf))
		return "<error>";

	func = btf_type_by_id(desc_btf, insn->imm);
	if (!func || !btf_type_is_func(func))
		return "<error>";
	return btf_name_by_offset(desc_btf, func->name_off);
}

void bpf_verbose_insn(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	const struct bpf_insn_cbs cbs = {
		.cb_call	= bpf_disasm_kfunc_name,
		.cb_print	= verbose,
		.private_data	= env,
	};

	print_bpf_insn(&cbs, insn, env->allow_ptr_leaks);
}

static bool scalar_is_const(const struct scalar *s, bool subreg32)
{
	return tnum_is_const(subreg32 ? tnum_subreg(s->var_off) : s->var_off);
}

/* check if register is a constant scalar value */
static bool is_reg_const(struct bpf_reg_state *reg, bool subreg32)
{
	return reg->type == SCALAR_VALUE && scalar_is_const(scalar_of(reg), subreg32);
}

/* assuming scalar_is_const() is true, return the constant */
static u64 scalar_const_value(const struct scalar *s, bool subreg32)
{
	return subreg32 ? tnum_subreg(s->var_off).value : s->var_off.value;
}

static bool is_pointer_regtype(enum bpf_reg_type type)
{
	return type != SCALAR_VALUE && type != NOT_INIT;
}

static bool __is_pointer_value(bool allow_ptr_leaks,
			       const struct bpf_reg_state *reg)
{
	if (allow_ptr_leaks)
		return false;

	/* an unreadable xreg can have a pointer */
	return reg->type != SCALAR_VALUE;
}

static void save_register_state(struct bpf_verifier_env *env,
				struct bpf_func_state *state,
				int spi, struct bpf_reg_state *reg,
				int size)
{
	struct bpf_stack_state *slot = bpf_stack_slot(state, spi);
	int i;

	bpf_diag_mod_begin(env, &slot->spilled_ptr, reg, BPF_DIAG_MOD_SPILL);
	slot->spilled_ptr = *reg;

	for (i = BPF_REG_SIZE; i > BPF_REG_SIZE - size; i--)
		slot->slot_type[i - 1] = STACK_SPILL;

	/* size < 8 bytes spill */
	for (; i; i--)
		mark_stack_slot_misc(env, &slot->slot_type[i - 1]);

	bpf_diag_mod_end(env);
}

static bool is_bpf_st_mem(struct bpf_insn *insn)
{
	return BPF_CLASS(insn->code) == BPF_ST && BPF_MODE(insn->code) == BPF_MEM;
}

/* See bpf_partition_for_pessimized() */
static void note_pessimized_insn(struct bpf_verifier_env *env, u32 idx)
{
	if (!env->imprecise)
		return;
	env->insn_aux_data[idx].pessimized = true;
	env->pessimized = true;
	if (!env->err)
		env->err_insn = idx;
}

/* See comment for mark_fastcall_pattern_for_call() */
static void check_fastcall_stack_contract(struct bpf_verifier_env *env,
					  struct bpf_func_state *state, int insn_idx, int off,
					  bool var_off)
{
	struct bpf_subprog_info *subprog = &env->subprog_info[state->subprogno];
	struct bpf_insn_aux_data *aux = env->insn_aux_data;
	int i;

	if (subprog->fastcall_stack_off <= off || aux[insn_idx].fastcall_pattern)
		return;
	/* access to the region [max_stack_depth .. fastcall_stack_off)
	 * from something that is not a part of the fastcall pattern,
	 * disable fastcall rewrites for current subprogram by setting
	 * fastcall_stack_off to a value smaller than any possible offset.
	 */
	subprog->fastcall_stack_off = S16_MIN;
	/* reset fastcall aux flags within subprogram,
	 * happens at most once per subprogram
	 */
	for (i = subprog->start; i < (subprog + 1)->start; ++i) {
		/* the spills can be too much for the stack, see bpf_find_unproven_after_pass() */
		aux[insn_idx].pessimized |= aux[i].fastcall_spills_num && env->imprecise;
		if (aux[i].fastcall_spills_num && var_off)
			note_pessimized_insn(env, insn_idx);
		aux[i].fastcall_spills_num = 0;
		aux[i].fastcall_pattern = 0;
	}
}

static void scrub_special_slot(struct bpf_func_state *state, int spi)
{
	struct bpf_stack_state *slot = bpf_stack_slot(state, spi);
	int i;

	/* regular write of data into stack destroys any spilled ptr */
	slot->spilled_ptr.type = NOT_INIT;
	/* Mark slots as STACK_MISC if they belonged to spilled ptr/dynptr/iter. */
	if (is_stack_slot_special(slot))
		for (i = 0; i < BPF_REG_SIZE; i++)
			scrub_spilled_slot(&slot->slot_type[i]);
}

/* check_stack_{read,write}_fixed_off functions track spill/fill of registers,
 * stack boundary and alignment are checked in check_mem_access()
 */
static int check_stack_write_fixed_off(struct bpf_verifier_env *env,
				       /* stack frame we're writing to */
				       struct bpf_func_state *state,
				       int off, int size, int value_regno,
				       int insn_idx)
{
	struct bpf_func_state *cur; /* state of the current function */
	int i, slot = -off - 1, spi = slot / BPF_REG_SIZE, err;
	struct bpf_insn *insn = &env->prog->insnsi[insn_idx];
	struct bpf_reg_state *reg = NULL;
	struct bpf_stack_state *ss = bpf_stack_slot(state, spi);

	/*
	 * caller checked that off % size == 0 and -env->stack_limit <= off < 0,
	 * so it's aligned access and [off, off + size) are within stack limits
	 */
	if (!env->allow_ptr_leaks &&
	    bpf_is_spilled_reg(ss) &&
	    !bpf_is_spilled_scalar_reg(ss) &&
	    size != BPF_REG_SIZE) {
		const char *reason;

		verbose(env, "attempt to corrupt spilled pointer on stack\n");
		reason = bpf_diag_fmt(env,
				      "This store writes %d bytes at stack offset %d into a stack slot that currently holds a spilled pointer. "
			"Partial writes to spilled pointers are rejected because they can corrupt pointer metadata and leak kernel pointers.",
			size, off);
		bpf_diag_memory(
			env, insn_idx, "stack spill corruption", reason,
			"Write the full 8-byte spilled pointer slot, or use a separate stack slot for scalar data before overwriting only part of it.");
		return -EACCES;
	}

	cur = env->cur_state->frame[env->cur_state->curframe];
	if (value_regno >= 0)
		reg = &cur->regs[value_regno];
	if (!env->bypass_spec_v4) {
		bool sanitize = reg && is_pointer_regtype(reg->type);

		for (i = 0; i < size; i++) {
			u8 type = ss->slot_type[(slot - i) %
							      BPF_REG_SIZE];

			if (type != STACK_MISC && type != STACK_ZERO) {
				sanitize = true;
				break;
			}
		}

		if (sanitize)
			env->insn_aux_data[insn_idx].nospec_result = true;
	}

	err = destroy_if_dynptr_stack_slot(env, state, spi);
	if (err)
		return err;

	mark_stack_slot_scratched(env, spi);
	if (reg && !(off % BPF_REG_SIZE) && reg->type == SCALAR_VALUE && env->bpf_capable) {
		save_register_state(env, state, spi, reg, size);
	} else if (!reg && !(off % BPF_REG_SIZE) && is_bpf_st_mem(insn) &&
		   env->bpf_capable) {
		struct bpf_reg_state *tmp_reg = &env->fake_reg[0];

		memset(tmp_reg, 0, sizeof(*tmp_reg));
		__mark_reg_known(tmp_reg, insn->imm);
		tmp_reg->type = SCALAR_VALUE;
		save_register_state(env, state, spi, tmp_reg, size);
	} else if (reg && is_pointer_regtype(reg->type) &&
		   (size == BPF_REG_SIZE || !env->allow_ptr_leaks)) {
		/*
		 * register containing pointer is being spilled into stack.
		 * A part of it is a number, which is fine when the program
		 * may see values of pointers anyway.
		 */
		if (size != BPF_REG_SIZE) {
			verbose_linfo(env, insn_idx, "; ");
			verbose(env, "invalid size of register spill\n");
			return -EACCES;
		}
		if (state != cur && reg->type == PTR_TO_STACK) {
			verbose(env, "cannot spill pointers to stack into stack frame of the caller\n");
			return -EINVAL;
		}
		save_register_state(env, state, spi, reg, size);
	} else {
		u8 type = STACK_MISC;
		int keep = 0;

		/* the bytes before the write still have the low bytes of a number */
		if (bpf_is_spilled_scalar_reg(ss) && off % BPF_REG_SIZE)
			keep = min_t(int, rounddown_pow_of_two(off & (BPF_REG_SIZE - 1)),
				     bpf_spill_size(ss));
		if (keep && bpf_stack_narrow_access_ok(0, keep, bpf_spill_size(ss))) {
			for (i = 0; i < BPF_REG_SIZE - keep; i++)
				if (ss->slot_type[i] == STACK_SPILL)
					ss->slot_type[i] = STACK_MISC;
		} else {
			if (bpf_is_spilled_reg(ss))
				bpf_diag_record_scrub(env, &ss->spilled_ptr, BPF_DIAG_MOD_WRITE);
			scrub_special_slot(state, spi);
		}

		/* when we zero initialize stack slots mark them as such */
		if ((reg && bpf_register_is_null(reg)) ||
		    (!reg && is_bpf_st_mem(insn) && insn->imm == 0))
			type = STACK_ZERO;

		/* Mark slots affected by this stack write. */
		for (i = 0; i < size; i++)
			ss->slot_type[(slot - i) % BPF_REG_SIZE] = type;
		return 0;
	}
	bpf_equations_spill(env, state, spi, value_regno);
	return 0;
}

/* Write the stack: 'stack[ptr_reg + off] = value_regno'. 'ptr_reg' is
 * known to contain a variable offset.
 * This function checks whether the write is permitted and conservatively
 * tracks the effects of the write, considering that each stack slot in the
 * dynamic range is potentially written to.
 *
 * 'value_regno' can be -1, meaning that an unknown value is being written to
 * the stack.
 *
 * Spilled pointers in range are not marked as written because we don't know
 * what's going to be actually written. This means that read propagation for
 * future reads cannot be terminated by this write.
 *
 * For privileged programs, uninitialized stack slots are considered
 * initialized by this write (even though we don't know exactly what offsets
 * are going to be written to). The idea is that we don't want the verifier to
 * reject future reads that access slots written to through variable offsets.
 */
static int check_stack_write_var_off(struct bpf_verifier_env *env,
				     /* func where register points to */
				     struct bpf_func_state *state,
				     struct bpf_reg_state *ptr_reg, int off, int size,
				     int value_regno, int insn_idx)
{
	struct bpf_func_state *cur; /* state of the current function */
	int min_off, max_off;
	int i, err;
	struct bpf_reg_state *value_reg = NULL;
	struct bpf_insn *insn = &env->prog->insnsi[insn_idx];
	bool writing_zero = false;

	cur = env->cur_state->frame[env->cur_state->curframe];
	min_off = reg_smin(ptr_reg) + off;
	max_off = reg_smax(ptr_reg) + off + size;
	if (value_regno >= 0)
		value_reg = &cur->regs[value_regno];
	/* no slot remembers the pointer, a load gets it as a number */
	if (value_reg && __is_pointer_value(env->allow_ptr_leaks, value_reg)) {
		verbose(env, "R%d leaks addr into stack\n", value_regno);
		return -EACCES;
	}
	if ((value_reg && bpf_register_is_null(value_reg)) ||
	    (!value_reg && is_bpf_st_mem(insn) && insn->imm == 0))
		writing_zero = true;

	err = destroy_dynptrs_in_stack_slots(env, state, bpf_get_spi(max_off - 1),
					     bpf_get_spi(min_off));
	if (err)
		return err;

	/* Variable offset writes destroy any spilled pointers in range. */
	for (i = min_off; i < max_off; i++) {
		struct bpf_stack_state *ss;
		u8 new_type, *stype;
		int slot, spi;

		slot = -i - 1;
		spi = slot / BPF_REG_SIZE;
		ss = bpf_stack_slot(state, spi);
		stype = &ss->slot_type[slot % BPF_REG_SIZE];
		mark_stack_slot_scratched(env, spi);

		if (!env->allow_ptr_leaks && *stype != STACK_MISC && *stype != STACK_ZERO) {
			/* Reject the write if range we may write to has not
			 * been initialized beforehand. If we didn't reject
			 * here, the ptr status would be erased below (even
			 * though not all slots are actually overwritten),
			 * possibly opening the door to leaks.
			 *
			 * We do however catch STACK_INVALID case below, and
			 * only allow reading possibly uninitialized memory
			 * later for CAP_PERFMON, as the write may not happen to
			 * that slot.
			 */
			verbose(env, "spilled ptr in range of var-offset stack write; insn %d, ptr off: %d",
				insn_idx, i);
			return -EINVAL;
		}

		/* If writing_zero and the spi slot contains a spill of value 0,
		 * maintain the spill type.
		 */
		if (writing_zero && *stype == STACK_SPILL && bpf_is_spilled_scalar_reg(ss)) {
			struct bpf_reg_state *spill_reg = &ss->spilled_ptr;

			if (tnum_is_const(spill_reg->var_off) && spill_reg->var_off.value == 0)
				continue;
		}

		/*
		 * Scrub slots if variable-offset stack write goes over spilled pointers.
		 * Otherwise bpf_is_spilled_reg() may == true && spilled_ptr.type == NOT_INIT
		 * and valid program is rejected by check_stack_read_fixed_off()
		 * with obscure "invalid size of register fill" message.
		 */
		scrub_special_slot(state, spi);

		/* Update the slot type. */
		new_type = STACK_MISC;
		if (writing_zero && *stype == STACK_ZERO)
			new_type = STACK_ZERO;
		/* If the slot is STACK_INVALID, we check whether it's OK to
		 * pretend that it will be initialized by this write. The slot
		 * might not actually be written to, and so if we mark it as
		 * initialized future reads might leak uninitialized memory.
		 * For privileged programs, we will accept such reads to slots
		 * that may or may not be written because, if we're reject
		 * them, the error would be too confusing.
		 * Conservatively, treat STACK_POISON in a similar way.
		 */
		if ((*stype == STACK_INVALID || *stype == STACK_POISON) &&
		    !env->allow_uninit_stack) {
			verbose(env, "uninit stack in range of var-offset write prohibited for !root; insn %d, off: %d",
					insn_idx, i);
			return -EINVAL;
		}
		*stype = new_type;
	}
	bpf_diag_record_scrub_stack(env, state, min_off, max_off,
				    BPF_DIAG_MOD_VAR_WRITE);
	return 0;
}

/* When register 'dst_regno' is assigned some values from stack[min_off,
 * max_off), we set the register's type according to the types of the
 * respective stack slots. If all the stack values are known to be zeros, then
 * so is the destination reg. Otherwise, the register is considered to be
 * SCALAR. This function does not deal with register filling; the caller must
 * ensure that all spilled registers in the stack range have been marked as
 * read.
 *
 * STACK_SPILL bytes backed by spilled scalar const zeroes are also considered
 * zero bytes.
 */
static void mark_reg_stack_read(struct bpf_verifier_env *env,
				/* func where src register points to */
				struct bpf_func_state *ptr_state,
				int min_off, int max_off, int dst_regno)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	int i, slot, spi;
	u8 *stype;
	int zeros = 0;

	for (i = min_off; i < max_off; i++) {
		slot = -i - 1;
		spi = slot / BPF_REG_SIZE;
		mark_stack_slot_scratched(env, spi);
		stype = bpf_stack_slot(ptr_state, spi)->slot_type;
		if (stype[slot % BPF_REG_SIZE] == STACK_ZERO) {
			zeros++;
			continue;
		}
		if (stype[slot % BPF_REG_SIZE] == STACK_SPILL &&
		    bpf_register_is_null(&bpf_stack_slot(ptr_state, spi)->spilled_ptr)) {
			zeros++;
			continue;
		}
		break;
	}
	if (zeros == max_off - min_off) {
		/* Any access_size read into register is zero extended,
		 * so the whole register == const_zero.
		 */
		__mark_reg_const_zero(&state->regs[dst_regno]);
	} else {
		/* have read misc data from the stack */
		mark_reg_unknown(env, state->regs, dst_regno);
	}
}

static void bpf_diag_stack_read_invalid(struct bpf_verifier_env *env, int off, int i, int size,
					enum bpf_stack_slot_type type)
{
	const char *problem, *reason, *suggestion, *kind;

	if (type == STACK_INVALID) {
		reason = bpf_diag_fmt(
			env, "This rejected read uses %d bytes at stack offset %d, but byte %d in that range is uninitialized on this path. "
			"Programs loaded with CAP_PERFMON can be allowed to read uninitialized stack bytes, but this program is being rejected without that allowance.",
			size, off, i);
		bpf_diag_memory(
			env, env->insn_idx, "uninitialized stack read", reason,
			"Initialize every byte in the stack range before reading it, adjust the offset and size so the read covers only initialized bytes, "
			"or load with CAP_PERFMON if uninitialized stack reads are intended.");
		return;
	}

	switch (type) {
	case STACK_DYNPTR:
		kind = "dynptr";
		suggestion = "Use dynptr helpers or kfuncs to access the object represented by the dynptr instead of reading the dynptr state directly.";
		break;
	case STACK_ITER:
		kind = "iterator";
		suggestion = "Use iterator kfuncs to advance or destroy the iterator instead of reading its state directly.";
		break;
	case STACK_IRQ_FLAG:
		kind = "IRQ flag";
		suggestion = "Pass the saved IRQ flag to the matching restore kfunc instead of reading its state directly.";
		break;
	default:
		return;
	}

	problem = bpf_diag_fmt(env, "direct read of %s stack state", kind);
	reason = bpf_diag_fmt(
		env, "This rejected read uses %d bytes at stack offset %d, but byte %d in that range belongs to verifier-managed %s state. "
		"This state has an opaque representation that BPF programs cannot read directly.",
		size, off, i, kind);
	bpf_diag_memory(env, env->insn_idx, problem, reason, suggestion);
}

/* Read the stack at 'off' and put the results into the register indicated by
 * 'dst_regno'. It handles reg filling if the addressed stack slot is a
 * spilled reg.
 *
 * 'dst_regno' can be -1, meaning that the read value is not going to a
 * register.
 *
 * The access is assumed to be within the current stack bounds.
 */
static int check_stack_read_fixed_off(struct bpf_verifier_env *env,
				      /* func where src register points to */
				      struct bpf_func_state *reg_state,
				      int off, int size, int dst_regno)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	int i, slot = -off - 1, spi = slot / BPF_REG_SIZE;
	struct bpf_reg_state *reg;
	u8 *stype, type;
	struct bpf_stack_state *ss = bpf_stack_slot(reg_state, spi);

	stype = ss->slot_type;
	reg = &ss->spilled_ptr;

	mark_stack_slot_scratched(env, spi);

	/*
	 * Refine the in-progress load record's origin to the source stack slot.
	 */
	if (dst_regno >= 0)
		bpf_diag_mod_begin(env, &state->regs[dst_regno], reg, BPF_DIAG_MOD_WRITE);

	if (bpf_is_spilled_reg(ss)) {
		u8 spill_size = bpf_spill_size(ss);

		if (size != BPF_REG_SIZE || spill_size != BPF_REG_SIZE) {
			if (reg->type != SCALAR_VALUE) {
				verbose_linfo(env, env->insn_idx, "; ");
				verbose(env, "invalid size of register fill\n");
				return -EACCES;
			}

			if (size <= spill_size &&
			    bpf_stack_narrow_access_ok(off, size, spill_size)) {
				if (dst_regno < 0)
					return 0;

				/* coerce_scalar_to_size will adjust the boundaries. */
				state->regs[dst_regno] = *reg;
				bpf_equations_fill(env, reg_state, spi, size);
			} else {
				/* the low bytes are from the spill */
				bool fill_exceeds_spill =
					size > spill_size && !(off % BPF_REG_SIZE) &&
					!IS_ENABLED(CONFIG_CPU_BIG_ENDIAN);
				int spill_cnt = 0, zero_cnt = 0;

				if (fill_exceeds_spill)
					bpf_equations_fill(env, reg_state, spi, spill_size);

				for (i = 0; i < size; i++) {
					type = stype[(slot - i) % BPF_REG_SIZE];
					if (type == STACK_SPILL) {
						spill_cnt++;
						continue;
					}
					if (type == STACK_MISC)
						continue;
					if (type == STACK_ZERO) {
						zero_cnt++;
						continue;
					}
					if (type == STACK_INVALID && env->allow_uninit_stack)
						continue;
					if (type == STACK_POISON) {
						verbose(env, "reading from stack off %d+%d size %d, slot poisoned by dead code elimination\n",
							off, i, size);
					} else {
						verbose(env, "invalid read from stack off %d+%d size %d\n",
							off, i, size);
						bpf_diag_stack_read_invalid(env, off, i, size, type);
					}
					return -EACCES;
				}

				if (dst_regno < 0)
					return 0;

				if (spill_cnt == size &&
				    tnum_is_const(reg->var_off) && reg->var_off.value == 0) {
					__mark_reg_const_zero(&state->regs[dst_regno]);
				} else if (zero_cnt == size) {
					/* similarly to mark_reg_stack_read(), preserve zeroes */
					__mark_reg_const_zero(&state->regs[dst_regno]);
				} else {
					mark_reg_stack_read(env, reg_state, off, off + size,
							    dst_regno);
					if (fill_exceeds_spill)
						scalar_intersect(scalar_of(&state->regs[dst_regno]),
								 scalar_of(reg),
								 spill_size * BITS_PER_BYTE);
				}
			}
		} else if (dst_regno >= 0) {
			/* restore register state from stack */
			state->regs[dst_regno] = *reg;
			bpf_equations_fill(env, reg_state, spi, size);
		} else if (__is_pointer_value(env->allow_ptr_leaks, reg)) {
			/* If dst_regno==-1, the caller is asking us whether
			 * it is acceptable to use this value as a SCALAR_VALUE
			 * (e.g. for XADD).
			 * We must not allow unprivileged callers to do that
			 * with spilled pointers.
			 */
			verbose(env, "leaking pointer from stack off %d\n",
				off);
			return -EACCES;
		}
	} else {
		for (i = 0; i < size; i++) {
			type = stype[(slot - i) % BPF_REG_SIZE];
			if (type == STACK_MISC)
				continue;
			if (type == STACK_ZERO)
				continue;
			if (type == STACK_INVALID && env->allow_uninit_stack)
				continue;
			if (type == STACK_POISON) {
				verbose(env, "reading from stack off %d+%d size %d, slot poisoned by dead code elimination\n",
					off, i, size);
			} else {
				verbose(env, "invalid read from stack off %d+%d size %d\n",
					off, i, size);
				bpf_diag_stack_read_invalid(env, off, i, size, type);
			}
			return -EACCES;
		}
		if (dst_regno >= 0)
			mark_reg_stack_read(env, reg_state, off, off + size, dst_regno);
	}
	return 0;
}

enum bpf_access_src {
	ACCESS_DIRECT = 1,  /* the access is performed by an instruction */
	ACCESS_HELPER = 2,  /* the access is performed by a helper */
};

static int check_stack_range_initialized(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
					 argno_t argno, int off, int access_size,
					 bool zero_size_allowed,
					 enum bpf_access_type type,
					 struct bpf_call_arg_meta *meta);

static struct bpf_reg_state *reg_state(struct bpf_verifier_env *env, int regno)
{
	return cur_regs(env) + regno;
}

/* Read the stack at 'reg + off' and put the result into the register
 * 'dst_regno'.
 * 'off' includes the pointer register's fixed offset(i.e. 'reg->off'),
 * but not its variable offset.
 * 'size' is assumed to be <= reg size and the access is assumed to be aligned.
 *
 * As opposed to check_stack_read_fixed_off, this function doesn't deal with
 * filling registers (i.e. reads of spilled register cannot be detected when
 * the offset is not fixed). We conservatively mark 'dst_regno' as containing
 * SCALAR_VALUE. A fixed offset gets here only for a part of a spilled
 * pointer, see check_stack_read().
 */
static int check_stack_read_var_off(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				    argno_t ptr_argno, int off, int size, int dst_regno)
{
	struct bpf_func_state *ptr_state = bpf_func(env, reg);
	int err;
	int min_off, max_off;

	/* Note that we pass a NULL meta, so raw access will not be permitted.
	 */
	err = check_stack_range_initialized(env, reg, ptr_argno, off, size,
					    false, BPF_READ, NULL);
	if (err)
		return err;

	min_off = reg_smin(reg) + off;
	max_off = reg_smax(reg) + off;
	mark_reg_stack_read(env, ptr_state, min_off, max_off + size, dst_regno);
	return 0;
}

/* check_stack_read dispatches to check_stack_read_fixed_off or
 * check_stack_read_var_off.
 *
 * The caller must ensure that the offset falls within the allocated stack
 * bounds.
 *
 * 'dst_regno' is a register which will receive the value from the stack. It
 * can be -1, meaning that the read value is not going to a register.
 */
static int check_stack_read(struct bpf_verifier_env *env,
			    struct bpf_reg_state *reg, argno_t ptr_argno, int off, int size,
			    int dst_regno)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	struct bpf_stack_state *ss;
	int err;
	/* Some accesses are only permitted with a static offset. */
	bool var_off = !tnum_is_const(reg->var_off);

	/* The offset is required to be static when reads don't go to a
	 * register, in order to not leak pointers (see
	 * check_stack_read_fixed_off).
	 */
	if (dst_regno < 0 && var_off) {
		const char *reason;
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env, "variable offset stack pointer cannot be passed into helper function; var_off=%s off=%d size=%d\n",
			tn_buf, off, size);
		reason = bpf_diag_fmt(
			env, "The instruction would access the stack through variable offset %s plus fixed offset %d and size %d. "
			"This stack access requires a constant stack offset and a precise initialized range.",
			tn_buf, off, size);
		bpf_diag_memory(
			env, env->insn_idx, "variable-offset stack access", reason,
			"Use a fixed stack offset for the instruction, selecting the target stack slot on separate control-flow paths if necessary.");
		return -EACCES;
	}
	/* Variable offset is prohibited for unprivileged mode for simplicity
	 * since it requires corresponding support in Spectre masking for stack
	 * ALU. See also retrieve_ptr_limit(). The check in
	 * check_stack_access_for_ptr_arithmetic() called by
	 * adjust_ptr_min_max_vals() prevents users from creating stack pointers
	 * with variable offsets, therefore no check is required here. Further,
	 * just checking it here would be insufficient as speculative stack
	 * writes could still lead to unsafe speculative behaviour.
	 */
	if (!var_off && dst_regno >= 0 && size != BPF_REG_SIZE && env->allow_ptr_leaks) {
		ss = bpf_stack_slot(state, (-off - reg->var_off.value - 1) / BPF_REG_SIZE);
		/* a part of a pointer is a number, as with a variable offset */
		var_off = bpf_is_spilled_reg(ss) && !bpf_is_spilled_scalar_reg(ss);
	}
	if (!var_off) {
		off += reg->var_off.value;
		err = check_stack_read_fixed_off(env, state, off, size,
						 dst_regno);
	} else {
		/* Variable offset stack reads need more conservative handling
		 * than fixed offset ones. Note that dst_regno >= 0 on this
		 * branch.
		 */
		err = check_stack_read_var_off(env, reg, ptr_argno, off, size,
					       dst_regno);
	}
	return err;
}

/*
 * An access through a slice that may be the buffer on the stack, see bpf_reg_state::buf, is
 * not seen as an access to the stack. That's fine as long as nothing is tracked in the buffer.
 * The output of helpers and kfuncs is not tracked. Here an insn stores to [min_off, max_off)
 * of frame @frameno, a dynptr, an iterator or irq flags are made there, or the frame is gone.
 */
static void invalidate_stack_slices(struct bpf_verifier_env *env, u32 frameno,
				    int min_off, int max_off)
{
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;

	if (!env->seen_stack_slice)
		return;

	bpf_for_each_reg_in_vstate(env->cur_state, state, reg, ({
		if (base_type(reg->type) != PTR_TO_MEM || !reg->buf.size ||
		    reg->buf.frameno != frameno || reg->buf.off >= max_off ||
		    reg->buf.off + (int)reg->buf.size <= min_off)
			continue;
		bpf_diag_record_scrub(env, reg, BPF_DIAG_MOD_SLICE_BUF);
		mark_reg_invalid(env, reg);
	}));
}

/* check_stack_write dispatches to check_stack_write_fixed_off or
 * check_stack_write_var_off.
 *
 * 'reg' is the register used as a pointer into the stack.
 * 'value_regno' is the register whose value we're writing to the stack. It can
 * be -1, meaning that we're not writing from a register.
 *
 * The caller must ensure that the offset falls within the maximum stack size.
 */
static int check_stack_write(struct bpf_verifier_env *env,
			     struct bpf_reg_state *reg, int off, int size,
			     int value_regno, int insn_idx)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int min_off = reg_smin(reg) + off;
	int max_off = reg_smax(reg) + off + size;
	int err;

	if (state != cur_func(env))
		cur_func(env)->fault_edge = false;
	if (tnum_is_const(reg->var_off)) {
		off += reg->var_off.value;
		err = check_stack_write_fixed_off(env, state, off, size,
						  value_regno, insn_idx);
	} else {
		/* Variable offset stack reads need more conservative handling
		 * than fixed offset ones.
		 */
		err = check_stack_write_var_off(env, state,
						reg, off, size,
						value_regno, insn_idx);
	}
	/* After the write is modelled: the insn may store a slice to its own buffer. */
	invalidate_stack_slices(env, state->frameno, min_off, max_off);
	return err;
}

/*
 * The function that is verified on its own has no caller to look at. Its incoming
 * arguments are in its stack_arg_regs until it is done with loading them.
 */
static void end_stack_arg_loads(struct bpf_verifier_env *env, struct bpf_func_state *state)
{
	int i;

	if (state->no_stack_arg_load)
		return;
	state->no_stack_arg_load = true;
	if (state->frameno)
		return;
	for (i = 0; i < state->out_stack_arg_cnt; i++)
		bpf_mark_reg_not_init(env, &state->stack_arg_regs[i]);
}

/*
 * Write a value to the outgoing stack arg area.
 * off is a negative offset from r11 (e.g. -8 for arg6, -16 for arg7).
 */
static int check_stack_arg_write(struct bpf_verifier_env *env, struct bpf_func_state *state,
				 int off, struct bpf_reg_state *value_reg)
{
	int max_stack_arg_regs = MAX_STACK_ARG_SLOTS;
	struct bpf_subprog_info *subprog = &env->subprog_info[state->subprogno];
	int spi = -off / BPF_REG_SIZE - 1;
	struct bpf_reg_state *arg;
	int err;

	/* BTF is not needed for stack arguments, so ask here. There is no load without a store. */
	if (!bpf_jit_supports_stack_args()) {
		verbose(env, "JIT does not support stack arguments\n");
		return -EOPNOTSUPP;
	}

	if (spi >= max_stack_arg_regs) {
		verbose(env, "stack arg write offset %d exceeds max %d stack args\n",
			off, max_stack_arg_regs);
		return -EINVAL;
	}

	end_stack_arg_loads(env, state);
	err = grow_stack_arg_slots(env, state, spi + 1);
	if (err)
		return err;

	/* Track the max outgoing stack arg slot count. */
	if (spi + 1 > subprog->max_out_stack_arg_cnt && !env->cur_state->speculative)
		subprog->max_out_stack_arg_cnt = spi + 1;

	arg = &state->stack_arg_regs[spi];
	bpf_diag_mod_begin(env, arg, value_reg, BPF_DIAG_MOD_WRITE);

	if (value_reg) {
		state->stack_arg_regs[spi] = *value_reg;
	} else {
		/* BPF_ST: store immediate, treat as scalar */
		arg->type = SCALAR_VALUE;
		__mark_reg_known(arg, env->prog->insnsi[env->insn_idx].imm);
	}
	bpf_diag_mod_end(env);
	return 0;
}

/*
 * Read a value from the incoming stack arg area.
 * off is a positive offset from r11 (e.g. +8 for arg6, +16 for arg7).
 */
static int check_stack_arg_read(struct bpf_verifier_env *env, struct bpf_func_state *state,
				int off, int dst_regno)
{
	struct bpf_subprog_info *subprog = &env->subprog_info[state->subprogno];
	struct bpf_verifier_state *vstate = env->cur_state;
	int spi = off / BPF_REG_SIZE - 1;
	struct bpf_func_state *caller, *cur;
	struct bpf_reg_state *arg;

	if (state->no_stack_arg_load) {
		verbose(env, "r11 load must be before any r11 store or call insn\n");
		return -EINVAL;
	}

	if (spi + 1 > bpf_in_stack_arg_cnt(subprog)) {
		verbose(env, "invalid read from stack arg off %d depth %d\n",
			off, bpf_in_stack_arg_cnt(subprog) * BPF_REG_SIZE);
		return -EACCES;
	}

	caller = vstate->frame[vstate->curframe ? vstate->curframe - 1 : 0];
	arg = bpf_get_spilled_stack_arg(spi, caller);
	if (!arg) {
		verbose(env, "invalid read from uninitialized stack arg off %d\n", off);
		return -EACCES;
	}

	cur = vstate->frame[vstate->curframe];
	bpf_diag_mod_begin(env, &cur->regs[dst_regno], arg, BPF_DIAG_MOD_WRITE);
	cur->regs[dst_regno] = *arg;
	bpf_diag_mod_end(env);
	return 0;
}

static int check_outgoing_stack_args(struct bpf_verifier_env *env, struct bpf_func_state *caller,
				     int nargs, const char *callee_name, const struct btf *btf,
				     const struct btf_param *args)
{
	int i, spi;

	for (i = MAX_BPF_FUNC_REG_ARGS; i < nargs; i++) {
		spi = i - MAX_BPF_FUNC_REG_ARGS;
		if (spi >= caller->out_stack_arg_cnt ||
		    caller->stack_arg_regs[spi].type == NOT_INIT) {
			const char *arg_name = NULL;

			if (args && args[i].name_off)
				arg_name = btf_name_by_offset(btf, args[i].name_off);
			verbose(env, "callee expects %d args, stack arg%d is not initialized\n",
				nargs, spi + 1);
			bpf_diag_stack_arg_uninit(env, env->insn_idx, nargs, spi,
						  callee_name, arg_name);
			return -EINVAL;
		}
	}

	return 0;
}

static struct bpf_reg_state *get_func_arg_reg(struct bpf_func_state *caller,
					      struct bpf_reg_state *regs, int arg)
{
	if (arg < MAX_BPF_FUNC_REG_ARGS)
		return &regs[arg + 1];

	return &caller->stack_arg_regs[arg - MAX_BPF_FUNC_REG_ARGS];
}

static int check_map_access_type(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				 int off, int size, enum bpf_access_type type)
{
	struct bpf_map *map = reg->map_ptr;
	u32 cap = bpf_map_flags_to_cap(map);

	if (type == BPF_WRITE && !(cap & BPF_MAP_CAN_WRITE)) {
		verbose(env, "write into map forbidden, value_size=%d off=%lld size=%d\n",
			map->value_size, reg_smin(reg) + off, size);
		return -EACCES;
	}

	if (type == BPF_READ && !(cap & BPF_MAP_CAN_READ)) {
		verbose(env, "read from map forbidden, value_size=%d off=%lld size=%d\n",
			map->value_size, reg_smin(reg) + off, size);
		return -EACCES;
	}

	return 0;
}

/* check read/write into memory region (e.g., map value, ringbuf sample, etc) */
static int __check_mem_access(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
			      int off, int size, u32 mem_size,
			      bool zero_size_allowed)
{
	bool size_ok = size > 0 || (size == 0 && zero_size_allowed);

	if (off >= 0 && size_ok && (u64)off + size <= mem_size)
		return 0;

	switch (reg->type) {
	case PTR_TO_MAP_KEY:
		verbose(env, "invalid access to map key, key_size=%d off=%d size=%d\n",
			mem_size, off, size);
		break;
	case PTR_TO_MAP_VALUE:
		verbose(env, "invalid access to map value, value_size=%d off=%d size=%d\n",
			mem_size, off, size);
		break;
	case PTR_TO_PACKET:
	case PTR_TO_PACKET_META:
	case PTR_TO_PACKET_END:
		verbose(env, "invalid access to packet, off=%d size=%d, %s(id=%d,off=%d,r=%d)\n",
			off, size, reg_arg_name(env, argno), reg->id, off, mem_size);
		break;
	case PTR_TO_CTX:
		verbose(env, "invalid access to context, ctx_size=%d off=%d size=%d\n",
			mem_size, off, size);
		break;
	case PTR_TO_MEM:
	default:
		verbose(env, "invalid access to memory, mem_size=%u off=%d size=%d\n",
			mem_size, off, size);
	}

	return -EACCES;
}

/* check read/write into a memory region with possible variable offset */
static int check_mem_region_access(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
				   int off, int size, u32 mem_size,
				   bool zero_size_allowed)
{
	const char *proof = "";
	const char *start;
	s64 max_start, max_end;
	int err;

	/* We may have adjusted the register pointing to memory region, so we
	 * need to try adding each of min_value and max_value to off
	 * to make sure our theoretical access will be safe.
	 *
	 * The minimum value is only important with signed
	 * comparisons where we can't assume the floor of a
	 * value is 0.  If we are using signed variables for our
	 * index'es we need to make sure that whatever we use
	 * will have a set floor within our range.
	 */
	if (reg_smin(reg) < 0 &&
	    (reg_smin(reg) == S64_MIN ||
	     (off + reg_smin(reg) != (s64)(s32)(off + reg_smin(reg))) ||
	      reg_smin(reg) + off < 0)) {
		verbose(env, "%s min value is negative, either use unsigned index or do a if (index >=0) check.\n",
			reg_arg_name(env, argno));
		err = -EACCES;
		if (bpf_diag_enabled(env)) {
			start = bpf_diag_fmt_s64_sum(env, reg_smin(reg), off);
			proof = bpf_diag_fmt(
				env, "the minimal bound for a memory access is a negative value: %s",
				start);
		}
		goto report_error;
	}

	err = __check_mem_access(env, reg, argno, reg_smin(reg) + off, size,
				 mem_size, zero_size_allowed);
	if (err) {
		verbose(env, "%s min value is outside of the allowed memory range\n",
			reg_arg_name(env, argno));
		if (bpf_diag_enabled(env)) {
			start = bpf_diag_fmt_s64_sum(env, reg_smin(reg), off);
			proof = bpf_diag_fmt(
				env, "the minimal bound for a memory access is %s and is outside of the object of size %u",
				start, mem_size);
		}
		goto report_error;
	}

	/* If we haven't set a max value then we need to bail since we can't be
	 * sure we won't do bad things.
	 * If reg_umax(reg) + off could overflow, treat that as unbounded too.
	 */
	if (reg_umax(reg) >= BPF_MAX_VAR_OFF) {
		verbose(env, "%s unbounded memory access, make sure to bounds check any such access\n",
			reg_arg_name(env, argno));
		err = -EACCES;
		if (bpf_diag_enabled(env))
			proof = bpf_diag_fmt(
				env, "the maximal bound for a memory access is %llu and exceeds maximum allowed offset of %u",
				reg_umax(reg), BPF_MAX_VAR_OFF);
		goto report_error;
	}

	err = __check_mem_access(env, reg, argno, reg_umax(reg) + off, size,
				 mem_size, zero_size_allowed);
	if (err) {
		verbose(env, "%s max value is outside of the allowed memory range\n",
			reg_arg_name(env, argno));
		if (bpf_diag_enabled(env)) {
			max_start = (s64)reg_umax(reg) + off;
			max_end = max_start + size;
			proof = bpf_diag_fmt(
				env, "the maximal bound for a memory access is %lld: start %lld + access_size %d, beyond object_size %u",
				max_end, max_start, size, mem_size);
		}
		goto report_error;
	}

	return 0;

report_error:
	bpf_diag_mem_bounds(env, env->insn_idx, reg_from_argno(argno),
			    reg_arg_name(env, argno), reg_type_str(env, reg->type), proof,
			    off, size, mem_size, reg);
	return err;
}

static int __check_ptr_off_reg(struct bpf_verifier_env *env,
			       const struct bpf_reg_state *reg, argno_t argno,
			       bool fixed_off_ok)
{
	/* Access to this pointer-typed register or passing it to a helper
	 * is only allowed in its original, unmodified form.
	 */

	if (!tnum_is_const(reg->var_off)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env, "variable %s access var_off=%s disallowed\n",
			reg_type_str(env, reg->type), tn_buf);
		return -EACCES;
	}

	if (reg_smin(reg) < 0) {
		verbose(env, "negative offset %s ptr %s off=%lld disallowed\n",
			reg_type_str(env, reg->type), reg_arg_name(env, argno), reg->var_off.value);
		return -EACCES;
	}

	if (!fixed_off_ok && reg->var_off.value != 0) {
		verbose(env, "dereference of modified %s ptr %s off=%lld disallowed\n",
			reg_type_str(env, reg->type), reg_arg_name(env, argno), reg->var_off.value);
		bpf_diag_invalid_deref(env, env->insn_idx, reg_from_argno(argno),
				       reg_arg_name(env, argno), reg,
					      BPF_DIAG_DEREF_MODIFIED_PTR, reg->var_off.value);
		return -EACCES;
	}

	return 0;
}

static int check_ptr_off_reg(struct bpf_verifier_env *env,
		             const struct bpf_reg_state *reg, int regno)
{
	return __check_ptr_off_reg(env, reg, argno_from_reg(regno), false);
}

static int map_kptr_match_type(struct bpf_verifier_env *env,
			       struct btf_field *kptr_field,
			       struct bpf_reg_state *reg, u32 regno)
{
	const char *targ_name = btf_type_name(kptr_field->kptr.btf, kptr_field->kptr.btf_id);
	int perm_flags;
	const char *reg_name = "";

	if (base_type(reg->type) != PTR_TO_BTF_ID)
		goto bad_type;

	if (btf_is_kernel(reg->btf)) {
		perm_flags = PTR_MAYBE_NULL | PTR_TRUSTED | MEM_RCU;

		/* Only unreferenced case accepts untrusted pointers */
		if (kptr_field->type == BPF_KPTR_UNREF)
			perm_flags |= PTR_UNTRUSTED;
	} else {
		perm_flags = PTR_MAYBE_NULL | MEM_ALLOC;
		if (kptr_field->type == BPF_KPTR_PERCPU)
			perm_flags |= MEM_PERCPU;
	}

	if (type_flag(reg->type) & ~perm_flags)
		goto bad_type;

	/*
	 * A BPF_KPTR_PERCPU field is read back as MEM_PERCPU, so the value
	 * stored in it must carry the same flag.
	 */
	if ((kptr_field->type == BPF_KPTR_PERCPU) != !!(reg->type & MEM_PERCPU))
		goto bad_type;

	/* We need to verify reg->type and reg->btf, before accessing reg->btf */
	reg_name = btf_type_name(reg->btf, reg->btf_id);

	/* For ref_ptr case, release function check should ensure we get one
	 * referenced PTR_TO_BTF_ID, and that its fixed offset is 0. For the
	 * normal store of unreferenced kptr, we must ensure var_off is zero.
	 * Since ref_ptr cannot be accessed directly by BPF insns, check for
	 * reg->id is not needed here.
	 */
	if (__check_ptr_off_reg(env, reg, argno_from_reg(regno), true))
		return -EACCES;

	/* A full type match is needed, as BTF can be vmlinux, module or prog BTF, and
	 * we also need to take into account the reg->var_off.
	 *
	 * We want to support cases like:
	 *
	 * struct foo {
	 *         struct bar br;
	 *         struct baz bz;
	 * };
	 *
	 * struct foo *v;
	 * v = func();	      // PTR_TO_BTF_ID
	 * val->foo = v;      // reg->var_off is zero, btf and btf_id match type
	 * val->bar = &v->br; // reg->var_off is still zero, but we need to retry with
	 *                    // first member type of struct after comparison fails
	 * val->baz = &v->bz; // reg->var_off is non-zero, so struct needs to be walked
	 *                    // to match type
	 *
	 * In the kptr_ref case, check_func_arg_reg_off already ensures reg->var_off
	 * is zero. We must also ensure that btf_struct_ids_match does not walk
	 * the struct to match type against first member of struct, i.e. reject
	 * second case from above. Hence, when type is BPF_KPTR_REF, we set
	 * strict mode to true for type match.
	 */
	if (!btf_struct_ids_match(&env->log, reg->btf, reg->btf_id, reg->var_off.value,
				  kptr_field->kptr.btf, kptr_field->kptr.btf_id,
				  kptr_field->type != BPF_KPTR_UNREF,
				  !type_is_alloc(reg->type)))
		goto bad_type;
	return 0;
bad_type:
	verbose(env, "invalid kptr access, R%d type=%s%s ", regno,
		reg_type_str(env, reg->type), reg_name);
	verbose(env, "expected=%s%s", reg_type_str(env, PTR_TO_BTF_ID), targ_name);
	bpf_note_needs_ptr(env, reg);
	if (kptr_field->type == BPF_KPTR_UNREF)
		verbose(env, " or %s%s\n", reg_type_str(env, PTR_TO_BTF_ID | PTR_UNTRUSTED),
			targ_name);
	else
		verbose(env, "\n");
	return -EINVAL;
}

static bool in_sleepable(struct bpf_verifier_env *env)
{
	return env->cur_state->in_sleepable;
}

/* The non-sleepable programs and sleepable programs with explicit bpf_rcu_read_lock()
 * can dereference RCU protected pointers and result is PTR_TRUSTED.
 */
static bool in_rcu_cs(struct bpf_verifier_env *env)
{
	return env->cur_state->active_rcu_locks ||
	       env->cur_state->active_preempt_locks ||
	       env->cur_state->active_locks ||
	       env->cur_state->active_irq_id ||
	       !in_sleepable(env);
}

/* Once GCC supports btf_type_tag the following mechanism will be replaced with tag check */
BTF_SET_START(rcu_protected_types)
#ifdef CONFIG_NET
BTF_ID(struct, prog_test_ref_kfunc)
#endif
#ifdef CONFIG_CGROUPS
BTF_ID(struct, cgroup)
#endif
#ifdef CONFIG_BPF_JIT
BTF_ID(struct, bpf_cpumask)
#endif
BTF_ID(struct, task_struct)
#ifdef CONFIG_BPF_CRYPTO
BTF_ID(struct, bpf_crypto_ctx)
#endif
#ifdef CONFIG_INET
BTF_ID(struct, bpf_ksock)
#endif
BTF_SET_END(rcu_protected_types)

static bool rcu_protected_object(const struct btf *btf, u32 btf_id)
{
	if (!btf_is_kernel(btf))
		return true;
	return btf_id_set_contains(&rcu_protected_types, btf_id);
}

static struct btf_record *kptr_pointee_btf_record(struct btf_field *kptr_field)
{
	struct btf_struct_meta *meta;

	if (btf_is_kernel(kptr_field->kptr.btf))
		return NULL;

	meta = btf_find_struct_meta(kptr_field->kptr.btf,
				    kptr_field->kptr.btf_id);

	return meta ? meta->record : NULL;
}

static bool rcu_safe_kptr(const struct btf_field *field)
{
	const struct btf_field_kptr *kptr = &field->kptr;

	return field->type == BPF_KPTR_PERCPU ||
	       (field->type == BPF_KPTR_REF && rcu_protected_object(kptr->btf, kptr->btf_id));
}

static u32 btf_ld_kptr_type(struct bpf_verifier_env *env, struct btf_field *kptr_field)
{
	struct btf_record *rec;
	u32 ret;

	ret = PTR_MAYBE_NULL;
	if (rcu_safe_kptr(kptr_field) && in_rcu_cs(env)) {
		ret |= MEM_RCU;
		if (kptr_field->type == BPF_KPTR_PERCPU)
			ret |= MEM_PERCPU;
		else if (!btf_is_kernel(kptr_field->kptr.btf))
			ret |= MEM_ALLOC;

		rec = kptr_pointee_btf_record(kptr_field);
		if (rec && btf_record_has_field(rec, BPF_GRAPH_NODE))
			ret |= NON_OWN_REF;
	} else {
		ret |= PTR_UNTRUSTED;
	}

	return ret;
}

static int mark_uptr_ld_reg(struct bpf_verifier_env *env, u32 regno,
			    struct btf_field *field)
{
	struct bpf_reg_state *reg;
	const struct btf_type *t;

	t = btf_type_by_id(field->kptr.btf, field->kptr.btf_id);
	mark_reg_known_zero(env, cur_regs(env), regno);
	reg = reg_state(env, regno);
	reg->type = PTR_TO_MEM | PTR_MAYBE_NULL;
	reg->mem_size = t->size;
	reg->id = bpf_new_id(env);

	return 0;
}

static int check_map_kptr_access(struct bpf_verifier_env *env,
				 int value_regno, int insn_idx,
				 struct btf_field *kptr_field)
{
	struct bpf_insn *insn = &env->prog->insnsi[insn_idx];
	int class = BPF_CLASS(insn->code);
	struct bpf_reg_state *val_reg;
	int ret;

	/* Things we already checked for in check_map_access and caller:
	 *  - Reject cases where variable offset may touch kptr
	 *  - size of access (must be BPF_DW)
	 *  - tnum_is_const(reg->var_off)
	 *  - kptr_field->offset == off + reg->var_off.value
	 */
	/* Only BPF_[LDX,STX,ST] | BPF_MEM | BPF_DW is supported */
	if (BPF_MODE(insn->code) != BPF_MEM) {
		verbose(env, "kptr in map can only be accessed using BPF_MEM instruction mode\n");
		return -EACCES;
	}

	/* We only allow loading referenced kptr, since it will be marked as
	 * untrusted, similar to unreferenced kptr.
	 */
	if (class != BPF_LDX &&
	    (kptr_field->type == BPF_KPTR_REF || kptr_field->type == BPF_KPTR_PERCPU)) {
		verbose(env, "store to referenced kptr disallowed\n");
		return -EACCES;
	}
	if (class != BPF_LDX && kptr_field->type == BPF_UPTR) {
		verbose(env, "store to uptr disallowed\n");
		return -EACCES;
	}

	if (class == BPF_LDX) {
		if (kptr_field->type == BPF_UPTR)
			return mark_uptr_ld_reg(env, value_regno, kptr_field);

		/* We can simply mark the value_regno receiving the pointer
		 * value from map as PTR_TO_BTF_ID, with the correct type.
		 */
		ret = mark_btf_ld_reg(env, cur_regs(env), value_regno, PTR_TO_BTF_ID,
				      kptr_field->kptr.btf, kptr_field->kptr.btf_id,
				      btf_ld_kptr_type(env, kptr_field));
		if (ret < 0)
			return ret;
	} else if (class == BPF_STX) {
		val_reg = reg_state(env, value_regno);
		if (bpf_register_is_null(val_reg))
			return 0;
		if (map_kptr_match_type(env, kptr_field, val_reg, value_regno))
			return -EACCES;
	} else if (class == BPF_ST) {
		if (insn->imm) {
			verbose(env, "BPF_ST imm must be 0 when storing to kptr at off=%u\n",
				kptr_field->offset);
			return -EACCES;
		}
	} else {
		verbose(env, "kptr in map can only be accessed using BPF_LDX/BPF_STX/BPF_ST\n");
		return -EACCES;
	}
	return 0;
}

/*
 * Return the size of the memory region accessible from a pointer to map value.
 * For INSN_ARRAY maps whole bpf_insn_array->ips array is accessible.
 */
static u32 map_mem_size(const struct bpf_map *map)
{
	if (map->map_type == BPF_MAP_TYPE_INSN_ARRAY)
		return map->max_entries * sizeof(long);

	return map->value_size;
}

/* check read/write into a map element with possible variable offset */
static int check_map_access(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
			    int off, int size, bool zero_size_allowed,
			    enum bpf_access_src src)
{
	struct bpf_map *map = reg->map_ptr;
	u32 mem_size = map_mem_size(map);
	struct btf_record *rec;
	int err, i;

	err = check_mem_region_access(env, reg, argno, off, size, mem_size, zero_size_allowed);
	if (err)
		return err;

	if (IS_ERR_OR_NULL(map->record))
		return 0;
	rec = map->record;
	/* If any part of a field can be touched by load/store, reject this program. */
	for (i = btf_record_first_field(rec, reg_smin(reg) + off);
	     i < rec->cnt && rec->fields[i].offset < reg_umax(reg) + off + size; i++) {
		struct btf_field *field = &rec->fields[i];
		u32 p = field->offset;

		switch (field->type) {
		case BPF_KPTR_UNREF:
		case BPF_KPTR_REF:
		case BPF_KPTR_PERCPU:
		case BPF_UPTR:
			if (src != ACCESS_DIRECT) {
				verbose(env, "%s cannot be accessed indirectly by helper\n",
					btf_field_type_name(field->type));
				return -EACCES;
			}
			if (!tnum_is_const(reg->var_off)) {
				verbose(env, "%s access cannot have variable offset\n",
					btf_field_type_name(field->type));
				return -EACCES;
			}
			if (p != off + reg->var_off.value) {
				verbose(env, "%s access misaligned expected=%u off=%llu\n",
					btf_field_type_name(field->type),
					p, off + reg->var_off.value);
				return -EACCES;
			}
			if (size != bpf_size_to_bytes(BPF_DW)) {
				verbose(env, "%s access size must be BPF_DW\n",
					btf_field_type_name(field->type));
				return -EACCES;
			}
			break;
		default:
			verbose(env, "%s cannot be accessed directly by load/store\n",
				btf_field_type_name(field->type));
			return -EACCES;
		}
	}
	return 0;
}

static bool may_access_direct_pkt_data(struct bpf_verifier_env *env,
			       const struct bpf_call_arg_meta *meta,
			       enum bpf_access_type t)
{
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);

	switch (prog_type) {
	/* Program types only with direct read access go here! */
	case BPF_PROG_TYPE_LWT_IN:
	case BPF_PROG_TYPE_LWT_OUT:
	case BPF_PROG_TYPE_LWT_SEG6LOCAL:
	case BPF_PROG_TYPE_SK_REUSEPORT:
	case BPF_PROG_TYPE_FLOW_DISSECTOR:
	case BPF_PROG_TYPE_CGROUP_SKB:
		if (t == BPF_WRITE)
			return false;
		fallthrough;

	/* Program types with direct read + write access go here! */
	case BPF_PROG_TYPE_SCHED_CLS:
	case BPF_PROG_TYPE_SCHED_ACT:
	case BPF_PROG_TYPE_XDP:
	case BPF_PROG_TYPE_LWT_XMIT:
	case BPF_PROG_TYPE_SK_SKB:
	case BPF_PROG_TYPE_SK_MSG:
		if (meta && !meta->btf && meta->func_id)
			return meta->fn->pkt_access;

		if (t == BPF_WRITE)
			env->seen_direct_write = true;
		return true;

	case BPF_PROG_TYPE_CGROUP_SOCKOPT:
		if (t == BPF_WRITE)
			env->seen_direct_write = true;

		return true;

	default:
		return false;
	}
}

static int check_packet_access(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno, int off,
			       int size, bool zero_size_allowed)
{
	int err;

	if (reg->range < 0) {
		verbose(env, "%s offset is outside of the packet\n", reg_arg_name(env, argno));
		return -EINVAL;
	}

	err = check_mem_region_access(env, reg, argno, off, size, reg->range, zero_size_allowed);
	if (err)
		return err;

	/* __check_mem_access has made sure "off + size - 1" is within u16.
	 * reg_umax(reg) can't be bigger than MAX_PACKET_OFF which is 0xffff,
	 * otherwise find_good_pkt_pointers would have refused to set range info
	 * that __check_mem_access would have rejected this pkt access.
	 * Therefore, "off + reg_umax(reg) + size - 1" won't overflow u32.
	 */
	env->prog->aux->max_pkt_offset =
		max_t(u32, env->prog->aux->max_pkt_offset,
		      off + reg_umax(reg) + size - 1);

	return 0;
}

static bool is_var_ctx_off_allowed(struct bpf_prog *prog)
{
	return resolve_prog_type(prog) == BPF_PROG_TYPE_SYSCALL;
}

/* The id of the reference that came with __ref argument @arg. 0 if there is none. */
static u32 ctx_arg_ref_id(const struct bpf_verifier_state *st, u32 arg)
{
	u32 i;

	for (i = 0; arg && i < st->acquired_refs; i++)
		if (st->refs[i].type == REF_TYPE_PTR && st->refs[i].ctx_arg == arg)
			return st->refs[i].id;
	return 0;
}

/* check access to 'struct bpf_context' fields.  Supports fixed offsets only */
static int __check_ctx_access(struct bpf_verifier_env *env, int insn_idx, int off, int size,
			      enum bpf_access_type t, struct bpf_insn_access_aux *info)
{
	if (env->ops->is_valid_access &&
	    env->ops->is_valid_access(off, size, t, env->prog, info)) {
		/* A non zero info.ctx_field_size indicates that this field is a
		 * candidate for later verifier transformation to load the whole
		 * field and then apply a mask when accessed with a narrower
		 * access than actual ctx access size. A zero info.ctx_field_size
		 * will only allow for whole field access and rejects any other
		 * type of narrower access.
		 */
		if (base_type(info->reg_type) == PTR_TO_BTF_ID) {
			if (info->ref_arg && !ctx_arg_ref_id(env->cur_state, info->ref_arg)) {
				verbose(env, "invalid bpf_context access off=%d. Reference may already be released\n",
					off);
				return -EACCES;
			}
		} else {
			env->insn_aux_data[insn_idx].ctx_field_size = info->ctx_field_size;
		}
		/* remember the offset of last byte accessed in ctx */
		if (env->prog->aux->max_ctx_offset < off + size)
			env->prog->aux->max_ctx_offset = off + size;
		return 0;
	}

	verbose(env, "invalid bpf_context access off=%d size=%d\n", off, size);
	return -EACCES;
}

/* @reg gets the value that @info describes. A pointer has no offset. */
static void mark_ctx_reg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			 const struct bpf_insn_access_aux *info)
{
	if (info->reg_type == SCALAR_VALUE) {
		bpf_mark_reg_unknown(reg);
		return;
	}
	__mark_reg_known_zero(reg);
	if (base_type(info->reg_type) == PTR_TO_BTF_ID) {
		reg->btf = info->btf;
		reg->btf_id = info->btf_id;
		reg->id = ctx_arg_ref_id(env->cur_state, info->ref_arg);
	} else if (base_type(info->reg_type) == PTR_TO_MEM) {
		reg->mem_size = info->mem_size;
	}
	if (type_may_be_null(info->reg_type) && !reg->id)
		reg->id = bpf_new_id(env);
	reg->type = info->reg_type;
}

static int check_ctx_access(struct bpf_verifier_env *env, int insn_idx, struct bpf_reg_state *reg, argno_t argno,
			    int off, int access_size, enum bpf_access_type t,
			    struct bpf_insn_access_aux *info)
{
	/*
	 * Program types that don't rewrite ctx accesses can safely
	 * dereference ctx pointers with fixed offsets.
	 */
	bool var_off_ok = is_var_ctx_off_allowed(env->prog);
	bool fixed_off_ok = !env->ops->convert_ctx_access;
	int err;

	if (var_off_ok)
		err = check_mem_region_access(env, reg, argno, off, access_size, U16_MAX, false);
	else
		err = __check_ptr_off_reg(env, reg, argno, fixed_off_ok);
	if (err)
		return err;
	off += reg_umax(reg);

	err = __check_ctx_access(env, insn_idx, off, access_size, t, info);
	if (err)
		verbose_linfo(env, insn_idx, "; ");
	return err;
}

static int check_flow_keys_access(struct bpf_verifier_env *env,
				  struct bpf_reg_state *reg, argno_t argno,
				  int off, int size)
{
	/* Only a constant offset is allowed here; fold it into off. */
	if (!tnum_is_const(reg->var_off)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env, "%s invalid variable offset to flow keys: off=%d, var_off=%s\n",
			reg_arg_name(env, argno), off, tn_buf);
		return -EACCES;
	}
	off += reg->var_off.value;

	if (size < 0 || off < 0 ||
	    (u64)off + size > sizeof(struct bpf_flow_keys)) {
		verbose(env, "invalid access to flow keys off=%d size=%d\n",
			off, size);
		return -EACCES;
	}
	return 0;
}

static int check_sock_access(struct bpf_verifier_env *env, int insn_idx,
			     struct bpf_reg_state *reg, argno_t argno, int off, int size,
			     enum bpf_access_type t)
{
	struct bpf_insn_access_aux info = {};
	bool valid;

	if (reg_smin(reg) < 0) {
		verbose(env, "%s min value is negative, either use unsigned index or do a if (index >=0) check.\n",
			reg_arg_name(env, argno));
		return -EACCES;
	}

	switch (reg->type) {
	case PTR_TO_SOCK_COMMON:
		valid = bpf_sock_common_is_valid_access(off, size, t, &info);
		break;
	case PTR_TO_SOCKET:
		valid = bpf_sock_is_valid_access(off, size, t, &info);
		break;
	case PTR_TO_TCP_SOCK:
		valid = bpf_tcp_sock_is_valid_access(off, size, t, &info);
		break;
	case PTR_TO_XDP_SOCK:
		valid = bpf_xdp_sock_is_valid_access(off, size, t, &info);
		break;
	default:
		valid = false;
	}

	if (valid) {
		env->insn_aux_data[insn_idx].ctx_field_size =
			info.ctx_field_size;
		return 0;
	}

	verbose(env, "%s invalid %s access off=%d size=%d\n",
		reg_arg_name(env, argno), reg_type_str(env, reg->type), off, size);

	return -EACCES;
}

static bool is_pointer_value(struct bpf_verifier_env *env, int regno)
{
	return __is_pointer_value(env->allow_ptr_leaks, reg_state(env, regno));
}

static bool is_ctx_reg(struct bpf_verifier_env *env, int regno)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	return reg->type == PTR_TO_CTX;
}

static bool is_sk_reg(struct bpf_verifier_env *env, int regno)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	return type_is_sk_pointer(reg->type);
}

static bool is_pkt_reg(struct bpf_verifier_env *env, int regno)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	return type_is_pkt_pointer(reg->type);
}

static bool is_flow_key_reg(struct bpf_verifier_env *env, int regno)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	/* Separate to is_ctx_reg() since we still want to allow BPF_ST here. */
	return reg->type == PTR_TO_FLOW_KEYS;
}

static bool is_arena_reg(struct bpf_verifier_env *env, int regno)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	return reg->type == PTR_TO_ARENA;
}

static bool is_load_acq_unsafe(struct bpf_verifier_env *env, int regno,
			       struct bpf_insn *insn)
{
	const struct bpf_reg_state *reg = reg_state(env, regno);

	/*
	 * A BPF_LOAD_ACQ is not rewritten to a BPF_PROBE_MEM load by the
	 * verifier, unlike a regular BPF_LDX. The JIT would emit a plain load
	 * with no exception table entry, so a fault (e.g. NULL deref) crashes
	 * the kernel instead of being handled. Reject the source pointer types
	 * that would have needed that protection, the remaining ones stay
	 * allowed.
	 */
	return insn->imm == BPF_LOAD_ACQ && bpf_may_fault_on_deref(reg->type);
}

/* Return false if @regno contains a pointer whose type isn't supported for
 * atomic instruction @insn.
 */
static bool atomic_ptr_type_ok(struct bpf_verifier_env *env, int regno,
			       struct bpf_insn *insn)
{
	if (is_ctx_reg(env, regno))
		return false;
	if (is_pkt_reg(env, regno))
		return false;
	if (is_flow_key_reg(env, regno))
		return false;
	if (is_sk_reg(env, regno))
		return false;
	if (is_arena_reg(env, regno))
		return bpf_jit_supports_insn(insn, true);
	if (is_load_acq_unsafe(env, regno, insn))
		return false;
	return true;
}

static u32 *reg2btf_ids[__BPF_REG_TYPE_MAX] = {
#ifdef CONFIG_NET
	[PTR_TO_SOCKET] = &btf_sock_ids[BTF_SOCK_TYPE_SOCK],
	[PTR_TO_SOCK_COMMON] = &btf_sock_ids[BTF_SOCK_TYPE_SOCK_COMMON],
	[PTR_TO_TCP_SOCK] = &btf_sock_ids[BTF_SOCK_TYPE_TCP],
#endif
	[CONST_PTR_TO_MAP] = btf_bpf_map_id,
};

static bool is_trusted_reg_type(struct bpf_verifier_env *env,
				const struct bpf_reg_state *reg,
				enum bpf_reg_type type)
{
	/* A referenced register is always trusted. */
	if (reg_is_referenced(env, reg))
		return true;

	/* Types listed in the reg2btf_ids are always trusted */
	if (reg2btf_ids[base_type(type)] &&
	    !bpf_type_has_unsafe_modifiers(type))
		return true;

	/* If a register is not referenced, it is trusted if it has the
	 * MEM_ALLOC or PTR_TRUSTED type modifiers, and no others. Some of the
	 * other type modifiers may be safe, but we elect to take an opt-in
	 * approach here as some (e.g. PTR_UNTRUSTED and PTR_MAYBE_NULL) are
	 * not.
	 *
	 * Eventually, we should make PTR_TRUSTED the single source of truth
	 * for whether a register is trusted.
	 */
	return type_flag(type) & BPF_REG_TRUSTED_MODIFIERS &&
	       !bpf_type_has_unsafe_modifiers(type);
}

static bool is_trusted_reg(struct bpf_verifier_env *env,
			   const struct bpf_reg_state *reg)
{
	return is_trusted_reg_type(env, reg, reg->type);
}

static bool is_rcu_reg(const struct bpf_reg_state *reg)
{
	return reg->type & MEM_RCU;
}

static void clear_trusted_flags(enum bpf_type_flag *flag)
{
	*flag &= ~(BPF_REG_TRUSTED_MODIFIERS | MEM_RCU);
}

static int check_pkt_ptr_alignment(struct bpf_verifier_env *env,
				   const struct bpf_reg_state *reg,
				   int off, int size, bool strict)
{
	struct tnum reg_off;
	int ip_align;

	/* Byte size accesses are always allowed. */
	if (!strict || size == 1)
		return 0;

	/* For platforms that do not have a Kconfig enabling
	 * CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS the value of
	 * NET_IP_ALIGN is universally set to '2'.  And on platforms
	 * that do set CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS, we get
	 * to this code only in strict mode where we want to emulate
	 * the NET_IP_ALIGN==2 checking.  Therefore use an
	 * unconditional IP align value of '2'.
	 */
	ip_align = 2;

	reg_off = tnum_add(reg->var_off, tnum_const(ip_align + off));
	if (!tnum_is_aligned(reg_off, size)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env,
			"misaligned packet access off %d+%s+%d size %d\n",
			ip_align, tn_buf, off, size);
		return -EACCES;
	}

	return 0;
}

static int check_generic_ptr_alignment(struct bpf_verifier_env *env,
				       const struct bpf_reg_state *reg,
				       const char *pointer_desc,
				       int off, int size, bool strict)
{
	struct tnum reg_off;

	/* Byte size accesses are always allowed. */
	if (!strict || size == 1)
		return 0;

	reg_off = tnum_add(reg->var_off, tnum_const(off));
	if (!tnum_is_aligned(reg_off, size)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env, "misaligned %saccess off %s+%d size %d\n",
			pointer_desc, tn_buf, off, size);
		return -EACCES;
	}

	return 0;
}

static int check_ptr_alignment(struct bpf_verifier_env *env,
			       const struct bpf_reg_state *reg, int off,
			       int size, bool strict_alignment_once)
{
	bool strict = env->strict_alignment || strict_alignment_once;
	const char *pointer_desc = "";

	switch (reg->type) {
	case PTR_TO_PACKET:
	case PTR_TO_PACKET_META:
		/* Special case, because of NET_IP_ALIGN. Given metadata sits
		 * right in front, treat it the very same way.
		 */
		return check_pkt_ptr_alignment(env, reg, off, size, strict);
	case PTR_TO_FLOW_KEYS:
		pointer_desc = "flow keys ";
		break;
	case PTR_TO_MAP_KEY:
		pointer_desc = "key ";
		break;
	case PTR_TO_MAP_VALUE:
		pointer_desc = "value ";
		if (reg->map_ptr->map_type == BPF_MAP_TYPE_INSN_ARRAY)
			strict = true;
		break;
	case PTR_TO_CTX:
		pointer_desc = "context ";
		break;
	case PTR_TO_STACK:
		pointer_desc = "stack ";
		/* The stack spill tracking logic in check_stack_write_fixed_off()
		 * and check_stack_read_fixed_off() relies on stack accesses being
		 * aligned.
		 */
		strict = true;
		break;
	case PTR_TO_SOCKET:
		pointer_desc = "sock ";
		break;
	case PTR_TO_SOCK_COMMON:
		pointer_desc = "sock_common ";
		break;
	case PTR_TO_TCP_SOCK:
		pointer_desc = "tcp_sock ";
		break;
	case PTR_TO_XDP_SOCK:
		pointer_desc = "xdp_sock ";
		break;
	case PTR_TO_ARENA:
		return 0;
	default:
		break;
	}
	return check_generic_ptr_alignment(env, reg, pointer_desc, off, size,
					   strict);
}

static enum priv_stack_mode bpf_enable_priv_stack(struct bpf_prog *prog)
{
	if (!bpf_jit_supports_private_stack())
		return NO_PRIV_STACK;

	/*
	 * A private stack is per CPU, so a program using it must never run in two
	 * tasks at once on one CPU. Tracing, raw_tp and tracepoint programs run
	 * preemptibly, and the same program can be entered by another task on the
	 * same CPU, e.g. through a second tail-call dispatcher, or as a tracepoint
	 * program attached to both a syscall and a regular tracepoint. They always
	 * use the task's kernel stack. Kprobe multi, kprobe session and perf_event
	 * programs are serialized per CPU by bpf_prog_active, and struct_ops
	 * programs that get a private stack run with preemption disabled, see
	 * bpf_prog_enter_run_ctx(). A sleepable one can't, so it gets none.
	 */
	switch (prog->type) {
	case BPF_PROG_TYPE_KPROBE:
		/*
		 * Uprobes are preemptible and lack recursion protection. Classic
		 * kprobe and uprobe progs have no expected attach type, so enable
		 * private stacks only for kprobe.multi and kprobe.session progs.
		 */
		if (prog->expected_attach_type != BPF_TRACE_KPROBE_MULTI &&
		    prog->expected_attach_type != BPF_TRACE_KPROBE_SESSION)
			return NO_PRIV_STACK;
		fallthrough;
	case BPF_PROG_TYPE_PERF_EVENT:
		return PRIV_STACK_ADAPTIVE;
	case BPF_PROG_TYPE_STRUCT_OPS:
		/* it takes a trampoline to detect recursion */
		if (prog->aux->priv_stack_requested && !prog->sleepable &&
		    !bpf_prog_has_args(prog))
			return PRIV_STACK_ADAPTIVE;
		fallthrough;
	default:
		break;
	}

	return NO_PRIV_STACK;
}

/* Progs that run on top of other progs, whose frames are still on the stack */
static bool bpf_prog_runs_nested(struct bpf_prog *prog)
{
	switch (prog->type) {
	case BPF_PROG_TYPE_KPROBE:
	case BPF_PROG_TYPE_PERF_EVENT:
	case BPF_PROG_TYPE_TRACEPOINT:
	case BPF_PROG_TYPE_RAW_TRACEPOINT:
		return true;
	case BPF_PROG_TYPE_TRACING:
		return bpf_prog_check_recur(prog);
	default:
		return false;
	}
}

static int round_up_stack_depth(struct bpf_verifier_env *env, int stack_depth)
{
	if (env->prog->jit_requested)
		return round_up(stack_depth, 16);

	/* round up to 32-bytes, since this is granularity
	 * of interpreter stack size
	 */
	return round_up(max_t(u32, stack_depth, 1), 32);
}

enum {
	CG_LIVE		= BIT(0), /* what the kernel calls and what that gets to */
	CG_IN_CB	= BIT(1), /* callbacks and what they get to */
	CG_IN_ASYNC_CB	= BIT(2), /* async callbacks and what they get to */
	CG_IN_RECURSION	= BIT(3), /* recursive subprogs and what they get to */
	CG_TAIL_CALL	= BIT(4), /* subprogs that get to a tail call */
	CG_ARENA_SP	= BIT(5), /* subprogs that get to r12 */
	CG_CB		= BIT(6),
	CG_GLOBAL	= BIT(7),
	CG_IN_EXC_CB	= BIT(8), /* the exception callback and what it gets to */
};

#define for_each_marked_subprog(cg, s, mark) \
	for (s = 0; s < (cg)->cnt; s++) if (!((cg)->marks[s] & (mark))) {} else

/*
 * Who calls whom. It's known after the main verification pass, which finds out
 * what callx and the helpers that take callbacks call, and what is dead code.
 *
 * What follows for a subprog from its callers, or from what it calls, is computed
 * over this graph and not by a walk of one chain of calls after another: the
 * number of chains grows exponentially, and there is no end to them when subprogs
 * call themselves.
 */
static int build_call_graph(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int cnt = env->subprog_cnt, i, s, err;

	err = bpf_call_graph_init(cg, cnt);
	for (s = 0; s < cnt; s++) {
		for (i = si[s].start; i < si[s + 1].start && !err; i++)
			if (bpf_pseudo_call(insn + i) && env->insn_aux_data[i].seen)
				err = bpf_call_graph_add(cg, s, bpf_find_subprog(env,
							 i + insn[i].imm + 1));
		/* the callees of callx and the callbacks of helpers */
		for (i = si[s].callx_edge; i && !err; i = env->callx_edges[i - 1].next)
			err = bpf_call_graph_add(cg, s, env->callx_edges[i - 1].callee);
	}
	if (err)
		return err;
	bpf_call_graph_sort(cg, 0);

	for (s = 0; s < cnt; s++)
		if (si[s].main || si[s].is_async_cb)
			cg->marks[s] = CG_LIVE;
	bpf_call_graph_mark_callees(cg, CG_LIVE);
	for_each_marked_subprog(cg, s, CG_LIVE)
		cg->marks[s] |= (si[s].is_cb ? CG_CB | CG_IN_CB : 0) |
				(si[s].is_exception_cb ? CG_IN_EXC_CB : 0) |
				(si[s].is_async_cb ? CG_IN_ASYNC_CB : 0) |
				(bpf_call_graph_recursive(cg, s) ? CG_IN_RECURSION : 0) |
				(si[s].has_tail_call ? CG_TAIL_CALL : 0) |
				(si[s].uses_arena_sp ? CG_ARENA_SP : 0) |
				(bpf_subprog_is_global(env, s) ? CG_GLOBAL : 0);
	bpf_call_graph_mark_callees(cg, CG_IN_CB | CG_IN_ASYNC_CB | CG_IN_RECURSION |
					CG_IN_EXC_CB);
	bpf_call_graph_mark_callers(cg, CG_TAIL_CALL, 0);
	return 0;
}

static bool subprog_calls(struct bpf_call_graph *cg, u32 caller, u32 callee)
{
	u32 j;

	bpf_for_each_callee(cg, caller, j)
		if (j == callee)
			return true;
	return false;
}

/* the insn of subprog 'caller' that is the edge to subprog 'callee' */
static int find_call_insn(struct bpf_verifier_env *env, int caller, int callee)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int i, end = si[caller + 1].start;

	for (i = si[caller].start; i < end; i++)
		if (bpf_pseudo_call(insn + i) && i + insn[i].imm + 1 == si[callee].start)
			return i;
	/* It's not recorded which callx or helper calls what. Take the first one. */
	for (i = si[caller].start; i < end - 1; i++)
		if (bpf_is_callx(insn + i) || bpf_calls_callback(env, i))
			break;
	return i;
}

/*
 * Only the landing pads of the main program call the exception callback: reject a call of it in the
 * program. A value that is thrown in the callback, or in a function that it reaches, is what the
 * program returns, and check_unwound_value() checks it only in the functions that were marked
 * in_exception_cb before the main pass. So reject a function that the callback reaches only
 * through an address that the main pass found.
 */
static int check_exception_cb(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	int cb = env->exception_callback_subprog, s;

	if (!cb)
		return 0;
	for_each_marked_subprog(cg, s, CG_LIVE) {
		if (!subprog_calls(cg, s, cb))
			continue;
		verbose(env, "insn %d cannot call exception cb directly\n",
			find_call_insn(env, s, cb));
		return -EINVAL;
	}
	for_each_marked_subprog(cg, s, CG_IN_EXC_CB) {
		if (env->subprog_info[s].in_exception_cb)
			continue;
		verbose(env, "exception cb gets to %s(), whose address is taken elsewhere\n",
			bpf_subprog_name(env, s));
		return -EINVAL;
	}
	return 0;
}

static bool bpf_prog_reenters_datapath(const struct bpf_prog *prog);

/*
 * Every subprog on a cycle has to check the stack at run time. mark_recursive_subprogs()
 * didn't see the cycle coming when a helper got the callback from a table of
 * functions, or from another subprog. A subprog that it marked for callx, which turned out
 * to call something else, needs no check.
 */
static int check_recursion(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	bool reenters = bpf_prog_reenters_datapath(env->prog);
	int j, s;

	for_each_marked_subprog(cg, s, CG_LIVE) {
		if (!bpf_call_graph_recursive(cg, s)) {
			env->subprog_info[s].recursive = false;
			continue;
		}
		if (env->subprog_info[s].recursive) {
			/*
			 * These progs run on top of other progs. A private stack has room for one
			 * frame of a subprog, and the kernel stack under them is already in use.
			 */
			if (bpf_prog_runs_nested(env->prog) &&
			    !env->prog->aux->priv_stack_requested) {
				verbose(env, "recursive %s() in a tracing program\n",
					bpf_subprog_name(env, s));
				return -EINVAL;
			}
			/* It runs on top of its own frames. The half of the stack is not enough. */
			if (reenters) {
				verbose(env, "recursive %s() in a program that calls bpf_clone_redirect()\n",
					bpf_subprog_name(env, s));
				return -EINVAL;
			}
			if (bpf_prog_has_invocation_budget(env->prog))
				continue;
			verbose(env, "JIT does not support recursive calls\n");
			return -EOPNOTSUPP;
		}
		/* the last call of the cycle */
		for (j = 0; cg->cycle[j] != cg->cycle[s] || !subprog_calls(cg, j, s); j++)
			;
		verbose(env, "recursive call from %s() to %s()\n",
			bpf_subprog_name(env, j), bpf_subprog_name(env, s));
		bpf_diag_program_structure(
			env, find_call_insn(env, j, s), "recursive subprogram call",
			"Load the address of the callback in the subprogram that passes it to the helper, or rewrite the recursion as a loop.",
			"This call or callback closes a cycle of the call graph that was not seen before the main pass: "
			"the callback comes from a table of functions or from another subprogram. Nothing checks the stack.");
		return -EINVAL;
	}
	return 0;
}

static int check_callbacks(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	struct bpf_subprog_info *si = env->subprog_info;
	int s;

	for_each_marked_subprog(cg, s, CG_IN_CB) {
		if (si[s].has_ld_abs) {
			verbose(env, "cannot use BPF_LD_[ABS|IND] within callback\n");
			return -EINVAL;
		}
	}
	return 0;
}

/*
 * Mark the subprogs that get to a tail call as tail call reachable subprogs;
 * this info will be utilized by JIT so that we will be preserving the
 * tail call counter throughout bpf2bpf calls combined with tailcalls
 */
static int check_tail_calls(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	struct bpf_subprog_info *si = env->subprog_info;
	int s;

	for_each_marked_subprog(cg, s, CG_LIVE) {
		if (!(cg->marks[s] & CG_TAIL_CALL))
			continue;
		if (si[s].is_cb) {
			verbose(env, "cannot tail call within callback\n");
			return -EINVAL;
		}
		if (si[s].stack_arg_cnt) {
			verbose(env, "tail_calls are not allowed in programs with stack args\n");
			return -EINVAL;
		}
		/*
		 * JITs pass tail call counter in a register that is
		 * not available when the callee is called via callx.
		 */
		if (si[s].via_callx) {
			verbose(env, "tail_calls are not allowed in functions called via callx\n");
			return -EINVAL;
		}
		si[s].tail_call_reachable = true;
	}
	if (si[0].tail_call_reachable)
		env->prog->aux->tail_call_reachable = true;
	return 0;
}

/*
 * The kernel calls a callback. It knows nothing about r12. So a callback takes a
 * stack in arena, like the main prog does, when it uses r12 or calls what
 * does. The callbacks below it are not its business: they take their own.
 */
static void mark_arena_stack_entries(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	int s;

	bpf_call_graph_sort(cg, CG_CB);
	bpf_call_graph_mark_callers(cg, CG_ARENA_SP, CG_CB);
	for_each_marked_subprog(cg, s, CG_CB)
		env->subprog_info[s].arena_stack_entry = cg->marks[s] & CG_ARENA_SP;
	for (s = 0; s < env->subprog_cnt; s++)
		if (bpf_subprog_is_main(env, s))
			env->subprog_info[s].arena_stack_entry =
				env->main_cnt == 1 || (cg->marks[s] & CG_ARENA_SP);
}

/* temporary state used for call frame depth calculation */
struct bpf_subprog_call_depth_info {
	int calls; /* the number of frames that take the most on the stack */
	int depth; /* the most that the frames of the callers take */
	int arena_depth; /* the same in the stack in arena */
	int frame; /* the most consecutive static call stack frames on top of stack */
};

/* what the frame of the subprog adds to the frames of its callers */
static int subprog_stack_size(struct bpf_verifier_env *env, int s)
{
	struct bpf_subprog_info *sub = &env->subprog_info[s];
	int args = (sub->stack_arg_cnt - bpf_in_stack_arg_cnt(sub)) * BPF_REG_SIZE;

	if (sub->priv_stack_mode == PRIV_STACK_ADAPTIVE)
		return args;
	return round_up_stack_depth(env, sub->stack_depth + args);
}

static void max_call_depth(struct bpf_subprog_call_depth_info *to,
			   const struct bpf_subprog_call_depth_info *from)
{
	if (from->depth > to->depth || !to->calls) {
		to->depth = max(to->depth, from->depth);
		to->calls = from->calls;
	}
	to->arena_depth = max(to->arena_depth, from->arena_depth);
}

/*
 * A subprog is entered with no more than what one of its callers is entered with plus
 * the frame of that caller. Not when both are recursive: the callee checks the stack at run
 * time. A cycle adds nothing: all subprogs on it have the same.
 * The count of frames starts anew in a global subprog.
 */
static void compute_call_depth(struct bpf_verifier_env *env, struct bpf_call_graph *cg,
			       struct bpf_subprog_call_depth_info *dinfo)
{
	struct bpf_subprog_call_depth_info in, out, *callee;
	struct bpf_subprog_info *si = env->subprog_info;
	u32 start, end, i, j, s;
	int frame;

	memset(dinfo, 0, cg->cnt * sizeof(*dinfo));
	/* A landing pad of the main program calls the exception callback. */
	s = env->exception_callback_subprog;
	if (s) {
		dinfo[s].calls = 1;
		dinfo[s].depth = subprog_stack_size(env, 0);
	}
	bpf_call_graph_sort(cg, 0);
	for (end = cg->cnt; end; end = start) {
		start = cg->cycle[cg->order[end - 1]];
		for (i = start, in = dinfo[cg->order[i]]; i < end; i++)
			max_call_depth(&in, &dinfo[cg->order[i]]);
		for (i = start; i < end; i++) {
			s = cg->order[i];
			if (!(cg->marks[s] & CG_LIVE))
				continue;
			bpf_for_each_callee(cg, s, j) {
				out = in;
				out.calls++;
				if (!si[s].recursive || !si[j].recursive) {
					out.depth += subprog_stack_size(env, s);
					out.arena_depth += si[s].arena_stack_depth;
				}
				max_call_depth(&dinfo[j], &out);
			}
		}
	}

	bpf_call_graph_sort(cg, CG_GLOBAL);
	for (end = cg->cnt; end; end = start) {
		start = cg->cycle[cg->order[end - 1]];
		for (i = start, frame = 0; i < end; i++)
			frame = max(frame, dinfo[cg->order[i]].frame);
		for (i = start; i < end; i++) {
			bpf_for_each_callee(cg, cg->order[i], j) {
				callee = &dinfo[j];
				if (!(cg->marks[cg->order[i]] & CG_LIVE) ||
				    (cg->marks[j] & CG_GLOBAL))
					continue;
				callee->frame = max(callee->frame, frame + !si[j].recursive);
			}
		}
	}
}

/*
 * The stack in arena has no check of its own, see bpf_insert_recursion_checks(). A frame
 * of a recursive subprog takes at least the same part of a half of the kernel stack as of the
 * room in the stack in arena: there is room in arena for the frames that pass the check. The
 * last of them and the one that doesn't pass come on top.
 *
 * Returns 1 when frames in the kernel stack grew.
 */
static int pad_recursive_frames(struct bpf_verifier_env *env, struct bpf_call_graph *cg,
				struct bpf_subprog_call_depth_info *dinfo)
{
	struct bpf_subprog_info *si = env->subprog_info;
	u32 arena_frame = 0, depth = 0, room, frame;
	int s;

	for_each_marked_subprog(cg, s, CG_LIVE) {
		depth = max_t(u32, depth, dinfo[s].arena_depth + si[s].arena_stack_depth);
		if (si[s].recursive)
			arena_frame = max(arena_frame, si[s].arena_stack_depth);
	}
	if (!arena_frame)
		return 0;
	if (depth + 2 * arena_frame >= BPF_ARENA_STACK_MAX)
		goto no_room;
	room = BPF_ARENA_STACK_MAX - depth - 2 * arena_frame;
	env->max_arena_stack_depth = BPF_ARENA_STACK_MAX;

	for_each_marked_subprog(cg, s, CG_LIVE) {
		if (!si[s].recursive)
			continue;
		frame = DIV_ROUND_UP(si[s].arena_stack_depth * (THREAD_SIZE / 2), room);
		if (frame > env->stack_limit)
			goto no_room;
		si[s].stack_depth = max(si[s].stack_depth, frame);
	}
	return 1;
no_room:
	verbose(env, "no room in the stack in arena for recursion\n");
	return -EACCES;
}

static int check_call_depth(struct bpf_verifier_env *env, struct bpf_call_graph *cg)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_subprog_call_depth_info *dinfo;
	int depth, s, err;

	dinfo = kvzalloc_objs(*dinfo, cg->cnt, BPF_VERIFIER_GFP);
	if (!dinfo)
		return -ENOMEM;
	compute_call_depth(env, cg, dinfo);
	err = pad_recursive_frames(env, cg, dinfo);
	if (err < 0)
		goto out;
	if (err)
		compute_call_depth(env, cg, dinfo);

	for_each_marked_subprog(cg, s, CG_LIVE) {
		/* A caller of it is over a limit. That one is reported, not what it calls. */
		if (dinfo[s].frame > MAX_CALL_FRAMES || dinfo[s].depth > env->stack_limit ||
		    dinfo[s].arena_depth > BPF_ARENA_STACK_MAX)
			continue;

		err = -E2BIG;
		if (dinfo[s].frame >= MAX_CALL_FRAMES) {
			verbose(env, "the call stack of %d frames is too deep !\n",
				dinfo[s].frame);
			goto out;
		}

		err = -EOPNOTSUPP;
		if (dinfo[s].frame >= MAX_CALL_FRAMES_INTERP) {
			if (!env->prog->jit_requested) {
				verbose(env, "JIT is required for a call stack of more than %d frames\n",
					MAX_CALL_FRAMES_INTERP);
				goto out;
			}
			env->prog->jit_required = true;
		}

		err = -EACCES;
		depth = dinfo[s].arena_depth + si[s].arena_stack_depth;
		if (depth > env->max_arena_stack_depth)
			env->max_arena_stack_depth = depth;
		if (depth > BPF_ARENA_STACK_MAX) {
			verbose(env, "combined size of the frames in the stack in arena is %d. Too large\n",
				depth);
			goto out;
		}

		/*
		 * protect against potential stack overflow that might happen when
		 * bpf2bpf calls get combined with tailcalls. Limit the caller's stack
		 * depth for such case down to 256 so that the worst case scenario
		 * would result in 8k stack size (32 which is tailcall limit * 256 =
		 * 8k).
		 *
		 * To get the idea what might happen, see an example:
		 * func1 -> sub rsp, 128
		 *  subfunc1 -> sub rsp, 256
		 *  tailcall1 -> add rsp, 256
		 *   func2 -> sub rsp, 192 (total stack size = 128 + 192 = 320)
		 *   subfunc2 -> sub rsp, 64
		 *   subfunc22 -> sub rsp, 128
		 *   tailcall2 -> add rsp, 128
		 *    func3 -> sub rsp, 32 (total stack size 128 + 192 + 64 + 32 = 416)
		 *
		 * tailcall will unwind the current stack frame but it will not get rid
		 * of caller's stack as shown on the example above.
		 */
		depth = dinfo[s].depth;
		/* nor of the frames of recursive subprogs, see bpf_insert_recursion_checks() */
		si[s].in_recursion = cg->marks[s] & CG_IN_RECURSION;
		if (si[s].in_recursion)
			depth += THREAD_SIZE / 2;
		if (s && si[s].has_tail_call && depth >= 256) {
			verbose(env,
				"tail_calls are not allowed when call stack of previous frames is %d bytes. Too large\n",
				depth);
			goto out;
		}

		if (si[s].priv_stack_mode == PRIV_STACK_ADAPTIVE) {
			depth = round_up_stack_depth(env, si[s].stack_depth);
			if (depth > env->max_stack_depth)
				env->max_stack_depth = depth;
			if (depth > env->stack_limit) {
				verbose(env, "stack size of subprog %d is %d. Too large\n",
					s, depth);
				goto out;
			}
		}
		depth = dinfo[s].depth + subprog_stack_size(env, s);
		if (depth > env->max_stack_depth)
			env->max_stack_depth = depth;
		if (depth > env->stack_limit) {
			verbose(env, "combined stack size of %d calls is %d. Too large\n",
				dinfo[s].calls + 1, depth);
			goto out;
		}
	}
	err = 0;
out:
	kvfree(dinfo);
	return err;
}

/*
 * The address of the callback at @idx goes nowhere but to a helper that keeps it for
 * later: a timer, a work queue, call_rcu.
 */
static bool func_is_kept_for_later(struct bpf_verifier_env *env, int idx, int end)
{
	struct bpf_insn *insn = env->prog->insnsi;
	u8 class, reg = insn[idx].dst_reg;
	int i;

	if (reg < BPF_REG_1 || reg > BPF_REG_5)
		return false;
	for (i = idx + 2; i < end; i++) {
		class = BPF_CLASS(insn[i].code);
		if (class == BPF_JMP || class == BPF_JMP32)
			return bpf_is_async_callback_calling_insn(&insn[i]);
		if (insn[i].dst_reg == reg)
			return false;
		if (bpf_is_ldimm64(&insn[i]))
			i++;
		else if (insn[i].src_reg == reg)
			return false;
	}
	return false;
}

/*
 * Find the subprogs on cycles of the call graph. It is not known yet what callx
 * calls: it may be any subprog whose address is taken. A subprog that is
 * marked for no reason is treated like a recursive one all the same.
 */
static int mark_recursive_subprogs(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int cnt = env->subprog_cnt, i, j, s, err;
	struct bpf_call_graph cg;
	/* CALLED: the program can call the subprog, with a call insn or through its address */
	enum { CALLED = 1, IN_EXC_CB = 2 };

	/* callx calls node 'cnt', which calls each subprog whose address is taken */
	err = bpf_call_graph_init(&cg, cnt + 1);
	for (s = 0; s < cnt; s++) {
		for (i = si[s].start; i < si[s + 1].start && !err; i++) {
			if (bpf_is_callx(&insn[i]))
				err = bpf_call_graph_add(&cg, s, cnt);
			if (bpf_pseudo_call(&insn[i]) || bpf_pseudo_func(&insn[i])) {
				j = bpf_find_subprog(env, i + insn[i].imm + 1);
				if (j < 0)
					continue;
				/*
				 * The first insns of the main prog are for the kernel. A call from
				 * an async callback is on no cycle.
				 */
				if (si[j].main && bpf_pseudo_call(&insn[i])) {
					verbose(env, "%scall of the main program\n",
						j ? "" : "recursive ");
					err = -EINVAL;
					goto out;
				}
				/*
				 * The helper that takes a callback calls it, or keeps it: the
				 * callback that arms itself again doesn't call itself.
				 */
				if (bpf_pseudo_call(&insn[i]) ||
				    !func_is_kept_for_later(env, i, si[s + 1].start)) {
					err = bpf_call_graph_add(&cg, s, j);
					cg.marks[j] |= CALLED;
				}
				if (bpf_pseudo_func(&insn[i]))
					si[j].addr_taken = true;
			}
			if (bpf_is_ldimm64(&insn[i]))
				i++;
		}
	}
	for (i = 0; i < env->func_ptr_cnt && !err; i++) {
		j = bpf_find_subprog(env, env->func_ptrs[i].xlated_off);
		if (j >= 0) {
			si[j].addr_taken = true;
			cg.marks[j] |= CALLED;
		}
	}
	for (s = 0; s < cnt && !err; s++)
		if (si[s].addr_taken)
			err = bpf_call_graph_add(&cg, cnt, s);
	if (err)
		goto out;

	bpf_call_graph_sort(&cg, 0);

	/* what the exception callback can reach, see check_unwound_value(), check_exception_cb() */
	j = env->exception_callback_subprog;
	if (j) {
		cg.marks[j] |= IN_EXC_CB;
		bpf_call_graph_mark_callees(&cg, IN_EXC_CB);
	}
	for (s = 1; s < cnt; s++)
		si[s].in_exception_cb = cg.marks[s] & IN_EXC_CB;

	/*
	 * A function that the program calls can leave with unwind_exit or cancel_exit, if the JIT
	 * supports them and the loader has CAP_PERFMON. A function that only the kernel calls, like
	 * the main program or a timer callback, returns to the kernel.
	 */
	for (s = 0; s < cnt; s++) {
		si[s].bail_unwinds = si[s].can_unwind ||
				     (!si[s].main && env->prog->jit_requested &&
				      bpf_jit_supports_unwind() &&
				      !bpf_prog_is_offloaded(env->prog->aux) && bpf_may_unwind(env) &&
				      (cg.marks[s] & CALLED));
		si[s].bail_unwinds_at_first = si[s].bail_unwinds;
		/* An unwind_exit insn makes these certain. The main pass finds the cancel bits. */
		si[s].must_unwind = si[s].unwinds_for_sure = si[s].can_unwind;
		si[s].must_cancel = si[s].cancels_for_sure = false;
		/*
		 * The callers of a global subprog are verified before it. In a program with an
		 * arena expect the subprog to be cancelled, which saves starting the pass again.
		 */
		si[s].did_unwind = si[s].can_unwind;
		si[s].did_cancel = env->prog->aux->arena && si[s].bail_unwinds &&
				   bpf_subprog_is_global(env, s);
	}

	for (s = 0; s < cnt; s++) {
		if (!bpf_call_graph_recursive(&cg, s))
			continue;
		err = -EINVAL;
		if (si[s].main) {
			verbose(env, "recursive call of the main program\n");
			break;
		}
		/*
		 * Each call of the function that it replaces is an invocation of its own: a
		 * loop in the prog that it extends gets a new time slice each time.
		 */
		if (env->prog->type == BPF_PROG_TYPE_EXT) {
			verbose(env, "recursive %s() in an extension\n", bpf_subprog_name(env, s));
			break;
		}
		/* the device runs the insns that the driver was given, without the checks */
		if (bpf_prog_is_offloaded(env->prog->aux)) {
			verbose(env, "recursive %s() in an offloaded program\n",
				bpf_subprog_name(env, s));
			break;
		}
		if (si[s].has_tail_call || si[s].has_ld_abs) {
			verbose(env, "recursive %s() cannot have %s\n", bpf_subprog_name(env, s),
				si[s].has_tail_call ? "tail calls" : "LD_ABS");
			break;
		}
		if (si[s].exit_idx == U32_MAX) {
			verbose(env, "recursive %s() has no exit\n", bpf_subprog_name(env, s));
			break;
		}
		si[s].recursive = true;
		j = cg.cycle[s];
		si[s].cycle = cg.order[j] = min_t(u32, cg.order[j], s);
		err = 0;
	}
out:
	bpf_call_graph_free(&cg);
	return err;
}

static int check_max_stack_depth(struct bpf_verifier_env *env)
{
	enum priv_stack_mode priv_stack_mode = PRIV_STACK_UNKNOWN;
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_call_graph cg;
	int s, ret;

	find_subprog_properties(env, true);
	/* see bpf_remove_fastcall_spills_fills() */
	for (s = 0; s < env->subprog_cnt; s++) {
		for (int i = si[s].start; i < si[s + 1].start && !si[s].keep_fastcall_stack; i++) {
			if (!env->insn_aux_data[i].fastcall_spills_num)
				continue;
			/*
			 * The hidden words lie below the slots of the removed spills, so the frame
			 * cannot shrink: only record that the program no longer uses the slots.
			 */
			if (si[s].hidden_in_depth)
				si[s].fastcall_spills_gone = true;
			else
				si[s].stack_depth = -si[s].fastcall_stack_off;
			break;
		}
	}

	for (int i = 0; i < env->subprog_cnt; i++) {
		if (si[i].has_tail_call) {
			/* the stack in arena wouldn't be returned */
			if (env->uses_arena_sp) {
				verbose(env, "tail_calls are not allowed in programs that use R%d\n",
					BPF_REG_ARENA_SP);
				return -EINVAL;
			}
			priv_stack_mode = NO_PRIV_STACK;
			break;
		}
	}
	/* x86 JIT has one register for both */
	if (env->uses_arena_sp)
		priv_stack_mode = NO_PRIV_STACK;
	/* it has one frame of a subprog, and main progs run on top of each other */
	if (env->main_cnt > 1)
		priv_stack_mode = NO_PRIV_STACK;

	if (priv_stack_mode == PRIV_STACK_UNKNOWN)
		priv_stack_mode = bpf_enable_priv_stack(env->prog);

	ret = build_call_graph(env, &cg);
	ret = ret ?: check_exception_cb(env, &cg);
	ret = ret ?: check_recursion(env, &cg);
	ret = ret ?: check_callbacks(env, &cg);
	ret = ret ?: check_tail_calls(env, &cg);
	if (ret)
		goto out;
	mark_arena_stack_entries(env, &cg);

	for_each_marked_subprog(&cg, s, CG_LIVE) {
		/*
		 * All async_cb subprogs use normal kernel stack. If a particular
		 * subprog appears in both main prog and async_cb subtree, that
		 * subprog will use normal kernel stack to avoid potential nesting.
		 * The private stack has room for one frame of a subprog.
		 * x86-64 uses R9 for both private stack frame pointer and arg6.
		 */
		if (priv_stack_mode != PRIV_STACK_ADAPTIVE || (cg.marks[s] & CG_IN_ASYNC_CB) ||
		    si[s].recursive || (IS_ENABLED(CONFIG_X86_64) && si[s].stack_arg_cnt)) {
			si[s].priv_stack_mode = NO_PRIV_STACK;
			continue;
		}
		/*
		 * Request private stack support only if the subprog stack
		 * depth is no less than BPF_PRIV_STACK_MIN_SIZE. This is to
		 * avoid jit penalty if the stack usage is small.
		 * Only the stack that the insns of the program use counts: the hidden words of
		 * the landing pads must not make a small function pay for a private stack.
		 */
		if (round_up_stack_depth(env, bpf_stack_depth_of_prog(&si[s])) >=
		    BPF_PRIV_STACK_MIN_SIZE) {
			si[s].priv_stack_mode = PRIV_STACK_ADAPTIVE;
			env->prog->aux->jits_use_priv_stack = true;
			env->prog->percpu_state = true;
		}
	}

	ret = check_call_depth(env, &cg);
out:
	bpf_call_graph_free(&cg);
	return ret;
}

/*
 * Run check_max_stack_depth() as a trial, with the hidden words in the frames if @with_slots.
 * Nothing is logged, and what the check changes in the subprogs is restored.
 */
static int try_max_stack_depth(struct bpf_verifier_env *env, bool with_slots)
{
	size_t size = (env->subprog_cnt + 1) * sizeof(env->subprog_info[0]);
	bool priv_stack = env->prog->aux->jits_use_priv_stack;
	u32 max_depth = env->max_stack_depth, log_level = env->log.level;
	u32 max_arena_depth = env->max_arena_stack_depth;
	struct bpf_subprog_info *sub, *saved;
	int s, err;

	saved = kvmemdup(env->subprog_info, size, BPF_VERIFIER_GFP);
	if (!saved)
		return -ENOMEM;
	for (s = 0; with_slots && s < env->subprog_cnt; s++) {
		sub = &env->subprog_info[s];
		if (sub->hidden_words)
			bpf_stack_take_hidden_words(sub);
	}
	env->log.level = 0;
	err = check_max_stack_depth(env);
	env->log.level = log_level;
	memcpy(env->subprog_info, saved, size);
	env->max_stack_depth = max_depth;
	env->max_arena_stack_depth = max_arena_depth;
	env->prog->aux->jits_use_priv_stack = priv_stack;
	kvfree(saved);
	return err;
}

/*
 * Returns 1 if the stack has room for the hidden words of the subprogs, 0 if not. Also returns 1 if
 * check_max_stack_depth() fails without the hidden words as well: that error is not about them,
 * and check_after_pass() reports it.
 */
int bpf_hidden_slots_fit(struct bpf_verifier_env *env)
{
	int err = try_max_stack_depth(env, true);

	if (!err)
		return 1;
	if (err != -ENOMEM)
		err = try_max_stack_depth(env, false);
	if (err == -ENOMEM)
		return err;
	return !!err;
}

static int __check_buffer_access(struct bpf_verifier_env *env,
				 const char *buf_info,
				 const struct bpf_reg_state *reg,
				 argno_t argno, int off, int size,
				 u32 *access_end)
{
	s64 start;

	if (!tnum_is_const(reg->var_off)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env,
			"%s invalid variable buffer offset: off=%d, var_off=%s\n",
			reg_arg_name(env, argno), off, tn_buf);
		return -EACCES;
	}

	start = (s64)reg->var_off.value + off;
	if (start < 0) {
		verbose(env,
			"%s invalid negative %s buffer offset: off=%d, var_off=%lld\n",
			reg_arg_name(env, argno), buf_info, off, (s64)reg->var_off.value);
		return -EACCES;
	}

	*access_end = start + size;
	return 0;
}

static int check_tp_buffer_access(struct bpf_verifier_env *env,
				  const struct bpf_reg_state *reg,
				  argno_t argno, int off, int size)
{
	u32 access_end;
	int err;

	err = __check_buffer_access(env, "tracepoint", reg, argno, off, size, &access_end);
	if (err)
		return err;

	env->prog->aux->max_tp_access = max(access_end, env->prog->aux->max_tp_access);

	return 0;
}

static int check_buffer_access(struct bpf_verifier_env *env,
			       const struct bpf_reg_state *reg,
			       argno_t argno, int off, int size,
			       bool zero_size_allowed,
			       u32 *max_access, bool write)
{
	const char *buf_info = type_is_rdonly_mem(reg->type) ? "rdonly" : "rdwr";
	struct bpf_prog_aux *aux = env->prog->aux;
	u32 access_end;
	int err;

	err = __check_buffer_access(env, buf_info, reg, argno, off, size, &access_end);
	if (err)
		return err;

	*max_access = max(access_end, *max_access);
	if (write && size) {
		if (!aux->max_rdwr_write || access_end - size < aux->min_rdwr_write)
			aux->min_rdwr_write = access_end - size;
		aux->max_rdwr_write = max(access_end, aux->max_rdwr_write);
	}

	return 0;
}

/* s = (u32)s. BPF architecture zero extends alu32 ops into 64-bit registers. */
static void scalar_zext32(struct scalar *s)
{
	scalar_step_check_unsigned(s, 32);
	s->var_off = tnum_subreg(s->var_off);
	s->r64 = cnum64_zext32(s->r32);
}

/* truncate to smaller size (in bytes)
 * must be called with size < BPF_REG_SIZE
 */
static void coerce_scalar_to_size(struct scalar *s, int size)
{
	u64 mask = (1ULL << (size * 8)) - 1;

	scalar_step_check_unsigned(s, size * 8);

	/* clear high bits in bit representation */
	s->var_off = tnum_cast(s->var_off, size);

	/* fix arithmetic bounds */
	if ((cnum64_umin(s->r64) & ~mask) == (cnum64_umax(s->r64) & ~mask))
		s->r64 = cnum64_from_urange(cnum64_umin(s->r64) & mask, cnum64_umax(s->r64) & mask);
	else
		s->r64 = cnum64_from_urange(0, mask);

	/* If size is smaller than 32bit register the 32bit register
	 * values are also truncated so we push 64-bit bounds into
	 * 32-bit bounds. Above were truncated < 32-bits already.
	 */
	if (size < 4)
		__mark_scalar32_unbounded(s);

	scalar_bounds_sync(s);
}

static void set_sext64_default_val(struct scalar *s, int size)
{
	if (size == 1) {
		s->r64 = cnum64_from_srange(S8_MIN, S8_MAX);
		s->r32 = cnum32_from_srange(S8_MIN, S8_MAX);
	} else if (size == 2) {
		s->r64 = cnum64_from_srange(S16_MIN, S16_MAX);
		s->r32 = cnum32_from_srange(S16_MIN, S16_MAX);
	} else {
		/* size == 4 */
		s->r64 = cnum64_from_srange(S32_MIN, S32_MAX);
		s->r32 = cnum32_from_srange(S32_MIN, S32_MAX);
	}
}

/* The low @num_bits bits do not change. The other bits are copies of the sign. */
static struct tnum tnum_sext(struct tnum t, u32 num_bits)
{
	return tnum_arshift(tnum_lshift(t, 64 - num_bits), 64 - num_bits, 64);
}

static void coerce_scalar_to_size_sx(struct scalar *s, int size)
{
	s64 init_s64_max, init_s64_min, s64_max, s64_min, u64_cval;
	u64 top_smax_value, top_smin_value;
	u64 num_bits = size * 8;
	s64 limit = 1LL << (num_bits - 1);
	struct cnum32 r32;

	/* If every value fits the signed N-bit range sign extension is a noop. */
	if (cnum64_smin(s->r64) >= -limit && cnum64_smax(s->r64) < limit)
		return;

	/* See comment at scalar_step_check_unsigned(). */
	scalar_step_reset(s);

	if (tnum_is_const(s->var_off)) {
		u64_cval = s->var_off.value;
		if (size == 1)
			s->var_off = tnum_const((s8)u64_cval);
		else if (size == 2)
			s->var_off = tnum_const((s16)u64_cval);
		else
			/* size == 4 */
			s->var_off = tnum_const((s32)u64_cval);

		u64_cval = s->var_off.value;
		s->r64 = cnum64_const(u64_cval);
		s->r32 = cnum32_const(u64_cval);
		return;
	}

	s->var_off = tnum_sext(s->var_off, num_bits);
	top_smax_value = ((u64)cnum64_smax(s->r64) >> num_bits) << num_bits;
	top_smin_value = ((u64)cnum64_smin(s->r64) >> num_bits) << num_bits;

	if (top_smax_value != top_smin_value)
		goto out;

	/* find the s64_min and s64_min after sign extension */
	if (size == 1) {
		init_s64_max = (s8)cnum64_smax(s->r64);
		init_s64_min = (s8)cnum64_smin(s->r64);
	} else if (size == 2) {
		init_s64_max = (s16)cnum64_smax(s->r64);
		init_s64_min = (s16)cnum64_smin(s->r64);
	} else {
		init_s64_max = (s32)cnum64_smax(s->r64);
		init_s64_min = (s32)cnum64_smin(s->r64);
	}

	s64_max = max(init_s64_max, init_s64_min);
	s64_min = min(init_s64_max, init_s64_min);

	/* both of s64_max/s64_min positive or negative */
	if ((s64_max >= 0) == (s64_min >= 0)) {
		s->r64 = cnum64_from_srange(s64_min, s64_max);
		s->r32 = cnum32_from_srange(s64_min, s64_max);
		scalar_bounds_sync(s);
		return;
	}

out:
	r32 = s->r32;
	set_sext64_default_val(s, size);
	/* the low 32 bits fit, they do not change */
	if (cnum32_smin(r32) >= -limit && cnum32_smax(r32) < limit) {
		s->r32 = r32;
		s->r64 = cnum64_from_srange(cnum32_smin(r32), cnum32_smax(r32));
	}
	scalar_bounds_sync(s);
}

static void set_sext32_default_val(struct scalar *s, int size)
{
	if (size == 1)
		s->r32 = cnum32_from_srange(S8_MIN, S8_MAX);
	else
		/* size == 2 */
		s->r32 = cnum32_from_srange(S16_MIN, S16_MAX);
}

static void coerce_subreg_to_size_sx(struct scalar *s, int size)
{
	s32 init_s32_max, init_s32_min, s32_max, s32_min, u32_val;
	s32 field_smin, field_smax;
	u32 top_smax_value, top_smin_value;
	u32 num_bits = size * 8;

	if (size == 1) {
		field_smin = S8_MIN;
		field_smax = S8_MAX;
	} else {
		/* size == 2 */
		field_smin = S16_MIN;
		field_smax = S16_MAX;
	}

	/*
	 * The range already fits the signed N-bit range, so (sN)v == v for every
	 * value of the low 32 bits and the sign extension is a no-op.
	 *
	 * This has to precede scalar_step_reset() below: the base/step line stays.
	 * It is about all 64 bits: scalar_zext32() in the caller discards it
	 * if the upper 32 bits are not zero.
	 */
	if (cnum32_smin(s->r32) >= field_smin && cnum32_smax(s->r32) <= field_smax)
		return;

	/* See comment at scalar_step_check_unsigned(). */
	scalar_step_reset(s);

	if (tnum_is_const(s->var_off)) {
		u32_val = s->var_off.value;
		if (size == 1)
			s->var_off = tnum_const((s8)u32_val);
		else
			s->var_off = tnum_const((s16)u32_val);

		u32_val = s->var_off.value;
		s->r32 = cnum32_from_srange(u32_val, u32_val);
		return;
	}

	s->var_off = tnum_sext(s->var_off, num_bits);
	top_smax_value = ((u32)cnum32_smax(s->r32) >> num_bits) << num_bits;
	top_smin_value = ((u32)cnum32_smin(s->r32) >> num_bits) << num_bits;

	if (top_smax_value != top_smin_value)
		goto out;

	/* find the s32_min and s32_min after sign extension */
	if (size == 1) {
		init_s32_max = (s8)cnum32_smax(s->r32);
		init_s32_min = (s8)cnum32_smin(s->r32);
	} else {
		/* size == 2 */
		init_s32_max = (s16)cnum32_smax(s->r32);
		init_s32_min = (s16)cnum32_smin(s->r32);
	}
	s32_max = max(init_s32_max, init_s32_min);
	s32_min = min(init_s32_max, init_s32_min);

	if ((s32_min >= 0) == (s32_max >= 0)) {
		s->r32 = cnum32_from_srange(s32_min, s32_max);
		return;
	}

out:
	set_sext32_default_val(s, size);
}

bool bpf_map_is_rdonly(const struct bpf_map *map)
{
	/* A map is considered read-only if the following condition are true:
	 *
	 * 1) BPF program side cannot change any of the map content. The
	 *    BPF_F_RDONLY_PROG flag is throughout the lifetime of a map
	 *    and was set at map creation time.
	 * 2) The map value(s) have been initialized from user space by a
	 *    loader and then "frozen", such that no new map update/delete
	 *    operations from syscall side are possible for the rest of
	 *    the map's lifetime from that point onwards.
	 * 3) Any parallel/pending map update/delete operations from syscall
	 *    side have been completed. Only after that point, it's safe to
	 *    assume that map value(s) are immutable.
	 */
	return (map->map_flags & BPF_F_RDONLY_PROG) &&
	       READ_ONCE(map->frozen) &&
	       !bpf_map_write_active(map);
}

int bpf_map_direct_read(struct bpf_map *map, int off, int size, u64 *val,
			bool is_ldsx)
{
	void *ptr;
	u64 addr;
	int err;

	if (map->map_type == BPF_MAP_TYPE_INSN_ARRAY || map->map_type == BPF_MAP_TYPE_PERCPU_ARRAY)
		return -EINVAL;
	err = map->ops->map_direct_value_addr(map, &addr, off);
	if (err)
		return err;
	ptr = (void *)(long)addr + off;

	switch (size) {
	case sizeof(u8):
		*val = is_ldsx ? (s64)*(s8 *)ptr : (u64)*(u8 *)ptr;
		break;
	case sizeof(u16):
		*val = is_ldsx ? (s64)get_unaligned((s16 *)ptr) : (u64)get_unaligned((u16 *)ptr);
		break;
	case sizeof(u32):
		*val = is_ldsx ? (s64)get_unaligned((s32 *)ptr) : (u64)get_unaligned((u32 *)ptr);
		break;
	case sizeof(u64):
		*val = get_unaligned((u64 *)ptr);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* Find the first pointer to a function at or after 'off' in the value of 'map' */
static u32 func_ptr_lower_bound(struct bpf_verifier_env *env, const struct bpf_map *map, u64 off)
{
	u32 l = 0, r = env->func_ptr_cnt, m;
	struct bpf_func_ptr *p;

	while (l < r) {
		m = l + (r - l) / 2;
		p = &env->func_ptrs[m];
		if (p->map < map || (p->map == map && p->map_off < off))
			l = m + 1;
		else
			r = m;
	}
	return l;
}

/*
 * Return pointers to functions that overlap with 'size' bytes at offset 'off'
 * of the value of 'map' and their number in 'cnt'.
 */
struct bpf_func_ptr *bpf_map_range_func_ptrs(struct bpf_verifier_env *env,
					     const struct bpf_map *map,
					     u64 off, u64 size, u32 *cnt)
{
	u32 first, last;

	*cnt = 0;
	if (!env->func_ptr_cnt || !size)
		return NULL;

	/* a pointer that starts up to 7 bytes before 'off' overlaps too */
	first = func_ptr_lower_bound(env, map, off >= sizeof(u64) ? off - sizeof(u64) + 1 : 0);
	last = func_ptr_lower_bound(env, map, off + size);
	if (first >= last)
		return NULL;

	*cnt = last - first;
	return &env->func_ptrs[first];
}

/* Return all pointers to functions in the value of 'map' */
struct bpf_func_ptr *bpf_map_func_ptrs(struct bpf_verifier_env *env,
				       const struct bpf_map *map, u32 *cnt)
{
	return bpf_map_range_func_ptrs(env, map, 0, (u64)map->value_size, cnt);
}

#define BTF_TYPE_SAFE_RCU(__type)  __PASTE(__type, __safe_rcu)
#define BTF_TYPE_SAFE_RCU_OR_NULL(__type)  __PASTE(__type, __safe_rcu_or_null)
#define BTF_TYPE_SAFE_TRUSTED(__type)  __PASTE(__type, __safe_trusted)
#define BTF_TYPE_SAFE_TRUSTED_OR_NULL(__type)  __PASTE(__type, __safe_trusted_or_null)

/*
 * Allow list few fields as RCU trusted or full trusted.
 * This logic doesn't allow mix tagging and will be removed once GCC supports
 * btf_type_tag.
 */

/* RCU trusted: these fields are trusted in RCU CS and never NULL */
BTF_TYPE_SAFE_RCU(struct task_struct) {
	const cpumask_t *cpus_ptr;
	struct css_set __rcu *cgroups;
	struct task_struct __rcu *real_parent;
	struct task_struct *group_leader;
};

BTF_TYPE_SAFE_RCU(struct cgroup) {
	/* cgrp->kn is always accessible as documented in kernel/cgroup/cgroup.c */
	struct kernfs_node *kn;
};

BTF_TYPE_SAFE_RCU(struct css_set) {
	struct cgroup *dfl_cgrp;
};

BTF_TYPE_SAFE_RCU(struct cgroup_subsys_state) {
	struct cgroup *cgroup;
};

/* RCU trusted: these fields are trusted in RCU CS and can be NULL */
BTF_TYPE_SAFE_RCU_OR_NULL(struct mm_struct) {
	struct file __rcu *exe_file;
#ifdef CONFIG_MEMCG
	struct task_struct __rcu *owner;
#endif
};

/* skb->sk, req->sk are not RCU protected, but we mark them as such
 * because bpf prog accessible sockets are SOCK_RCU_FREE.
 */
BTF_TYPE_SAFE_RCU_OR_NULL(struct sk_buff) {
	struct sock *sk;
};

BTF_TYPE_SAFE_RCU_OR_NULL(struct request_sock) {
	struct sock *sk;
};

/* full trusted: these fields are trusted even outside of RCU CS and never NULL */
BTF_TYPE_SAFE_TRUSTED(struct bpf_iter_meta) {
	struct seq_file *seq;
};

BTF_TYPE_SAFE_TRUSTED(struct bpf_iter__task) {
	struct bpf_iter_meta *meta;
	struct task_struct *task;
};

BTF_TYPE_SAFE_TRUSTED(struct linux_binprm) {
	struct file *file;
};

BTF_TYPE_SAFE_TRUSTED(struct file) {
	struct inode *f_inode;
};

/*
 * The pointer fields in the sched_ext ops argument containers are pinned by the
 * callers for the duration of the ops calls and are never NULL.
 */
BTF_TYPE_SAFE_TRUSTED(struct scx_init_task_args) {
#ifdef CONFIG_EXT_GROUP_SCHED
	struct cgroup *cgroup;
#endif
};

BTF_TYPE_SAFE_TRUSTED(struct scx_cpu_release_args) {
	struct task_struct *task;
};

BTF_TYPE_SAFE_TRUSTED(struct scx_sub_attach_args) {
	struct sched_ext_ops *ops;
};

BTF_TYPE_SAFE_TRUSTED(struct scx_sub_detach_args) {
	struct sched_ext_ops *ops;
};

BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct dentry) {
	struct inode *d_inode;
};

BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct linux_binprm) {
	struct mm_struct *mm;
};

BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct socket) {
	struct sock *sk;
};

BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct vm_area_struct) {
	struct mm_struct *vm_mm;
	struct file *vm_file;
};

static bool type_is_rcu(struct bpf_verifier_env *env,
			struct bpf_reg_state *reg,
			const char *field_name, u32 btf_id)
{
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU(struct task_struct));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU(struct cgroup));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU(struct css_set));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU(struct cgroup_subsys_state));

	return btf_nested_type_is_trusted(&env->log, reg, field_name, btf_id, "__safe_rcu");
}

static bool type_is_rcu_or_null(struct bpf_verifier_env *env,
				struct bpf_reg_state *reg,
				const char *field_name, u32 btf_id)
{
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU_OR_NULL(struct mm_struct));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU_OR_NULL(struct sk_buff));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_RCU_OR_NULL(struct request_sock));

	return btf_nested_type_is_trusted(&env->log, reg, field_name, btf_id, "__safe_rcu_or_null");
}

static bool type_is_trusted(struct bpf_verifier_env *env,
			    struct bpf_reg_state *reg,
			    const char *field_name, u32 btf_id)
{
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct bpf_iter_meta));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct bpf_iter__task));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct linux_binprm));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct file));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct scx_init_task_args));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct scx_cpu_release_args));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct scx_sub_attach_args));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED(struct scx_sub_detach_args));

	return btf_nested_type_is_trusted(&env->log, reg, field_name, btf_id, "__safe_trusted");
}

static bool type_is_trusted_or_null(struct bpf_verifier_env *env,
				    struct bpf_reg_state *reg,
				    const char *field_name, u32 btf_id)
{
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct socket));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct dentry));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct linux_binprm));
	BTF_TYPE_EMIT(BTF_TYPE_SAFE_TRUSTED_OR_NULL(struct vm_area_struct));

	return btf_nested_type_is_trusted(&env->log, reg, field_name, btf_id,
					  "__safe_trusted_or_null");
}

/*
 * The member holds the kernel address of arena memory, which the rewritten
 * load turns into an arena pointer, see arena_member_fixup(). NULL needs no
 * tracking, PTR_TO_ARENA covers it.
 */
static int check_arena_member_load(struct bpf_verifier_env *env, struct bpf_reg_state *regs,
				   int value_regno, enum bpf_type_flag flag, const char *tname,
				   const char *field_name)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[env->insn_idx];
	struct bpf_insn *insn;

	/* a helper reading the member as bytes needs no rewrite */
	if (value_regno < 0)
		return 0;
	if (!env->prog->aux->arena) {
		verbose(env,
			"arena pointer member %s of struct %s requires a program with an associated arena\n",
			field_name, tname);
		return -EINVAL;
	}
	/* only a plain load or an acquire load is rewritten */
	insn = &env->prog->insnsi[env->insn_idx];
	if (BPF_CLASS(insn->code) != BPF_LDX &&
	    !(insn->code == (BPF_STX | BPF_ATOMIC | BPF_DW) && insn->imm == BPF_LOAD_ACQ)) {
		verbose(env,
			"arena pointer member %s of struct %s can only be read with a plain or an acquire load\n",
			field_name, tname);
		return -EACCES;
	}

	aux->arena_member = true;
	if (flag & PTR_MAYBE_NULL)
		aux->arena_member_nullable = true;
	mark_reg_unknown(env, regs, value_regno);
	regs[value_regno].type = PTR_TO_ARENA;
	return 0;
}

static int check_ptr_to_btf_access(struct bpf_verifier_env *env,
				   struct bpf_reg_state *regs, struct bpf_reg_state *reg,
				   argno_t argno, int off, int size,
				   enum bpf_access_type atype,
				   int value_regno)
{
	const struct btf_type *t = btf_type_by_id(reg->btf, reg->btf_id);
	const char *tname = btf_name_by_offset(reg->btf, t->name_off);
	const char *field_name = NULL;
	enum bpf_type_flag flag = 0;
	u32 btf_id = 0;
	s64 min_off;
	int ret;

	if (!env->allow_ptr_leaks) {
		verbose(env,
			"'struct %s' access is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
			tname);
		return -EPERM;
	}
	if (!env->prog->gpl_compatible && btf_is_kernel(reg->btf)) {
		verbose(env,
			"Cannot access kernel 'struct %s' from non-GPL compatible program\n",
			tname);
		return -EINVAL;
	}

	if (check_add_overflow(reg_smin(reg), off, &min_off)) {
		verbose(env,
			"%s is ptr_%s access, offset computation overflows: register's minimal offset is %lld, instruction offset is %d\n",
			reg_arg_name(env, argno), tname, reg_smin(reg), off);
		return -EACCES;
	}

	if (min_off < 0) {
		verbose(env,
			"%s is ptr_%s invalid negative access: off=%lld\n",
			reg_arg_name(env, argno), tname, min_off);
		return -EACCES;
	}

	if (reg->type & MEM_USER) {
		verbose(env,
			"%s is ptr_%s access user memory\n",
			reg_arg_name(env, argno), tname);
		return -EACCES;
	}

	if (reg->type & MEM_PERCPU) {
		verbose(env,
			"%s is ptr_%s access percpu memory\n",
			reg_arg_name(env, argno), tname);
		return -EACCES;
	}

	if (atype != BPF_READ && bpf_may_fault_on_deref(reg->type)) {
		verbose(env, "only read is supported\n");
		return -EACCES;
	}

	if (env->ops->btf_struct_access && !type_is_alloc(reg->type) && atype == BPF_WRITE) {
		if (!tnum_is_const(reg->var_off)) {
			char tn_buf[48];

			tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
			verbose(env,
				"%s is ptr_%s invalid variable offset: off=%d, var_off=%s\n",
				reg_arg_name(env, argno), tname, off, tn_buf);
			return -EACCES;
		}

		off += reg->var_off.value;

		if (!btf_is_kernel(reg->btf)) {
			verifier_bug(env, "reg->btf must be kernel btf");
			return -EFAULT;
		}
		ret = env->ops->btf_struct_access(&env->log, reg, off, size);
		if (ret < 0)
			verbose(env,
				"%s cannot write into ptr_%s at off=%d size=%d\n",
				reg_arg_name(env, argno), tname, off, size);
	} else {
		/* Writes are permitted with default btf_struct_access for
		 * program allocated objects (which always have id > 0).
		 */
		if (atype != BPF_READ && !type_is_ptr_alloc_obj(reg->type)) {
			verbose(env, "only read is supported\n");
			return -EACCES;
		}

		/*
		 * A fault-prone allocated object may still be read through a
		 * BPF_PROBE_MEM load after its lifetime protection ends. Writes
		 * through such pointers were rejected above.
		 */
		if (type_is_alloc(reg->type) && !bpf_may_fault_on_deref(reg->type) &&
		    !type_is_non_owning_ref(reg->type) &&
		    !(reg->type & MEM_RCU) && !reg_is_referenced(env, reg)) {
			verifier_bug(env, "allocated object must have a referenced id");
			return -EFAULT;
		}

		ret = btf_struct_access(&env->log, reg, off, size, atype, &btf_id, &flag, &field_name);
	}

	if (ret < 0)
		return ret;

	if (ret == PTR_TO_ARENA)
		return check_arena_member_load(env, regs, value_regno, flag, tname, field_name);

	if (ret != PTR_TO_BTF_ID) {
		/* just mark; */

	} else if (type_flag(reg->type) & PTR_UNTRUSTED) {
		/* If this is an untrusted pointer, all pointers formed by walking it
		 * also inherit the untrusted flag.
		 */
		flag = PTR_UNTRUSTED;

	} else if (is_trusted_reg(env, reg) || is_rcu_reg(reg)) {
		/* By default any pointer obtained from walking a trusted pointer is no
		 * longer trusted, unless the field being accessed has explicitly been
		 * marked as inheriting its parent's state of trust (either full or RCU).
		 * For example:
		 * 'cgroups' pointer is untrusted if task->cgroups dereference
		 * happened in a sleepable program outside of bpf_rcu_read_lock()
		 * section. In a non-sleepable program it's trusted while in RCU CS (aka MEM_RCU).
		 * Note bpf_rcu_read_unlock() converts MEM_RCU pointers to PTR_UNTRUSTED.
		 *
		 * A regular RCU-protected pointer with __rcu tag can also be deemed
		 * trusted if we are in an RCU CS. Such pointer can be NULL.
		 */
		if (type_is_trusted(env, reg, field_name, btf_id)) {
			flag |= PTR_TRUSTED;
		} else if (type_is_trusted_or_null(env, reg, field_name, btf_id)) {
			flag |= PTR_TRUSTED | PTR_MAYBE_NULL;
		} else if (in_rcu_cs(env) && !type_may_be_null(reg->type)) {
			if (type_is_rcu(env, reg, field_name, btf_id)) {
				/* ignore __rcu tag and mark it MEM_RCU */
				flag |= MEM_RCU;
			} else if (flag & MEM_RCU ||
				   type_is_rcu_or_null(env, reg, field_name, btf_id)) {
				/* __rcu tagged pointers can be NULL */
				flag |= MEM_RCU | PTR_MAYBE_NULL;

				/* We always trust them */
				if (type_is_rcu_or_null(env, reg, field_name, btf_id) &&
				    flag & PTR_UNTRUSTED)
					flag &= ~PTR_UNTRUSTED;
			} else if (flag & (MEM_PERCPU | MEM_USER)) {
				/* keep as-is */
			} else {
				/* walking unknown pointers yields old deprecated PTR_TO_BTF_ID */
				clear_trusted_flags(&flag);
			}
		} else {
			/*
			 * If not in RCU CS or MEM_RCU pointer can be NULL then
			 * aggressively mark as untrusted otherwise such
			 * pointers will be plain PTR_TO_BTF_ID without flags
			 * and will be allowed to be passed into helpers for
			 * compat reasons.
			 */
			flag = PTR_UNTRUSTED;
		}
	} else {
		/* Old compat. Deprecated */
		clear_trusted_flags(&flag);
	}

	/*
	 * A __nullable member only matters where NULL would otherwise be
	 * assumed away, which is anywhere but on a plain or an untrusted
	 * pointer: those are probed on a dereference, which tolerates NULL, and
	 * the BTF_TYPE_SAFE_*_OR_NULL lists never applied to them either. A
	 * per-CPU pointer counts, per_cpu_ptr() does not check for NULL.
	 */
	if (bpf_may_fault_on_deref(PTR_TO_BTF_ID | (flag & ~PTR_MAYBE_NULL)))
		flag &= ~PTR_MAYBE_NULL;

	if (atype == BPF_READ && value_regno >= 0) {
		u32 parent_id = reg_lifetime_id(env, reg);

		ret = mark_btf_ld_reg(env, regs, value_regno, ret, reg->btf, btf_id, flag);
		if (ret < 0)
			return ret;
		if ((regs[value_regno].type & PTR_TRUSTED) &&
		    !(regs[value_regno].type & (MEM_RCU | MEM_PERCPU | MEM_USER)))
			regs[value_regno].parent_id = parent_id;
	}

	return 0;
}

static int check_ptr_to_map_access(struct bpf_verifier_env *env,
				   struct bpf_reg_state *regs, struct bpf_reg_state *reg,
				   argno_t argno, int off, int size,
				   enum bpf_access_type atype,
				   int value_regno)
{
	struct bpf_map *map = reg->map_ptr;
	struct bpf_reg_state map_reg;
	enum bpf_type_flag flag = 0;
	const struct btf_type *t;
	const char *tname;
	u32 btf_id;
	int ret;

	if (!btf_vmlinux) {
		verbose(env, "map_ptr access not supported without CONFIG_DEBUG_INFO_BTF\n");
		return -ENOTSUPP;
	}

	if (!map->ops->map_btf_id || !*map->ops->map_btf_id) {
		verbose(env, "map_ptr access not supported for map type %d\n",
			map->map_type);
		return -ENOTSUPP;
	}

	t = btf_type_by_id(btf_vmlinux, *map->ops->map_btf_id);
	tname = btf_name_by_offset(btf_vmlinux, t->name_off);

	if (!env->allow_ptr_leaks) {
		verbose(env,
			"'struct %s' access is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
			tname);
		return -EPERM;
	}

	if (off < 0) {
		verbose(env, "%s is %s invalid negative access: off=%d\n",
			reg_arg_name(env, argno), tname, off);
		return -EACCES;
	}

	if (atype != BPF_READ) {
		verbose(env, "only read from %s is supported\n", tname);
		return -EACCES;
	}

	/* Simulate access to a PTR_TO_BTF_ID */
	memset(&map_reg, 0, sizeof(map_reg));
	ret = mark_btf_ld_reg(env, &map_reg, 0, PTR_TO_BTF_ID,
			      btf_vmlinux, *map->ops->map_btf_id, 0);
	if (ret < 0)
		return ret;
	ret = btf_struct_access(&env->log, &map_reg, off, size, atype, &btf_id, &flag, NULL);
	if (ret < 0)
		return ret;

	if (value_regno >= 0) {
		ret = mark_btf_ld_reg(env, regs, value_regno, ret, btf_vmlinux, btf_id, flag);
		if (ret < 0)
			return ret;
	}

	return 0;
}

/*
 * Check that the stack access at the given offset is within bounds. The
 * maximum valid offset is -1.
 *
 * The minimum valid offset is -env->stack_limit for writes, and
 * -state->allocated_stack for reads.
 */
static int check_stack_slot_within_bounds(struct bpf_verifier_env *env,
                                          s64 off,
                                          struct bpf_func_state *state,
                                          enum bpf_access_type t)
{
	int min_valid_off;

	if (t == BPF_WRITE || env->allow_uninit_stack)
		min_valid_off = -(int)env->stack_limit;
	else
		min_valid_off = -state->allocated_stack;

	if (off < min_valid_off || off > -1)
		return -EACCES;
	return 0;
}

/* Check that the stack access at 'regno + off' falls within the maximum stack
 * bounds.
 *
 * 'off' includes `regno->offset`, but not its dynamic part (if any).
 */
static int check_stack_access_within_bounds(
		struct bpf_verifier_env *env, struct bpf_reg_state *reg,
		argno_t argno, int off, int access_size,
		enum bpf_access_type type)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	s64 min_off, max_off;
	int err;
	char *err_extra;

	if (type == BPF_READ)
		err_extra = " read from";
	else
		err_extra = " write to";

	if (tnum_is_const(reg->var_off)) {
		min_off = (s64)reg->var_off.value + off;
		max_off = min_off + access_size;
	} else {
		if (offset_is_far(reg)) {
			verbose(env, "invalid unbounded variable-offset%s stack %s\n",
				err_extra, reg_arg_name(env, argno));
			return -EACCES;
		}
		min_off = reg_smin(reg) + off;
		max_off = reg_smax(reg) + off + access_size;
	}

	err = check_stack_slot_within_bounds(env, min_off, state, type);
	if (!err && max_off > 0)
		err = -EINVAL; /* out of stack access into non-negative offsets */
	if (!err && access_size < 0)
		/* access_size should not be negative (or overflow an int); others checks
		 * along the way should have prevented such an access.
		 */
		err = -EFAULT; /* invalid negative access size; integer overflow? */

	if (err) {
		if (tnum_is_const(reg->var_off)) {
			verbose(env, "invalid%s stack %s off=%lld size=%d\n",
				err_extra, reg_arg_name(env, argno), min_off, access_size);
		} else {
			char tn_buf[48];

			tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
			verbose(env, "invalid variable-offset%s stack %s var_off=%s off=%d size=%d\n",
				err_extra, reg_arg_name(env, argno), tn_buf, off, access_size);
		}
		return err;
	}

	/* the callers look at each byte */
	bpf_add_cost(env, max_off - min_off, BPF_COST_COPY);

	/*
	 * Every stack access passes through here, including buffers passed to
	 * helpers and kfuncs and accesses into a caller's frame, so check the
	 * fastcall contract of the frame that owns the slots once for all of
	 * them. An empty range touches no stack and keeps the rewrite enabled.
	 */
	if (min_off < max_off)
		check_fastcall_stack_contract(env, state, env->insn_idx, min_off,
					      !tnum_is_const(reg->var_off) ||
					      env->prev_insn_idx == env->insn_idx);

	/* Note that there is no stack access with offset zero, so the needed stack
	 * size is -min_off, not -min_off+1.
	 */
	return grow_stack_state(env, state, -min_off /* size */);
}

static bool get_func_retval_range(struct bpf_prog *prog,
				  struct bpf_retval_range *range)
{
	if (IS_ENABLED(CONFIG_BPF_LSM) && prog->type == BPF_PROG_TYPE_LSM &&
		prog->expected_attach_type == BPF_LSM_MAC &&
		prog->aux->attach_func_proto->type) {
		bpf_lsm_get_retval_range(prog, range);
		return true;
	}
	return false;
}

static void add_scalar_to_reg(struct bpf_reg_state *dst_reg, s64 val)
{
	struct scalar off;

	if (!val)
		return;

	scalar_set_const(&off, val);
	scalar_add(scalar_of(dst_reg), scalar_of(dst_reg), &off);
	reg_bounds_sync(dst_reg);
}

/* there is no support for callx in the interpreter */
static int require_callx_jit(struct bpf_verifier_env *env)
{
	if (!env->prog->jit_requested) {
		verbose(env, "JIT is required to use callx\n");
		return -EOPNOTSUPP;
	}
	if (!bpf_jit_supports_callx()) {
		verbose(env, "JIT doesn't support callx\n");
		return -EOPNOTSUPP;
	}
	env->prog->jit_required = true;
	return 0;
}

static void mark_reg_func_ptr(struct bpf_verifier_env *env, struct bpf_reg_state *regs,
			      int regno, int subprog)
{
	mark_reg_known_zero(env, regs, regno);
	regs[regno].type = PTR_TO_FUNC;
	regs[regno].subprogno = subprog;
}

/*
 * A load from a table of functions gives one register: a pointer to one of a set of functions.
 * One state for each function would differ in nothing else up to the call, and there every
 * function of the set is verified.
 * Equal sets have the same number, so registers are compared as they are.
 */
static int mark_reg_func_set(struct bpf_verifier_env *env, struct bpf_reg_state *regs, int regno,
			     const u32 *subprogs, u32 n)
{
	struct bpf_func_set *set;
	u64 key;
	int i;

	mark_reg_func_ptr(env, regs, regno, n == 1 ? subprogs[0] : 0);
	if (n == 1)
		return 0;

	/* sets with the same hash have keys in a row */
	key = (u64)jhash2(subprogs, n, 0) << 32;
	for (; (i = bpf_index_find(&env->func_set_index, key)) >= 0; key++) {
		set = env->func_sets[i];
		if (set->cnt == n && !memcmp(set->subprog, subprogs, n * sizeof(*subprogs)))
			break;
	}
	if (i < 0) {
		i = env->func_set_cnt;
		set = kvzalloc_flex(*set, subprog, n, BPF_VERIFIER_GFP);
		/* nothing fails between the entry of the index and the set that it stands for */
		if (!set || !bpf_table_next(env->func_sets, i) ||
		    bpf_index_add(&env->func_set_index, key, i)) {
			kvfree(set);
			return -ENOMEM;
		}
		env->mem += struct_size(set, subprog, n);
		set->cnt = n;
		memcpy(set->subprog, subprogs, n * sizeof(*subprogs));
		env->func_sets[env->func_set_cnt++] = set;
	}
	regs[regno].func_set = i + 1;
	return 0;
}

/* Count up to 'limit' offsets in [min_off, max_off] that the read is possible at */
static u32 count_read_offsets(struct tnum offs, u64 min_off, u64 max_off, u32 limit)
{
	u64 o = min_off, next;
	u32 cnt = 0;

	if (!tnum_in(offs, tnum_const(o))) {
		next = tnum_step(offs, o);
		if (next <= o)
			return 0;
		o = next;
	}
	while (o <= max_off && cnt < limit) {
		cnt++;
		next = tnum_step(offs, o);
		if (next <= o)
			break;
		o = next;
	}
	return cnt;
}

/*
 * A read from a frozen read-only map that has pointers to functions, see
 * resolve_func_ptrs(). The bounds and var_off of the offset tell where the read
 * is possible at, e.g. var_off is the stride of the elements of an array.
 * A read of exactly one pointer yields PTR_TO_FUNC. When the offset is variable
 * and only pointers can be read, which is how an element of a table of
 * functions is loaded, it is one of them, see mark_reg_func_set(). Other
 * reads that overlap with a pointer are rejected, because their result is not
 * known until the program is jitted.
 *
 * Return -ENOENT if there are no pointers to functions in the bytes that are read.
 */
static int check_func_ptr_read(struct bpf_verifier_env *env, struct bpf_reg_state *reg, int off,
			       int size, int value_regno)
{
	u64 min_off = reg_umin(reg) + off, max_off = reg_umax(reg) + off;
	struct tnum offs = tnum_add(reg->var_off, tnum_const(off));
	struct bpf_reg_state *regs = cur_regs(env);
	struct bpf_map *map = reg->map_ptr;
	unsigned long *found __free(kvfree) = NULL;
	u32 *targets __free(kvfree) = NULL;
	struct bpf_func_ptr *ptrs;
	u32 i, cnt, n = 0;
	u64 o, lo, hi;
	int err, subprog;

	ptrs = bpf_map_range_func_ptrs(env, map, min_off, max_off - min_off + size, &cnt);
	if (!ptrs)
		return -ENOENT;
	err = bpf_add_cost_and_check(env, cnt * sizeof(u64), BPF_COST_COPY);
	if (err)
		return err;
	targets = kvmalloc_array(min(cnt, env->subprog_cnt), sizeof(*targets), BPF_VERIFIER_GFP);
	found = kvcalloc(BITS_TO_LONGS(env->subprog_cnt), sizeof(long), BPF_VERIFIER_GFP);
	if (!targets || !found)
		return -ENOMEM;

	for (i = 0; i < cnt; i++) {
		if (bpf_must_abort())
			return -EINTR;
		/* the offsets at which the read overlaps with the pointer */
		lo = ptrs[i].map_off >= size ? ptrs[i].map_off - size + 1 : 0;
		lo = max(lo, min_off);
		hi = min(ptrs[i].map_off + sizeof(u64) - 1, max_off);
		for (o = lo; o <= hi; o++) {
			if (!tnum_in(offs, tnum_const(o)))
				continue;
			if (o != ptrs[i].map_off || size != sizeof(u64) || value_regno < 0)
				goto overlap;
			subprog = bpf_find_subprog(env, ptrs[i].xlated_off);
			if (verifier_bug_if(subprog <= 0, env,
					    "no function at insn %u for map '%s' offset %u",
					    ptrs[i].xlated_off, map->name, ptrs[i].map_off))
				return -EFAULT;
			__set_bit(subprog, found);
			n++;
		}
	}
	/* pointers are next to what is read, e.g. the data of an array of vtables */
	if (!n)
		return -ENOENT;
	/* either every offset that the read is possible at is a pointer or none */
	if (count_read_offsets(offs, min_off, max_off, n + 1) != n)
		goto overlap;

	/* the map has the offset of the function until the program is jitted */
	err = require_callx_jit(env);
	if (err)
		return err;

	n = 0;
	for_each_set_bit(subprog, found, env->subprog_cnt)
		targets[n++] = subprog;
	return mark_reg_func_set(env, regs, value_regno, targets, n);

overlap:
	verbose(env, "read of %d bytes at offset [%llu,%llu] of map '%s' overlaps with a pointer to a function\n",
		size, min_off, max_off, map->name);
	return -EACCES;
}

static int check_map_mem_read(struct bpf_verifier_env *env, struct bpf_reg_state *reg, int off,
			      int bpf_size, int value_regno, bool is_ldsx)
{
	struct bpf_reg_state *regs = cur_regs(env);
	int size = bpf_size_to_bytes(bpf_size);
	struct bpf_map *map = reg->map_ptr;
	int err;

	switch (map->map_type) {
	case BPF_MAP_TYPE_INSN_ARRAY:
		if (bpf_size != BPF_DW) {
			verbose(env, "Invalid read of %d bytes from insn_array\n", size);
			return -EACCES;
		}
		regs[value_regno] = *reg;
		add_scalar_to_reg(&regs[value_regno], off);
		regs[value_regno].type = PTR_TO_INSN;
		return 0;
	case BPF_MAP_TYPE_PERCPU_ARRAY:
		goto reg_unknown;
	default:
		break;
	}

	if (env->func_ptr_cnt) {
		err = check_func_ptr_read(env, reg, off, size, value_regno);
		if (err != -ENOENT)
			return err;
	}

	/* If map is read-only, track its contents as scalars. */
	if (tnum_is_const(reg->var_off) &&
	    bpf_map_is_rdonly(map) &&
	    map->ops->map_direct_value_addr) {
		int map_off = off + reg->var_off.value;
		u64 val = 0;

		err = bpf_map_direct_read(map, map_off, size, &val, is_ldsx);
		if (err)
			return err;

		regs[value_regno].type = SCALAR_VALUE;
		__mark_reg_known(&regs[value_regno], val);
		return 0;
	}

reg_unknown:
	mark_reg_unknown(env, regs, value_regno);
	return 0;
}

/* check whether memory at (regno + off) is accessible for t = (read | write)
 * if t==write, value_regno is a register which value is stored into memory
 * if t==read, value_regno is a register which will receive the value from memory
 * if t==write && value_regno==-1, some unknown value is stored into memory
 * if t==read && value_regno==-1, don't care what we read from memory
 */
static int check_mem_access(struct bpf_verifier_env *env, int insn_idx, struct bpf_reg_state *reg, argno_t argno,
			    int off, int bpf_size, enum bpf_access_type t,
			    int value_regno, bool strict_alignment_once, bool is_ldsx)
{
	struct bpf_reg_state *regs = cur_regs(env);
	enum bpf_reg_type ptr_type = reg->type;
	int size, err = 0;

	size = bpf_size_to_bytes(bpf_size);
	if (size < 0)
		return size;

	err = check_ptr_alignment(env, reg, off, size, strict_alignment_once);
	if (err) {
		bpf_note_needs_ptr(env, reg);
		return err;
	}

	if (reg->type == PTR_TO_MAP_KEY) {
		if (t == BPF_WRITE) {
			verbose(env, "write to change key %s not allowed\n",
				reg_arg_name(env, argno));
			return -EACCES;
		}

		err = check_mem_region_access(env, reg, argno, off, size,
					      reg->map_ptr->key_size, false);
		if (err)
			return err;
		if (value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else if (reg->type == PTR_TO_MAP_VALUE) {
		struct btf_field *kptr_field = NULL;

		if (t == BPF_WRITE && value_regno >= 0 &&
		    is_pointer_value(env, value_regno)) {
			verbose(env, "R%d leaks addr into map\n", value_regno);
			return -EACCES;
		}
		err = check_map_access_type(env, reg, off, size, t);
		if (err)
			return err;
		err = check_map_access(env, reg, argno, off, size, false, ACCESS_DIRECT);
		if (err)
			return err;
		if (tnum_is_const(reg->var_off))
			kptr_field = btf_record_find(reg->map_ptr->record,
						     off + reg->var_off.value, BPF_KPTR | BPF_UPTR);
		if (kptr_field) {
			err = check_map_kptr_access(env, value_regno, insn_idx, kptr_field);
		} else if (t == BPF_READ && value_regno >= 0) {
			err = check_map_mem_read(env, reg, off, bpf_size, value_regno, is_ldsx);
		}
	} else if (base_type(reg->type) == PTR_TO_MEM) {
		bool rdonly_mem = type_is_rdonly_mem(reg->type);
		bool rdonly_untrusted = rdonly_mem && (reg->type & PTR_UNTRUSTED);

		if (type_may_be_null(reg->type)) {
			verbose(env, "%s invalid mem access '%s'\n", reg_arg_name(env, argno),
				reg_type_str(env, reg->type));
			bpf_diag_invalid_deref(env, insn_idx, reg_from_argno(argno),
					       reg_arg_name(env, argno), reg,
						      BPF_DIAG_DEREF_NULLABLE_PTR, 0);
			return -EACCES;
		}

		if (t == BPF_WRITE && rdonly_mem) {
			verbose(env, "%s cannot write into %s\n",
				reg_arg_name(env, argno), reg_type_str(env, reg->type));
			return -EACCES;
		}

		if (t == BPF_WRITE && value_regno >= 0 &&
		    is_pointer_value(env, value_regno)) {
			verbose(env, "R%d leaks addr into mem\n", value_regno);
			return -EACCES;
		}

		if (rdonly_untrusted && !env->allow_ptr_leaks) {
			verbose(env, "%s access is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
				reg_type_str(env, reg->type));
			bpf_diag_policy(env, insn_idx, "read from untrusted read-only memory",
					"the access requires CAP_PERFMON",
					"Load the program with CAP_PERFMON, or avoid dereferencing untrusted pointers.");
			return -EPERM;
		}

		/*
		 * Accesses to untrusted PTR_TO_MEM are done through probe
		 * instructions, hence no need to check bounds in that case.
		 */
		if (!rdonly_untrusted)
			err = check_mem_region_access(env, reg, argno, off, size,
						      reg->mem_size, false);
		if (!err && value_regno >= 0 && (t == BPF_READ || rdonly_mem))
			mark_reg_unknown(env, regs, value_regno);
	} else if (reg->type == PTR_TO_CTX) {
		struct bpf_insn_access_aux info = {
			.reg_type = SCALAR_VALUE,
			.is_ldsx = is_ldsx,
			.log = &env->log,
		};
		struct bpf_retval_range range;

		if (t == BPF_WRITE && value_regno >= 0 &&
		    is_pointer_value(env, value_regno)) {
			verbose(env, "R%d leaks addr into ctx\n", value_regno);
			return -EACCES;
		}

		err = check_ctx_access(env, insn_idx, reg, argno, off, size, t, &info);
		if (!err && t == BPF_READ && value_regno >= 0) {
			mark_ctx_reg(env, &regs[value_regno], &info);
			if (info.reg_type == SCALAR_VALUE && info.is_retval &&
			    get_func_retval_range(env->prog, &range)) {
				err = __mark_reg_s32_range(env, regs, value_regno,
							   range.minval, range.maxval);
				if (err)
					return err;
			}
		}

	} else if (reg->type == PTR_TO_STACK) {
		/* Basic bounds checks. */
		err = check_stack_access_within_bounds(env, reg, argno, off, size, t);
		if (err)
			return err;

		if (t == BPF_READ)
			err = check_stack_read(env, reg, argno, off, size,
					       value_regno);
		else
			err = check_stack_write(env, reg, off, size,
						value_regno, insn_idx);
	} else if (reg_is_pkt_pointer(reg)) {
		if (t == BPF_WRITE && !may_access_direct_pkt_data(env, NULL, t)) {
			verbose(env, "cannot write into packet\n");
			return -EACCES;
		}
		if (t == BPF_WRITE && value_regno >= 0 &&
		    is_pointer_value(env, value_regno)) {
			verbose(env, "R%d leaks addr into packet\n",
				value_regno);
			return -EACCES;
		}
		err = check_packet_access(env, reg, argno, off, size, false);
		if (!err && t == BPF_READ && value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else if (reg->type == PTR_TO_FLOW_KEYS) {
		if (t == BPF_WRITE && value_regno >= 0 &&
		    is_pointer_value(env, value_regno)) {
			verbose(env, "R%d leaks addr into flow keys\n",
				value_regno);
			return -EACCES;
		}

		err = check_flow_keys_access(env, reg, argno, off, size);
		if (!err && t == BPF_READ && value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else if (type_is_sk_pointer(reg->type)) {
		if (t == BPF_WRITE) {
			verbose(env, "%s cannot write into %s\n",
				reg_arg_name(env, argno), reg_type_str(env, reg->type));
			return -EACCES;
		}
		err = check_sock_access(env, insn_idx, reg, argno, off, size, t);
		if (!err && value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else if (reg->type == PTR_TO_TP_BUFFER) {
		err = check_tp_buffer_access(env, reg, argno, off, size);
		if (!err && t == BPF_READ && value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else if (base_type(reg->type) == PTR_TO_BTF_ID &&
		   !type_may_be_null(reg->type)) {
		err = check_ptr_to_btf_access(env, regs, reg, argno, off, size, t,
					      value_regno);
	} else if (reg->type == CONST_PTR_TO_MAP) {
		err = check_ptr_to_map_access(env, regs, reg, argno, off, size, t,
					      value_regno);
	} else if (base_type(reg->type) == PTR_TO_BUF &&
		   !type_may_be_null(reg->type)) {
		bool rdonly_mem = type_is_rdonly_mem(reg->type);
		u32 *max_access;

		if (rdonly_mem) {
			if (t == BPF_WRITE) {
				verbose(env, "%s cannot write into %s\n",
					reg_arg_name(env, argno), reg_type_str(env, reg->type));
				return -EACCES;
			}
			max_access = &env->prog->aux->max_rdonly_access;
		} else {
			max_access = &env->prog->aux->max_rdwr_access;
		}

		err = check_buffer_access(env, reg, argno, off, size, false,
					  max_access, t == BPF_WRITE);

		if (!err && value_regno >= 0 && (rdonly_mem || t == BPF_READ))
			mark_reg_unknown(env, regs, value_regno);
	} else if (reg->type == PTR_TO_ARENA) {
		if (t == BPF_READ && value_regno >= 0)
			mark_reg_unknown(env, regs, value_regno);
	} else {
		enum bpf_diag_invalid_deref_kind kind = BPF_DIAG_DEREF_INVALID_PTR;

		verbose(env, "%s invalid mem access '%s'\n", reg_arg_name(env, argno),
			reg_type_str(env, reg->type));
		bpf_note_needs_ptr(env, reg);
		if (reg->type == SCALAR_VALUE)
			kind = BPF_DIAG_DEREF_SCALAR;
		else if (type_may_be_null(reg->type))
			kind = BPF_DIAG_DEREF_NULLABLE_PTR;
		bpf_diag_invalid_deref(env, insn_idx, reg_from_argno(argno),
				       reg_arg_name(env, argno), reg, kind, 0);
		return -EACCES;
	}

	if (!err && size < BPF_REG_SIZE && value_regno >= 0 && t == BPF_READ &&
	    regs[value_regno].type == SCALAR_VALUE) {
		if (!is_ldsx) {
			/* b/h/w load zero-extends, mark upper bits as known 0 */
			coerce_scalar_to_size(scalar_of(&regs[value_regno]), size);
		} else {
			coerce_scalar_to_size_sx(scalar_of(&regs[value_regno]), size);
		}
	}

	if (!err && bpf_is_mem_insn(&env->prog->insnsi[insn_idx]) && ptr_type != PTR_TO_STACK)
		mark_non_stack_access(env, insn_idx);

	/* check_ptr_alignment() has seen the offset. The program chooses the base of mem. */
	if (!err && strict_alignment_once && size > 1 && base_type(ptr_type) == PTR_TO_MEM)
		env->insn_aux_data[insn_idx].maybe_misaligned = true;

	return err;
}

static int save_aux_ptr_type(struct bpf_verifier_env *env, enum bpf_reg_type type,
			     bool allow_trust_mismatch);

static struct bpf_insn_aux_data *cur_aux(const struct bpf_verifier_env *env);
static int fixups_differ(struct bpf_verifier_env *env, const char *msg);

static int check_load_mem(struct bpf_verifier_env *env, struct bpf_insn *insn,
			  bool strict_alignment_once, bool is_ldsx,
			  bool allow_trust_mismatch, const char *ctx)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *regs = cur_regs(env);
	enum bpf_reg_type src_reg_type;
	int err;

	/* Handle stack arg read */
	if (is_stack_arg_ldx(insn)) {
		err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
		if (err)
			return err;
		return check_stack_arg_read(env, state, insn->off, insn->dst_reg);
	}

	/* check src operand */
	err = check_reg_arg(env, insn->src_reg, SRC_OP);
	if (err)
		return err;

	/* check dst operand */
	err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
	if (err)
		return err;

	src_reg_type = regs[insn->src_reg].type;
	err = check_arena_site(env, &regs[insn->src_reg]);
	if (err)
		return err;

	/* A flexible array has no end, see btf_struct_access(). A far load from it can fault. */
	if (base_type(src_reg_type) == PTR_TO_BTF_ID && offset_is_far(&regs[insn->src_reg])) {
		if (BPF_CLASS(insn->code) != BPF_LDX) {
			verbose(env, "BPF_ATOMIC loads from R%d with a far offset is not allowed\n",
				insn->src_reg);
			return -EACCES;
		}
		src_reg_type |= PTR_UNTRUSTED;
	}
	/* a fill copies it from the slot, see mark_from_unproven(); dst can be src */
	regs[insn->dst_reg].from_unproven = regs[insn->src_reg].from_unproven;

	/*
	 * check_stack_read_fixed_off() may refine the modification's origin to
	 * the source stack slot.
	 */
	bpf_diag_mod_begin(env, &regs[insn->dst_reg], NULL, BPF_DIAG_MOD_WRITE);
	err = check_mem_access(env, env->insn_idx, regs + insn->src_reg,
			       argno_from_reg(insn->src_reg), insn->off,
			       BPF_SIZE(insn->code), BPF_READ, insn->dst_reg,
			       strict_alignment_once, is_ldsx);
	/*
	 * Paths through a kernel struct pointer and through other pointers
	 * may share the insn, see save_aux_ptr_type(). Record a load that did
	 * not produce an arena pointer from an __arena member, the only load
	 * through a kernel struct pointer that does, next to the one
	 * check_arena_member_load() records. Fail if the insn has both.
	 */
	if (!err && !(base_type(src_reg_type) == PTR_TO_BTF_ID &&
		      regs[insn->dst_reg].type == PTR_TO_ARENA))
		cur_aux(env)->non_arena_load = true;
	if (!err && cur_aux(env)->arena_member && cur_aux(env)->non_arena_load)
		return fixups_differ(env, "an insn loads an arena pointer member on one path and something else on another");
	err = err ?: save_aux_ptr_type(env, src_reg_type,
				       allow_trust_mismatch);
	err = err ?: reg_bounds_sanity_check(env, &regs[insn->dst_reg], ctx);
	if (!err)
		bpf_diag_mod_end(env);

	return err;
}

static int check_store_reg(struct bpf_verifier_env *env, struct bpf_insn *insn,
			   bool strict_alignment_once)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *regs = cur_regs(env);
	enum bpf_reg_type dst_reg_type;
	int err;

	/* Handle stack arg write */
	if (is_stack_arg_stx(insn)) {
		err = check_reg_arg(env, insn->src_reg, SRC_OP);
		if (err)
			return err;
		return check_stack_arg_write(env, state, insn->off, regs + insn->src_reg);
	}

	/* check src1 operand */
	err = check_reg_arg(env, insn->src_reg, SRC_OP);
	if (err)
		return err;

	/* check src2 operand */
	err = check_reg_arg(env, insn->dst_reg, SRC_OP);
	if (err)
		return err;

	dst_reg_type = regs[insn->dst_reg].type;
	err = check_arena_site(env, &regs[insn->dst_reg]);
	if (err)
		return err;

	/* Check if (dst_reg + off) is writeable. */
	err = check_mem_access(env, env->insn_idx, regs + insn->dst_reg,
			       argno_from_reg(insn->dst_reg), insn->off,
			       BPF_SIZE(insn->code), BPF_WRITE, insn->src_reg,
			       strict_alignment_once, false);
	err = err ?: save_aux_ptr_type(env, dst_reg_type, false);

	return err;
}

static int check_atomic_rmw(struct bpf_verifier_env *env,
			    struct bpf_insn *insn)
{
	struct bpf_reg_state *dst_reg;
	int load_reg;
	int err;

	if (BPF_SIZE(insn->code) != BPF_W && BPF_SIZE(insn->code) != BPF_DW) {
		verbose(env, "invalid atomic operand size\n");
		return -EINVAL;
	}

	/* check src1 operand */
	err = check_reg_arg(env, insn->src_reg, SRC_OP);
	if (err)
		return err;

	/* check src2 operand */
	err = check_reg_arg(env, insn->dst_reg, SRC_OP);
	if (err)
		return err;

	if (insn->imm == BPF_CMPXCHG) {
		/* Check comparison of R0 with memory location */
		const u32 aux_reg = BPF_REG_0;

		err = check_reg_arg(env, aux_reg, SRC_OP);
		if (err)
			return err;

		if (is_pointer_value(env, aux_reg)) {
			verbose(env, "R%d leaks addr into mem\n", aux_reg);
			return -EACCES;
		}
	}

	if (is_pointer_value(env, insn->src_reg)) {
		verbose(env, "R%d leaks addr into mem\n", insn->src_reg);
		return -EACCES;
	}

	if (!atomic_ptr_type_ok(env, insn->dst_reg, insn)) {
		verbose(env, "BPF_ATOMIC stores into R%d %s is not allowed\n",
			insn->dst_reg,
			reg_type_str(env, reg_state(env, insn->dst_reg)->type));
		return -EACCES;
	}

	/* load_reg may be dst_reg. Look at dst_reg before it's marked as unknown. */
	err = check_arena_site(env, cur_regs(env) + insn->dst_reg);
	if (err)
		return err;

	load_reg = bpf_atomic_load_reg(insn);
	if (load_reg >= 0) {
		/* check and record load of old value */
		err = check_reg_arg(env, load_reg, DST_OP);
		if (err)
			return err;
	}

	dst_reg = cur_regs(env) + insn->dst_reg;

	/* Check whether we can read the memory, with second call for fetch
	 * case to simulate the register fill.
	 */
	err = check_mem_access(env, env->insn_idx, dst_reg, argno_from_reg(insn->dst_reg), insn->off,
			       BPF_SIZE(insn->code), BPF_READ, -1, true, false);
	if (!err && load_reg >= 0) {
		bpf_diag_mod_begin(env, cur_regs(env) + load_reg, NULL, BPF_DIAG_MOD_WRITE);
		err = check_mem_access(env, env->insn_idx, dst_reg, argno_from_reg(insn->dst_reg),
				       insn->off, BPF_SIZE(insn->code),
				       BPF_READ, load_reg, true, false);
		if (!err)
			bpf_diag_mod_end(env);
	}
	if (err)
		return err;

	err = save_aux_ptr_type(env, dst_reg->type, false);
	if (err)
		return err;
	/* Check whether we can write into the same memory. */
	err = check_mem_access(env, env->insn_idx, dst_reg, argno_from_reg(insn->dst_reg), insn->off,
			       BPF_SIZE(insn->code), BPF_WRITE, -1, true, false);
	if (err)
		return err;
	return 0;
}

static int check_atomic_load(struct bpf_verifier_env *env,
			     struct bpf_insn *insn)
{
	int err;

	err = check_reg_arg(env, insn->src_reg, SRC_OP);
	if (err)
		return err;

	if (!atomic_ptr_type_ok(env, insn->src_reg, insn)) {
		verbose(env, "BPF_ATOMIC loads from R%d %s is not allowed\n",
			insn->src_reg,
			reg_type_str(env, reg_state(env, insn->src_reg)->type));
		return -EACCES;
	}

	return check_load_mem(env, insn, true, false, false, "atomic_load");
}

static int check_atomic_store(struct bpf_verifier_env *env,
			      struct bpf_insn *insn)
{
	int err;

	err = check_store_reg(env, insn, true);
	if (err)
		return err;

	if (!atomic_ptr_type_ok(env, insn->dst_reg, insn)) {
		verbose(env, "BPF_ATOMIC stores into R%d %s is not allowed\n",
			insn->dst_reg,
			reg_type_str(env, reg_state(env, insn->dst_reg)->type));
		return -EACCES;
	}

	return 0;
}

static int check_atomic(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	switch (insn->imm) {
	case BPF_ADD:
	case BPF_ADD | BPF_FETCH:
	case BPF_AND:
	case BPF_AND | BPF_FETCH:
	case BPF_OR:
	case BPF_OR | BPF_FETCH:
	case BPF_XOR:
	case BPF_XOR | BPF_FETCH:
	case BPF_XCHG:
	case BPF_CMPXCHG:
		return check_atomic_rmw(env, insn);
	case BPF_LOAD_ACQ:
		if (BPF_SIZE(insn->code) == BPF_DW && BITS_PER_LONG != 64) {
			verbose(env,
				"64-bit load-acquires are only supported on 64-bit arches\n");
			return -EOPNOTSUPP;
		}
		return check_atomic_load(env, insn);
	case BPF_STORE_REL:
		if (BPF_SIZE(insn->code) == BPF_DW && BITS_PER_LONG != 64) {
			verbose(env,
				"64-bit store-releases are only supported on 64-bit arches\n");
			return -EOPNOTSUPP;
		}
		return check_atomic_store(env, insn);
	default:
		verbose(env, "BPF_ATOMIC uses invalid atomic opcode %02x\n",
			insn->imm);
		return -EINVAL;
	}
}

/* When register 'regno' is used to read the stack (either directly or through
 * a helper function) make sure that it's within stack boundary and, depending
 * on the access type and privileges, that all elements of the stack are
 * initialized.
 *
 * All registers that have been spilled on the stack in the slots within the
 * read offsets are marked as read.
 */
static int check_stack_range_initialized(
		struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno, int off,
		int access_size, bool zero_size_allowed,
		enum bpf_access_type type, struct bpf_call_arg_meta *meta)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	int err, min_off, max_off, i, j, slot, spi;
	/* Some accesses can write anything into the stack, others are
	 * read-only.
	 */
	bool clobber = type == BPF_WRITE;
	/*
	 * Negative access_size signals global subprog arg check where
	 * STACK_POISON slots are acceptable. static stack liveness
	 * might have determined that subprog doesn't read them,
	 * but BTF based global subprog validation isn't accurate enough.
	 */
	bool allow_poison = access_size < 0 || clobber;
	u32 arg_slot = arg_slot_from_argno(argno);
	bool uninit = clobber && meta && arg_slot < MAX_BPF_FUNC_ARGS &&
		      (meta->arg_raw_mem.mask & BIT(arg_slot));
	bool var_size = meta && arg_slot < MAX_BPF_FUNC_ARGS &&
			(meta->arg_raw_mem.var_size_mask & BIT(arg_slot));
	bool raw_mode = uninit && env->allow_uninit_stack && !var_size;

	access_size = abs(access_size);

	if (access_size == 0 && !zero_size_allowed) {
		verbose(env, "invalid zero-sized read\n");
		return -EACCES;
	}

	err = check_stack_access_within_bounds(env, reg, argno, off, access_size, type);
	if (err)
		return err;

	if (tnum_is_const(reg->var_off)) {
		min_off = max_off = reg->var_off.value + off;
	} else {
		/* Variable offset is prohibited for unprivileged mode for
		 * simplicity since it requires corresponding support in
		 * Spectre masking for stack ALU.
		 * See also retrieve_ptr_limit().
		 */
		if (!env->bypass_spec_v1) {
			char tn_buf[48];

			tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
			verbose(env, "%s variable offset stack access prohibited for !root, var_off=%s\n",
				reg_arg_name(env, argno), tn_buf);
			return -EACCES;
		}
		/*
		 * The call may touch any byte in the possible range, but does not
		 * definitely initialize all of it. Fall back to ordinary stack checks.
		 */
		raw_mode = false;

		min_off = reg_smin(reg) + off;
		max_off = reg_smax(reg) + off;
	}

	/* Unprivileged outputs retain each byte's initialization state. */
	if (raw_mode) {
		meta->arg_raw_mem.size[arg_slot] = access_size;
		return 0;
	}

	for (i = min_off; i < max_off + access_size; i++) {
		struct bpf_stack_state *ss;
		u8 *stype;

		/* The byte is between two accesses. See size_at_max_offset() for @var_size. */
		if (reg->step > 1 && !var_size &&
		    imod(i - off - reg->base, reg->step) >= access_size)
			continue;
		slot = -i - 1;
		spi = slot / BPF_REG_SIZE;
		if (state->allocated_stack <= slot) {
			verbose(env, "allocated_stack too small\n");
			return -EFAULT;
		}

		ss = bpf_stack_slot(state, spi);
		stype = &ss->slot_type[slot % BPF_REG_SIZE];
		if (*stype == STACK_MISC)
			goto mark;
		if ((*stype == STACK_ZERO) ||
		    (*stype == STACK_INVALID && (uninit || env->allow_uninit_stack))) {
			if (clobber && (*stype != STACK_INVALID || env->allow_uninit_stack)) {
				/* helper can write anything into the stack */
				*stype = STACK_MISC;
			}
			goto mark;
		}

		/*
		 * Only the bytes marked STACK_SPILL hold the spilled register.
		 * The rest of a narrowly spilled slot keeps its previous type
		 * and must be initialized on its own.
		 */
		if (*stype == STACK_SPILL &&
		    (ss->spilled_ptr.type == SCALAR_VALUE ||
		     env->allow_ptr_leaks)) {
			if (clobber) {
				bpf_mark_reg_unknown(&ss->spilled_ptr);
				for (j = 0; j < BPF_REG_SIZE; j++)
					scrub_spilled_slot(&ss->slot_type[j]);
			}
			goto mark;
		}

		if (*stype == STACK_POISON) {
			if (allow_poison) {
				if (uninit && env->allow_uninit_stack)
					*stype = STACK_MISC;
				goto mark;
			}
			verbose(env, "reading from stack %s off %d+%d size %d, slot poisoned by dead code elimination\n",
				reg_arg_name(env, argno), min_off, i - min_off, access_size);
		} else if (tnum_is_const(reg->var_off)) {
			verbose(env, "invalid read from stack %s off %d+%d size %d\n",
				reg_arg_name(env, argno), min_off, i - min_off, access_size);
		} else {
			char tn_buf[48];

			tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
			verbose(env, "invalid read from stack %s var_off %s+%d size %d\n",
				reg_arg_name(env, argno), tn_buf, i - min_off, access_size);
		}
		return -EACCES;
mark:
		;
	}
	return 0;
}

static int check_helper_mem_access(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				   argno_t argno, int access_size,
				   enum bpf_access_type access_type, bool zero_size_allowed,
				   struct bpf_call_arg_meta *meta, bool *known_memory)
{
	struct bpf_reg_state *regs = cur_regs(env);
	u32 *max_access;

	if (known_memory)
		*known_memory = true;

	switch (base_type(reg->type)) {
	case PTR_TO_PACKET:
	case PTR_TO_PACKET_META:
		if (!may_access_direct_pkt_data(env, meta, access_type)) {
			verbose(env, "function access to the packet is not allowed\n");
			return -EACCES;
		}
		return check_packet_access(env, reg, argno, 0, access_size,
					   zero_size_allowed);
	case PTR_TO_MAP_KEY:
		if (access_type == BPF_WRITE) {
			verbose(env, "%s cannot write into %s\n",
				reg_arg_name(env, argno), reg_type_str(env, reg->type));
			return -EACCES;
		}
		return check_mem_region_access(env, reg, argno, 0, access_size,
					       reg->map_ptr->key_size, false);
	case PTR_TO_MAP_VALUE:
		if (reg->map_ptr->map_type == BPF_MAP_TYPE_INSN_ARRAY && !env->allow_ptr_leaks) {
			verbose(env, "%s leaks addr from insn_array\n", reg_arg_name(env, argno));
			return -EACCES;
		}
		if (check_map_access_type(env, reg, 0, access_size, access_type))
			return -EACCES;
		return check_map_access(env, reg, argno, 0, access_size,
					zero_size_allowed, ACCESS_HELPER);
	case PTR_TO_MEM:
		if (type_is_rdonly_mem(reg->type)) {
			if (access_type == BPF_WRITE) {
				verbose(env, "%s cannot write into %s\n",
					reg_arg_name(env, argno), reg_type_str(env, reg->type));
				return -EACCES;
			}
		}
		return check_mem_region_access(env, reg, argno, 0,
					       access_size, reg->mem_size,
					       zero_size_allowed);
	case PTR_TO_BUF:
		if (type_is_rdonly_mem(reg->type)) {
			if (access_type == BPF_WRITE) {
				verbose(env, "%s cannot write into %s\n",
					reg_arg_name(env, argno), reg_type_str(env, reg->type));
				return -EACCES;
			}

			max_access = &env->prog->aux->max_rdonly_access;
		} else {
			max_access = &env->prog->aux->max_rdwr_access;
		}
		return check_buffer_access(env, reg, argno, 0,
					   access_size, zero_size_allowed,
					   max_access, access_type == BPF_WRITE);
	case PTR_TO_STACK:
		return check_stack_range_initialized(
				env, reg,
				argno, 0, access_size,
				zero_size_allowed, access_type, meta);
	case PTR_TO_BTF_ID:
		return check_ptr_to_btf_access(env, regs, reg, argno, 0,
					       access_size, access_type, -1);
	case PTR_TO_CTX:
		/* Only permit reading or writing syscall context using helper calls. */
		if (is_var_ctx_off_allowed(env->prog)) {
			int err = check_mem_region_access(env, reg, argno, 0, access_size, U16_MAX,
							  zero_size_allowed);
			if (err)
				return err;
			if (env->prog->aux->max_ctx_offset < reg_umax(reg) + access_size)
				env->prog->aux->max_ctx_offset = reg_umax(reg) + access_size;
			return 0;
		}
		fallthrough;
	default: /* scalar_value or invalid ptr */
		/* Allow zero-byte read from NULL, regardless of pointer type */
		if (zero_size_allowed && access_size == 0 &&
		    bpf_register_is_null(reg))
			return 0;
		if (known_memory && base_type(reg->type) != PTR_TO_CTX)
			*known_memory = false;

		verbose(env, "%s type=%s ", reg_arg_name(env, argno),
			reg_type_str(env, reg->type));
		verbose(env, "expected=%s\n", reg_type_str(env, PTR_TO_STACK));
		bpf_note_needs_ptr(env, reg);
		return -EACCES;
	}
}

enum bpf_mem_size_failure {
	BPF_MEM_SIZE_FAIL_NONE,
	BPF_MEM_SIZE_FAIL_MEMORY,
	BPF_MEM_SIZE_FAIL_SIZE,
};

/*
 * The check looks at the bytes from the smallest offset to the largest offset plus the size.
 * The largest offset and the largest size do not have to go together:
 *	read(buf + off, 64 - off);
 * So the result is not the size of the access. It is 0 for off = 0..64.
 * The checked bytes of a packet pointer are relative to the pointer. It needs the largest size.
 */
static u32 size_at_max_offset(struct bpf_verifier_env *env, struct bpf_reg_state *mem_reg,
			      struct bpf_reg_state *size_reg, argno_t mem_argno, argno_t size_argno)
{
	u32 type = base_type(mem_reg->type);
	s64 end;

	if ((type != PTR_TO_MAP_VALUE && type != PTR_TO_MEM && type != PTR_TO_STACK) ||
	    reg_smin(mem_reg) <= -BPF_MAX_VAR_OFF || reg_smax(mem_reg) >= BPF_MAX_VAR_OFF)
		return reg_umax(size_reg);
	end = bpf_equations_max_sum(env, reg_from_argno(mem_argno), reg_from_argno(size_argno));
	end = clamp(end, reg_smax(mem_reg) + (s64)reg_umin(size_reg),
		    reg_smax(mem_reg) + (s64)reg_umax(size_reg));
	return end - reg_smax(mem_reg);
}

/* verify arguments to helpers or kfuncs consisting of a pointer and an access
 * size.
 *
 * @mem_reg contains the pointer, @size_reg contains the access size.
 */
static int check_mem_size_reg(struct bpf_verifier_env *env,
			      struct bpf_reg_state *mem_reg,
			      struct bpf_reg_state *size_reg, argno_t mem_argno,
			      argno_t size_argno, u32 access_type,
			      bool zero_size_allowed,
			      struct bpf_call_arg_meta *meta,
			      enum bpf_mem_size_failure *failure)
{
	int err = 0;
	u32 size;

	if (failure)
		*failure = BPF_MEM_SIZE_FAIL_NONE;

	/* This is used to refine r0 return value bounds for helpers
	 * that enforce this value as an upper bound on return values.
	 * See do_refine_retval_range() for helpers that can refine
	 * the return value. C type of helper is u32 so we pull register
	 * bound from umax_value however, if negative verifier errors
	 * out. Only upper bounds can be learned because retval is an
	 * int type and negative retvals are allowed.
	 */
	meta->msize_max_value = reg_umax(size_reg);

	/*
	 * Check variable ranges byte by byte instead of using raw mode. Keep the
	 * MEM_UNINIT annotation so invalid bytes are accepted without marking them
	 * initialized when the caller cannot read uninitialized stack memory.
	 */
	if (!tnum_is_const(size_reg->var_off))
		meta->arg_raw_mem.var_size_mask |= BIT(arg_slot_from_argno(mem_argno));

	if (reg_smin(size_reg) < 0) {
		verbose(env, "%s min value is negative, either use unsigned or 'var &= const'\n",
			reg_arg_name(env, size_argno));
		err = -EACCES;
		goto size_error;
	}

	if (reg_umin(size_reg) == 0 && !zero_size_allowed) {
		verbose(env, "%s invalid zero-sized read: u64=[%lld,%lld]\n",
			reg_arg_name(env, size_argno), reg_umin(size_reg), reg_umax(size_reg));
		err = -EACCES;
		goto size_error;
	}

	if (reg_umax(size_reg) >= BPF_MAX_VAR_SIZ) {
		verbose(env, "%s unbounded memory access, use 'var &= const' or 'if (var < const)'\n",
			reg_arg_name(env, size_argno));
		err = -EACCES;
		goto size_error;
	}

	size = size_at_max_offset(env, mem_reg, size_reg, mem_argno, size_argno);
	if (access_type & BPF_READ)
		err = check_helper_mem_access(env, mem_reg, mem_argno, size,
					      BPF_READ, zero_size_allowed, meta, NULL);
	if (!err && access_type & BPF_WRITE)
		err = check_helper_mem_access(env, mem_reg, mem_argno, size,
					      BPF_WRITE, zero_size_allowed, meta, NULL);
	if (err && failure)
		*failure = BPF_MEM_SIZE_FAIL_MEMORY;

	return err;

size_error:
	if (failure)
		*failure = BPF_MEM_SIZE_FAIL_SIZE;
	return err;
}

static bool is_subprog(const struct bpf_call_arg_meta *meta)
{
	return meta->btf && !meta->func_id;
}

static int check_mem_reg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			 argno_t argno, u32 mem_size, enum bpf_access_type access_type,
			 struct bpf_call_arg_meta *meta, bool *known_memory)
{
	int size, err = 0;

	if (bpf_register_is_null(reg))
		return 0;
	if (known_memory)
		*known_memory = true;

	if (mem_size > S32_MAX) {
		verbose(env, "%s memory size %u is too large\n",
			reg_arg_name(env, argno), mem_size);
		return -EACCES;
	}

	/*
	 * Only a global subprog may read poisoned stack slots:
	 * its static stack liveness proved the callee body skips them.
	 */
	size = (is_subprog(meta) &&
		base_type(reg->type) == PTR_TO_STACK) ? -(int)mem_size : mem_size;

	if (access_type & BPF_READ)
		err = check_helper_mem_access(env, reg, argno, size, BPF_READ, true, meta,
					      known_memory);
	if (!err && (access_type & BPF_WRITE))
		err = check_helper_mem_access(env, reg, argno, size, BPF_WRITE, true, meta,
					      known_memory);

	return err;
}

static int process_const_alloc_mem_size(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
					argno_t argno, struct ret_mem_desc *ret_mem)
{
	if (ret_mem->found) {
		verifier_bug(env, "only one allocation size argument permitted");
		return -EFAULT;
	}

	if (!tnum_is_const(reg->var_off)) {
		verbose(env, "%s is not a const\n", reg_arg_name(env, argno));
		return -EINVAL;
	}

	if (reg->var_off.value > U32_MAX) {
		verbose(env, "%s allocation size exceeds u32 max\n", reg_arg_name(env, argno));
		return -EINVAL;
	}

	ret_mem->size = reg->var_off.value;
	ret_mem->found = true;

	return 0;
}

static int process_const_arg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			     argno_t argno, struct bpf_call_arg_meta *meta)
{
	if (meta->arg_constant.found) {
		verifier_bug(env, "only one constant argument permitted");
		return -EFAULT;
	}

	if (!tnum_is_const(reg->var_off)) {
		verbose(env, "%s must be a known constant\n", reg_arg_name(env, argno));
		return -EINVAL;
	}

	meta->arg_constant.found = true;
	meta->arg_constant.value = reg->var_off.value;

	return 0;
}

enum {
	PROCESS_SPIN_LOCK = (1 << 0),
	PROCESS_RES_LOCK  = (1 << 1),
	PROCESS_LOCK_IRQ  = (1 << 2),
};

/* Implementation details:
 * bpf_map_lookup returns PTR_TO_MAP_VALUE_OR_NULL.
 * bpf_obj_new returns PTR_TO_BTF_ID | MEM_ALLOC | PTR_MAYBE_NULL.
 * Two bpf_map_lookups (even with the same key) will have different reg->id.
 * Two separate bpf_obj_new will also have different reg->id.
 * For traditional PTR_TO_MAP_VALUE or PTR_TO_BTF_ID | MEM_ALLOC, the verifier
 * clears reg->id after value_or_null->value transition, since the verifier only
 * cares about the range of access to valid map value pointer and doesn't care
 * about actual address of the map element.
 * For maps with 'struct bpf_spin_lock' inside map value the verifier keeps
 * reg->id > 0 after value_or_null->value transition. By doing so
 * two bpf_map_lookups will be considered two different pointers that
 * point to different bpf_spin_locks. Likewise for pointers to allocated objects
 * returned from bpf_obj_new.
 * The verifier allows taking only one bpf_spin_lock at a time to avoid
 * dead-locks.
 * Since only one bpf_spin_lock is allowed the checks are simpler than
 * reg_is_refcounted() logic. The verifier needs to remember only
 * one spin_lock instead of array of acquired_refs.
 * env->cur_state->active_locks remembers which map value element or allocated
 * object got locked and clears it after bpf_spin_unlock.
 */
static int process_spin_lock(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno, int flags)
{
	bool is_lock = flags & PROCESS_SPIN_LOCK, is_res_lock = flags & PROCESS_RES_LOCK;
	const char *lock_str = is_res_lock ? "bpf_res_spin" : "bpf_spin";
	struct bpf_verifier_state *cur = env->cur_state;
	struct bpf_reference_state *lock;
	bool is_const = tnum_is_const(reg->var_off);
	bool is_irq = flags & PROCESS_LOCK_IRQ;
	u64 val = reg->var_off.value;
	struct bpf_map *map = NULL;
	struct btf *btf = NULL;
	struct btf_record *rec;
	u32 spin_lock_off;
	int err;

	if (!is_const) {
		verbose(env,
			"%s doesn't have constant offset. %s_lock has to be at the constant offset\n",
			reg_arg_name(env, argno), lock_str);
		return -EINVAL;
	}
	if (reg->type == PTR_TO_MAP_VALUE) {
		map = reg->map_ptr;
		if (!map->btf) {
			verbose(env,
				"map '%s' has to have BTF in order to use %s_lock\n",
				map->name, lock_str);
			return -EINVAL;
		}
	} else {
		btf = reg->btf;
	}

	rec = reg_btf_record(reg);
	if (!btf_record_has_field(rec, is_res_lock ? BPF_RES_SPIN_LOCK : BPF_SPIN_LOCK)) {
		verbose(env, "%s '%s' has no valid %s_lock\n", map ? "map" : "local",
			map ? map->name : "kptr", lock_str);
		return -EINVAL;
	}
	spin_lock_off = is_res_lock ? rec->res_spin_lock_off : rec->spin_lock_off;
	if (spin_lock_off != val) {
		verbose(env, "off %lld doesn't point to 'struct %s_lock' that is at %d\n",
			val, lock_str, spin_lock_off);
		return -EINVAL;
	}
	if (is_lock) {
		void *ptr;
		int type;

		if (map)
			ptr = map;
		else
			ptr = btf;

		if (!is_res_lock && cur->active_locks) {
			lock = find_lock_state(cur, REF_TYPE_LOCK, 0, NULL);
			if (lock) {
				verbose(env,
					"Locking two bpf_spin_locks are not allowed\n");
				bpf_diag_lock(
					env, env->insn_idx, "nested spin lock",
					"This path already holds a bpf_spin_lock. The verifier allows only one regular BPF spin lock at a time.",
					"Unlock the current bpf_spin_lock before taking another one.", lock);
				return -EINVAL;
			}
		} else if (is_res_lock && cur->active_locks) {
			lock = find_lock_state(cur, REF_TYPE_RES_LOCK | REF_TYPE_RES_LOCK_IRQ,
					       reg->id, ptr);
			if (lock) {
				verbose(env, "Acquiring the same lock again, AA deadlock detected\n");
				bpf_diag_lock(
					env, env->insn_idx, "recursive resource spin lock",
					"This path already holds the same resource spin lock. Taking it again would deadlock.",
					"Avoid reacquiring the same resource spin lock before it is unlocked.", lock);
				return -EINVAL;
			}
		}

		if (is_res_lock && is_irq)
			type = REF_TYPE_RES_LOCK_IRQ;
		else if (is_res_lock)
			type = REF_TYPE_RES_LOCK;
		else
			type = REF_TYPE_LOCK;
		err = acquire_lock_state(env, env->insn_idx, type, reg->id, ptr);
		if (err < 0) {
			verbose(env, "Failed to acquire lock state\n");
			return err;
		}
		bpf_pad_note_acquire(env, reg);
	} else {
		void *ptr;
		int type;

		if (map)
			ptr = map;
		else
			ptr = btf;

		if (!cur->active_locks) {
			verbose(env, "%s_unlock without taking a lock\n", lock_str);
			bpf_diag_res(
				env, env->insn_idx, "unlock without lock",
				"This unlock operation has no matching active lock on the current path.",
				"Take the matching lock before this unlock, or remove the unmatched unlock path.");
			return -EINVAL;
		}

		if (is_res_lock && is_irq)
			type = REF_TYPE_RES_LOCK_IRQ;
		else if (is_res_lock)
			type = REF_TYPE_RES_LOCK;
		else
			type = REF_TYPE_LOCK;

		lock = find_lock_state(cur, type, reg->id, ptr);
		if (!lock) {
			verbose(env, "%s_unlock of different lock\n", lock_str);
			lock = find_lock_state(cur, REF_TYPE_LOCK_MASK, cur->active_lock_id,
					       cur->active_lock_ptr);
			bpf_diag_lock(
				env, env->insn_idx, "unlock of a different lock",
				"This unlock does not match any active lock with the same tracked identity on the current path.",
				"Unlock the same lock object that was most recently acquired.", lock);
			return -EINVAL;
		}
		if (reg->id != cur->active_lock_id || ptr != cur->active_lock_ptr) {
			verbose(env, "%s_unlock cannot be out of order\n", lock_str);
			lock = find_lock_state(cur, REF_TYPE_LOCK_MASK, cur->active_lock_id,
					       cur->active_lock_ptr);
			bpf_diag_lock(
				env, env->insn_idx, "unlock out of order",
				"Locks must be released in last-in, first-out order, but this unlock does not match the currently active lock.",
				"Release nested locks in the reverse order they were acquired.", lock);
			return -EINVAL;
		}
		if (release_lock_state(env, type, reg->id, ptr)) {
			verbose(env, "%s_unlock of different lock\n", lock_str);
			bpf_diag_lock(
				env, env->insn_idx, "unlock of a different lock",
				"The verifier could not release a lock state matching this unlock operation.",
				"Pass the same lock object and lock kind that were used for the matching lock operation.",
				lock);
			return -EINVAL;
		}
		/*
		 * Invalidate non-owning refs before RCU demotion clears their
		 * NON_OWN_REF flag.
		 */
		invalidate_non_owning_refs(env);

		if (!in_rcu_cs(env))
			invalidate_rcu_protected_refs(env);
	}
	return 0;
}

/* Check if @regno is a pointer to a specific field in a map value */
static int check_map_field_pointer(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
				   enum btf_field_type field_type,
				   struct bpf_map_desc *map_desc)
{
	bool is_const = tnum_is_const(reg->var_off);
	struct bpf_map *map = reg->map_ptr;
	u64 val = reg->var_off.value;
	const char *struct_name = btf_field_type_name(field_type);
	int field_off = -1;

	if (!is_const) {
		verbose(env,
			"%s doesn't have constant offset. %s has to be at the constant offset\n",
			reg_arg_name(env, argno), struct_name);
		return -EINVAL;
	}
	if (!map->btf) {
		verbose(env, "map '%s' has to have BTF in order to use %s\n", map->name,
			struct_name);
		return -EINVAL;
	}
	if (!btf_record_has_field(map->record, field_type)) {
		verbose(env, "map '%s' has no valid %s\n", map->name, struct_name);
		return -EINVAL;
	}
	switch (field_type) {
	case BPF_TIMER:
		field_off = map->record->timer_off;
		break;
	case BPF_TASK_WORK:
		field_off = map->record->task_work_off;
		break;
	case BPF_RCU_HEAD:
		field_off = map->record->rcu_head_off;
		break;
	case BPF_WORKQUEUE:
		field_off = map->record->wq_off;
		break;
	default:
		verifier_bug(env, "unsupported BTF field type: %s\n", struct_name);
		return -EINVAL;
	}
	if (field_off != val) {
		verbose(env, "off %lld doesn't point to 'struct %s' that is at %d\n",
			val, struct_name, field_off);
		return -EINVAL;
	}
	if (map_desc->ptr) {
		verifier_bug(env, "Two map pointers in a %s helper", struct_name);
		return -EFAULT;
	}
	map_desc->uid = reg->map_uid;
	map_desc->ptr = map;
	return 0;
}

static int process_timer_func(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
			      struct bpf_map_desc *map)
{
	if (IS_ENABLED(CONFIG_PREEMPT_RT)) {
		verbose(env, "bpf_timer cannot be used for PREEMPT_RT.\n");
		return -EOPNOTSUPP;
	}
	return check_map_field_pointer(env, reg, argno, BPF_TIMER, map);
}

static int process_kptr_func(struct bpf_verifier_env *env, int regno,
			     struct bpf_call_arg_meta *meta)
{
	struct bpf_reg_state *reg = reg_state(env, regno);
	struct btf_field *kptr_field;
	struct bpf_map *map_ptr;
	struct btf_record *rec;
	u32 kptr_off;

	if (type_is_ptr_alloc_obj(reg->type)) {
		rec = reg_btf_record(reg);
	} else { /* PTR_TO_MAP_VALUE */
		map_ptr = reg->map_ptr;
		if (!map_ptr->btf) {
			verbose(env, "map '%s' has to have BTF in order to use bpf_kptr_xchg\n",
				map_ptr->name);
			return -EINVAL;
		}
		rec = map_ptr->record;
		meta->map.ptr = map_ptr;
	}

	if (!tnum_is_const(reg->var_off)) {
		verbose(env,
			"R%d doesn't have constant offset. kptr has to be at the constant offset\n",
			regno);
		return -EINVAL;
	}

	if (!btf_record_has_field(rec, BPF_KPTR)) {
		verbose(env, "R%d has no valid kptr\n", regno);
		return -EINVAL;
	}

	kptr_off = reg->var_off.value;
	kptr_field = btf_record_find(rec, kptr_off, BPF_KPTR);
	if (!kptr_field) {
		verbose(env, "off=%d doesn't point to kptr\n", kptr_off);
		return -EACCES;
	}
	if (kptr_field->type != BPF_KPTR_REF && kptr_field->type != BPF_KPTR_PERCPU) {
		verbose(env, "off=%d kptr isn't referenced kptr\n", kptr_off);
		return -EACCES;
	}
	meta->kptr_field = kptr_field;
	return 0;
}

static void bpf_diag_call_arg(struct bpf_verifier_env *env, u32 insn_idx, argno_t argno,
			      const char *call_name, const char *reason, const char *suggestion);
__printf(6, 7) static void bpf_diag_call_arg_fmt(struct bpf_verifier_env *env, u32 insn_idx,
						 argno_t argno, const char *call_name,
						 const char *suggestion, const char *fmt, ...);

/*
 * Validate dynptr arguments for helper, kfunc and subprog.
 *
 * @meta carries the dynptr and referenced-object state. The dynptr is populated
 * when the argument is tagged with MEM_UNINIT (i.e., the dynptr argument that
 * will be constructed) and consumed when the argument is expected to be an
 * initialized dynptr. The reference tracks the parent object (e.g., file or skb
 * in qdisc program) when constructing a dynptr.
 *
 * There are two register types representing a bpf_dynptr, one is PTR_TO_STACK
 * which points to a stack slot, and the other is CONST_PTR_TO_DYNPTR.
 *
 * In both cases we deal with the first 8 bytes, but need to mark the next 8
 * bytes as STACK_DYNPTR in case of PTR_TO_STACK. In case of
 * CONST_PTR_TO_DYNPTR, we are guaranteed to get the beginning of the object.
 *
 * Mutability of bpf_dynptr is at two levels: the dynptr and the memory the
 * dynptr points to. At the first level, the verifier will make sure a
 * CONST_PTR_TO_DYNPTR cannot be reinitialized or destroyed. The mutability of
 * a dynptr's view (i.e., start and offset) is not tracked as there is not such
 * use case. The second level is tracked using the upper bit of bpf_dynptr->size
 * and checked dynamically during runtime.
 */
static int process_dynptr_func(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			       argno_t argno, int insn_idx, enum bpf_arg_type arg_type,
			       struct bpf_call_arg_meta *meta)
{
	int spi, err = 0;

	/*  MEM_UNINIT - Points to memory that is an appropriate candidate for
	 *		 constructing a mutable bpf_dynptr object.
	 *
	 *		 Currently, this is only possible with PTR_TO_STACK
	 *		 pointing to a region of at least 16 bytes which doesn't
	 *		 contain an existing bpf_dynptr.
	 *
	 *  OBJ_RELEASE - Points to a initialized bpf_dynptr that will be
	 *		  destroyed.
	 *
	 *  None       - Points to a initialized dynptr that cannot be
	 *		 reinitialized or destroyed. However, the view of the
	 *		 dynptr and the memory it points to may be mutated.
	 */
	if (arg_type & MEM_UNINIT) {
		int i;

		if (!is_dynptr_reg_valid_uninit(env, reg)) {
			verbose(env, "Dynptr has to be an uninitialized dynptr\n");
			bpf_diag_res(
				env, insn_idx, "dynptr is already initialized",
				"This function constructs a dynptr and requires an uninitialized dynptr stack slot, but the selected slot already holds dynptr state.",
				"Use a fresh stack dynptr slot, or release/destroy the existing dynptr before reusing the slot.");
			return -EINVAL;
		}

		/* we write BPF_DW bits (8 bytes) at a time */
		for (i = 0; i < BPF_DYNPTR_SIZE; i += 8) {
			err = check_mem_access(env, insn_idx, reg, argno,
					       i, BPF_DW, BPF_WRITE, -1, false, false);
			if (err)
				return err;
		}

		err = mark_stack_slots_dynptr(env, reg, arg_type, insn_idx,
					      &meta->ref_obj, &meta->dynptr);
	} else /* OBJ_RELEASE and None case from above */ {
		/* For the reg->type == PTR_TO_STACK case, bpf_dynptr is never const */
		if (reg->type == CONST_PTR_TO_DYNPTR && (arg_type & OBJ_RELEASE)) {
			verbose(env, "CONST_PTR_TO_DYNPTR cannot be released\n");
			bpf_diag_res(
				env, insn_idx, "const dynptr release",
				"This release operation was given a const dynptr. Const dynptr values are verifier-provided views and cannot be released by the program.",
				"Release only mutable dynptrs that the program initialized or reserved.");
			return -EINVAL;
		}

		if (!is_dynptr_reg_valid_init(env, reg)) {
			verbose(env, "Expected an initialized dynptr as %s\n",
				reg_arg_name(env, argno));
			bpf_diag_res(
				env, insn_idx, "uninitialized dynptr use",
				"This operation requires an initialized dynptr, but the stack slot does not currently hold a valid dynptr on this path.",
				"Initialize the dynptr on every path before this call, and avoid overwriting or releasing it before this use.");
			return -EINVAL;
		}

		/* Fold modifiers (in this case, OBJ_RELEASE) when checking expected type */
		if (!is_dynptr_type_expected(env, reg, arg_type & ~OBJ_RELEASE)) {
			enum bpf_dynptr_type expected_type = arg_to_dynptr_type(arg_type);
			enum bpf_dynptr_type actual_type = dynptr_reg_type(env, reg);

			verbose(env, "Expected a dynptr of type %s as %s\n",
				dynptr_type_str(expected_type), reg_arg_name(env, argno));
			bpf_diag_call_arg_fmt(
				env, insn_idx, argno, meta->func_name,
				"Use a dynptr constructor that matches this operation, or call an operation that accepts the dynptr's current type.",
				"the dynptr is initialized with backing object type %s, but this operation expects dynptr type %s",
				dynptr_type_str(actual_type), dynptr_type_str(expected_type));
			return -EINVAL;
		}

		if (reg->type != CONST_PTR_TO_DYNPTR) {
			struct bpf_func_state *state = bpf_func(env, reg);

			spi = dynptr_get_spi(env, reg);
			if (spi < 0)
				return spi;

			mark_stack_slots_scratched(env, spi, BPF_DYNPTR_NR_SLOTS);

			reg = &bpf_stack_slot(state, spi)->spilled_ptr;
		}

		meta->dynptr.type = reg->dynptr.type;
		meta->dynptr.id = reg->id;
		meta->dynptr.parent_id = reg->parent_id;
	}
	return err;
}

static bool is_iter_kfunc(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & (KF_ITER_NEW | KF_ITER_NEXT | KF_ITER_DESTROY);
}

static bool is_iter_new_kfunc(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_ITER_NEW;
}

static bool is_iter_destroy_kfunc(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_ITER_DESTROY;
}

static bool iter_next_borrows_struct(struct bpf_call_arg_meta *meta)
{
	const struct btf_type *t;

	if (!(meta->kfunc_flags & KF_ITER_NEXT) ||
	    (meta->kfunc_flags & (KF_ITER_RET_INDEPENDENT | KF_ACQUIRE)))
		return false;

	t = btf_type_skip_modifiers(meta->btf, meta->func_proto->type, NULL);
	if (!t || !btf_type_is_ptr(t))
		return false;
	t = btf_type_skip_modifiers(meta->btf, t->type, NULL);
	return t && __btf_type_is_struct(t);
}

static bool is_kfunc_arg_iter(struct bpf_call_arg_meta *meta, int arg_idx,
			      const struct btf_param *arg)
{
	/* btf_check_iter_kfuncs() guarantees that first argument of any iter
	 * kfunc is iter state pointer
	 */
	if (is_iter_kfunc(meta))
		return arg_idx == 0;

	/* iter passed as an argument to a generic kfunc */
	return btf_param_match_suffix(meta->btf, arg, "__iter");
}

static int process_iter_arg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			    u32 arg, argno_t argno, int insn_idx,
			    struct bpf_call_arg_meta *meta)
{
	struct bpf_func_state *state = bpf_func(env, reg);
	const struct btf_type *t;
	int spi, err, i, nr_slots, btf_id;

	if (reg->type != PTR_TO_STACK) {
		verbose(env, "%s expected pointer to an iterator on stack\n",
			reg_arg_name(env, argno));
		bpf_diag_call_arg_fmt(
			env, insn_idx, argno, meta->func_name,
			"Pass the address of a stack iterator object for iterator new, next, and destroy calls.",
			"iterator state must live in verifier-tracked stack memory, but %s is %s",
			reg_arg_name(env, argno), bpf_diag_reg_type_plain(env, reg->type));
		return -EINVAL;
	}

	/* For iter_{new,next,destroy} functions, btf_check_iter_kfuncs()
	 * ensures struct convention, so we wouldn't need to do any BTF
	 * validation here. But given iter state can be passed as a parameter
	 * to any kfunc, if arg has "__iter" suffix, we need to be a bit more
	 * conservative here.
	 */
	btf_id = btf_check_iter_arg(meta->btf, meta->func_proto, arg);
	if (btf_id < 0) {
		verbose(env, "expected valid iter pointer as %s\n",
			reg_arg_name(env, argno));
		bpf_diag_call_arg(
			env, insn_idx, argno, meta->func_name,
			"the function expects a recognized iterator state pointer, but this argument does not match a valid iterator type",
			"Pass the exact iterator state type expected by this function.");
		return -EINVAL;
	}
	t = btf_type_by_id(meta->btf, btf_id);
	nr_slots = t->size / BPF_REG_SIZE;

	if (is_iter_new_kfunc(meta)) {
		/* bpf_iter_<type>_new() expects pointer to uninit iter state */
		if (!is_iter_reg_valid_uninit(env, reg, nr_slots)) {
			verbose(env, "expected uninitialized iter_%s as %s\n",
				iter_type_str(meta->btf, btf_id), reg_arg_name(env, argno));
			bpf_diag_res(
				env, insn_idx, "iterator is already initialized",
				"Iterator creation requires an uninitialized iterator stack object, but this stack range already contains iterator state.",
				"Use a fresh iterator stack slot, or destroy the existing iterator before reusing the slot.");
			return -EINVAL;
		}

		for (i = 0; i < nr_slots * 8; i += BPF_REG_SIZE) {
			err = check_mem_access(env, insn_idx, reg, argno,
					       i, BPF_DW, BPF_WRITE, -1, false, false);
			if (err)
				return err;
		}

		err = mark_stack_slots_iter(env, meta, reg, insn_idx, meta->btf, btf_id, nr_slots);
		if (err)
			return err;
	} else {
		/* iter_next() or iter_destroy(), as well as any kfunc
		 * accepting iter argument, expect initialized iter state
		 */
		err = is_iter_reg_valid_init(env, reg, meta->btf, btf_id, nr_slots);
		switch (err) {
		case 0:
			break;
		case -EINVAL:
			verbose(env, "expected an initialized iter_%s as %s\n",
				iter_type_str(meta->btf, btf_id), reg_arg_name(env, argno));
			bpf_diag_res(
				env, insn_idx, "uninitialized iterator use",
				"This iterator operation requires an initialized iterator state object, but the stack range does not contain a live iterator on this path.",
				"Call the matching iterator new kfunc on every path before calling next or destroy, and do not destroy the iterator before this use.");
			return err;
		case -EPROTO:
			verbose(env, "expected an RCU CS when using %s\n", meta->func_name);
			bpf_diag_ctx_required(
				env, insn_idx, meta->func_name, BPF_DIAG_CONTEXT_RCU,
				"Wrap iterator use in bpf_rcu_read_lock() and bpf_rcu_read_unlock(), keeping all exit paths balanced.");
			return err;
		default:
			return err;
		}

		spi = iter_get_spi(env, reg, nr_slots);
		if (spi < 0)
			return spi;

		mark_stack_slots_scratched(env, spi, nr_slots);

		/* remember meta->iter info for process_iter_next_call() */
		meta->iter.spi = spi;
		meta->iter.frameno = reg->frameno;
		update_ref_obj(&meta->ref_obj, &bpf_stack_slot(state, spi)->spilled_ptr);

		/* The iterator stays. What was borrowed from the previous element goes. */
		if (iter_next_borrows_struct(meta)) {
			err = invalidate_reference(env, meta->ref_obj.id);
			if (err)
				return err;
		}

		if (is_iter_destroy_kfunc(meta)) {
			err = unmark_stack_slots_iter(env, reg, nr_slots);
			if (err)
				return err;
		}
	}

	return 0;
}

static struct bpf_reg_state *get_iter_from_state(struct bpf_verifier_state *cur_st,
						 struct bpf_call_arg_meta *meta)
{
	int iter_frameno = meta->iter.frameno;
	int iter_spi = meta->iter.spi;

	return &bpf_stack_slot(cur_st->frame[iter_frameno], iter_spi)->spilled_ptr;
}

/*
 * Every trip of a loop goes through bpf_iter_*_next(). It stops the loop if the iterator is older
 * than the loop: every trip takes an element, and the number of elements is finite.
 * It does not stop
 * - the loop that makes the iterator. The iterator starts again in every trip:
 *	while (v->x) { bpf_for(i, 0, 10) ...; }
 *   The loops that the program entered before it made the iterator are among the first
 *   iter.loops loops.
 * - any loop, if no element was left already. The program knew that and did not leave.
 */
static void iter_stops_loops(struct bpf_verifier_env *env, int insn_idx,
			     const struct bpf_reg_state *iter)
{
	const struct bpf_verifier_state *st = env->cur_state;
	struct bpf_func_state *frame = st->frame[st->curframe];
	u32 below = nr_loops_below(st, st->curframe);
	struct loop_stack_entry *entry;
	bool stops;
	int i;

	/* the loops of this subprog: flow_is_bound() doesn't look into the functions it calls */
	for (i = frame->loop_stack_cnt - 1; i >= 0 && !st->speculative; i--) {
		entry = &frame->loop_stack[i];
		stops = iter->iter.state != BPF_ITER_STATE_DRAINED && below + i >= iter->iter.loops;
		if (entry->loop->kind != BPF_LOOP_JUMPS || stops)
			continue;
		bpf_flow_next_is_no_bound(env, insn_idx, entry->loop->header);
		return;
	}
}

/* process_iter_next_call() is called when verifier gets to iterator's next
 * "method" (e.g., bpf_iter_num_next() for numbers iterator) call. We'll refer
 * to it as just "iter_next()" in comments below.
 *
 * BPF verifier relies on a crucial contract for any iter_next()
 * implementation: it should *eventually* return NULL, and once that happens
 * it should keep returning NULL. That is, once iterator exhausts elements to
 * iterate, it should never reset or spuriously return new elements.
 *
 * With the assumption of such contract, process_iter_next_call() simulates
 * a fork in the verifier state to validate loop logic correctness and safety
 * without having to simulate infinite amount of iterations.
 *
 * In current state, we first assume that iter_next() returned NULL and
 * iterator state is set to DRAINED (BPF_ITER_STATE_DRAINED).
 *
 * Besides that, we also fork current state. In a forked state we keep iterator
 * state as ACTIVE (BPF_ITER_STATE_ACTIVE) and assume non-NULL return from
 * iter_next(). This state goes around the loop like in any other loop: what
 * comes back to the head of the loop is joined with what is there until
 * nothing changes, see flow.c.
 */
static int process_iter_next_call(struct bpf_verifier_env *env, int insn_idx,
				  struct bpf_call_arg_meta *meta)
{
	struct bpf_verifier_state *cur_st = env->cur_state, *queued_st;
	struct bpf_func_state *cur_fr = cur_st->frame[cur_st->curframe], *queued_fr;
	struct bpf_reg_state *cur_iter, *queued_iter;

	BTF_TYPE_EMIT(struct bpf_iter);

	cur_iter = get_iter_from_state(cur_st, meta);

	if (cur_iter->iter.state != BPF_ITER_STATE_ACTIVE &&
	    cur_iter->iter.state != BPF_ITER_STATE_DRAINED) {
		verifier_bug(env, "unexpected iterator state %d (%s)",
			     cur_iter->iter.state, iter_state_str(cur_iter->iter.state));
		return -EFAULT;
	}

	iter_stops_loops(env, insn_idx, cur_iter);

	if (cur_iter->iter.state == BPF_ITER_STATE_ACTIVE) {
		/* branch out active iter state */
		queued_st = push_stack(env, insn_idx + 1, insn_idx, false);
		if (IS_ERR(queued_st))
			return PTR_ERR(queued_st);

		queued_iter = get_iter_from_state(queued_st, meta);
		queued_iter->iter.state = BPF_ITER_STATE_ACTIVE;

		queued_fr = queued_st->frame[queued_st->curframe];
		mark_ptr_not_null_reg(&queued_fr->regs[BPF_REG_0]);
	}

	/* mark current iter state as drained and assume returned NULL */
	cur_iter->iter.state = BPF_ITER_STATE_DRAINED;
	__mark_reg_const_zero(&cur_fr->regs[BPF_REG_0]);

	return 0;
}

static bool arg_type_is_mem_size(enum bpf_arg_type type)
{
	return type == ARG_MEM_SIZE || type == ARG_MEM_SIZE_OR_ZERO;
}

static bool arg_type_is_raw_mem(enum bpf_arg_type type)
{
	/*
	 * A map value output buffer (e.g. bpf_map_pop_elem) is also a raw
	 * (uninitialized) memory argument, and like ARG_PTR_TO_MEM it may be
	 * passed as a PTR_TO_STACK that reaches check_stack_range_initialized().
	 */
	return (base_type(type) == ARG_PTR_TO_MEM ||
		base_type(type) == ARG_PTR_TO_MAP_VALUE) &&
	       type & MEM_UNINIT;
}

static bool arg_type_is_release(enum bpf_arg_type type)
{
	return type & OBJ_RELEASE;
}

static bool arg_type_is_dynptr(enum bpf_arg_type type)
{
	return base_type(type) == ARG_PTR_TO_DYNPTR;
}

/*
 * An argument that only ever takes a scalar, so a zero register passed to it
 * is a value rather than a NULL pointer.
 */
static bool arg_type_is_scalar(enum bpf_arg_type type)
{
	switch (base_type(type)) {
	case ARG_SCALAR:
	case ARG_CONST_SCALAR:
	case ARG_MEM_SIZE:
	case ARG_MEM_SIZE_OR_ZERO:
	case ARG_CONST_MEM_SIZE:
	case ARG_CONST_ALLOC_SIZE_OR_ZERO:
		return true;
	default:
		return false;
	}
}

/*
 * A helper has no BTF and a nonzero function ID. A kfunc has both, while a
 * BPF subprogram has BTF and a zero function ID.
 */
static bool is_helper(const struct bpf_call_arg_meta *meta)
{
	return !meta->btf && meta->func_id;
}

static bool is_helper_call(const struct bpf_call_arg_meta *meta, enum bpf_func_id func_id)
{
	return is_helper(meta) && meta->func_id == func_id;
}

static bool is_kfunc(const struct bpf_call_arg_meta *meta)
{
	return meta->btf && meta->func_id;
}

static bool is_kfunc_call(const struct bpf_call_arg_meta *meta, u32 btf_id)
{
	return is_kfunc(meta) && meta->func_id == btf_id;
}

static int resolve_map_arg_type(struct bpf_verifier_env *env,
				const struct bpf_call_arg_meta *meta,
				enum bpf_arg_type *arg_type)
{
	if (!meta->map.ptr) {
		/* kernel subsystem misconfigured verifier */
		verifier_bug(env, "invalid map_ptr to access map->type");
		return -EFAULT;
	}

	switch (meta->map.ptr->map_type) {
	case BPF_MAP_TYPE_SOCKMAP:
	case BPF_MAP_TYPE_SOCKHASH:
		if (*arg_type == ARG_PTR_TO_MAP_VALUE) {
			*arg_type = ARG_PTR_TO_BTF_ID_SOCK_COMMON;
		} else {
			verbose(env, "invalid arg_type for sockmap/sockhash\n");
			return -EINVAL;
		}
		break;
	case BPF_MAP_TYPE_BLOOM_FILTER:
		if (is_helper_call(meta, BPF_FUNC_map_peek_elem))
			*arg_type = ARG_PTR_TO_MAP_VALUE;
		break;
	default:
		break;
	}
	return 0;
}

static int resolve_func_arg_type(struct bpf_verifier_env *env,
				 struct bpf_reg_state *reg, u32 arg, argno_t argno,
				 struct bpf_call_arg_meta *meta,
				 enum bpf_arg_type *arg_type, u32 *arg_size);
static int process_arg_ptr_to_btf_id(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				     argno_t argno, enum bpf_arg_type arg_type,
				     const struct btf *arg_btf, u32 arg_btf_id,
				     struct bpf_call_arg_meta *meta, int insn_idx);
static bool is_kfunc_arg_nonown_allowed(const struct btf *btf,
					const struct btf_param *arg);
static bool is_kfunc_arg_scalar_with_name(const struct btf *btf,
					  const struct btf_param *arg,
					  const char *name);
static bool is_bpf_cast_to_kern_ctx_kfunc(const struct bpf_call_arg_meta *meta);
static bool is_bpf_dynptr_clone_kfunc(const struct bpf_call_arg_meta *meta);
static bool is_bpf_iter_css_task_new_kfunc(const struct bpf_call_arg_meta *meta);
static bool is_kfunc_dynptr_write(struct bpf_call_arg_meta *meta);
static bool is_bpf_obj_drop_kfunc(u32 func_id);
static bool is_bpf_percpu_obj_drop_kfunc(u32 func_id);
static bool is_bpf_rbtree_add_kfunc(u32 func_id);
static int get_bpf_res_spin_lock_kfunc_flags(const struct bpf_call_arg_meta *meta);
static int process_irq_flag(struct bpf_verifier_env *env,
			    struct bpf_reg_state *reg, argno_t argno,
			    struct bpf_call_arg_meta *meta);
static int process_kf_arg_ptr_to_list_head(struct bpf_verifier_env *env,
					   struct bpf_reg_state *reg,
					   argno_t argno,
					   struct bpf_call_arg_meta *meta);
static int process_kf_arg_ptr_to_rbtree_root(struct bpf_verifier_env *env,
					     struct bpf_reg_state *reg,
					     argno_t argno,
					     struct bpf_call_arg_meta *meta);
static int process_kf_arg_ptr_to_list_node(struct bpf_verifier_env *env,
					   struct bpf_reg_state *reg,
					   argno_t argno,
					   struct bpf_call_arg_meta *meta);
static int process_kf_arg_ptr_to_rbtree_node(struct bpf_verifier_env *env,
					     struct bpf_reg_state *reg,
					     argno_t argno,
					     struct bpf_call_arg_meta *meta);
static bool check_css_task_iter_allowlist(struct bpf_verifier_env *env);

struct bpf_reg_types {
	const enum bpf_reg_type types[10];
	u32 *btf_id;
};

static const struct bpf_reg_types sock_types = {
	.types = {
		PTR_TO_SOCK_COMMON,
		PTR_TO_SOCKET,
		PTR_TO_TCP_SOCK,
		PTR_TO_XDP_SOCK,
	},
};

#ifdef CONFIG_NET
static const struct bpf_reg_types btf_id_sock_common_types = {
	.types = {
		PTR_TO_SOCK_COMMON,
		PTR_TO_SOCKET,
		PTR_TO_TCP_SOCK,
		PTR_TO_XDP_SOCK,
		PTR_TO_BTF_ID,
		PTR_TO_BTF_ID | PTR_TRUSTED,
	},
	.btf_id = &btf_sock_ids[BTF_SOCK_TYPE_SOCK_COMMON],
};
#endif

static const struct bpf_reg_types mem_types = {
	.types = {
		PTR_TO_STACK,
		PTR_TO_PACKET,
		PTR_TO_PACKET_META,
		PTR_TO_MAP_KEY,
		PTR_TO_MAP_VALUE,
		PTR_TO_MEM,
		PTR_TO_MEM | MEM_RINGBUF,
		PTR_TO_BUF,
		PTR_TO_BTF_ID | PTR_TRUSTED,
		PTR_TO_CTX,
	},
};

static const struct bpf_reg_types map_value_or_alloc_obj_types = {
	.types = {
		PTR_TO_MAP_VALUE,
		PTR_TO_BTF_ID | MEM_ALLOC,
	}
};

static const struct bpf_reg_types fullsock_types = { .types = { PTR_TO_SOCKET } };
static const struct bpf_reg_types scalar_types = { .types = { SCALAR_VALUE } };
static const struct bpf_reg_types context_types = { .types = { PTR_TO_CTX } };
static const struct bpf_reg_types ringbuf_mem_types = { .types = { PTR_TO_MEM | MEM_RINGBUF } };
static const struct bpf_reg_types const_map_ptr_types = { .types = { CONST_PTR_TO_MAP } };
static const struct bpf_reg_types btf_ptr_types = {
	.types = {
		PTR_TO_BTF_ID,
		PTR_TO_BTF_ID | PTR_TRUSTED,
		PTR_TO_BTF_ID | MEM_RCU,
	},
};
static const struct bpf_reg_types percpu_btf_ptr_types = {
	.types = {
		PTR_TO_BTF_ID | MEM_PERCPU,
		PTR_TO_BTF_ID | MEM_PERCPU | MEM_RCU,
		PTR_TO_BTF_ID | MEM_PERCPU | PTR_TRUSTED,
	}
};
static const struct bpf_reg_types func_ptr_types = { .types = { PTR_TO_FUNC } };
static const struct bpf_reg_types stack_ptr_types = { .types = { PTR_TO_STACK } };
static const struct bpf_reg_types const_str_ptr_types = { .types = { PTR_TO_MAP_VALUE } };
static const struct bpf_reg_types map_value_types = { .types = { PTR_TO_MAP_VALUE } };
static const struct bpf_reg_types arena_types = {
	.types = {
		PTR_TO_ARENA,
		SCALAR_VALUE,
	}
};
static const struct bpf_reg_types ctx_out_types = {
	.types = { PTR_TO_MEM | MEM_RDONLY | PTR_TRUSTED },
};

static const struct bpf_reg_types alloc_obj_drop_types = {
	.types = {
		PTR_TO_BTF_ID | MEM_ALLOC,
		PTR_TO_BTF_ID | MEM_ALLOC | MEM_PERCPU,
	}
};

static const struct bpf_reg_types alloc_obj_types = {
	.types = {
		PTR_TO_BTF_ID | MEM_ALLOC,
		PTR_TO_BTF_ID | MEM_ALLOC | MEM_RCU,
		PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF,
		PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF | MEM_RCU,
	}
};

static const struct bpf_reg_types kptr_xchg_dest_types = {
	.types = {
		PTR_TO_MAP_VALUE,
		PTR_TO_BTF_ID | MEM_ALLOC,
		PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF,
		PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF | MEM_RCU,
	}
};
static const struct bpf_reg_types dynptr_types = {
	.types = {
		PTR_TO_STACK,
		CONST_PTR_TO_DYNPTR,
	}
};

static const struct bpf_reg_types *compatible_reg_types[__BPF_ARG_TYPE_MAX] = {
	[ARG_PTR_TO_MAP_KEY]		= &mem_types,
	[ARG_PTR_TO_MAP_VALUE]		= &mem_types,
	[ARG_MEM_SIZE]			= &scalar_types,
	[ARG_MEM_SIZE_OR_ZERO]		= &scalar_types,
	[ARG_CONST_ALLOC_SIZE_OR_ZERO]	= &scalar_types,
	[ARG_SCALAR]			= &scalar_types,
	[ARG_CONST_MAP_PTR]		= &const_map_ptr_types,
	[ARG_PTR_TO_CTX]		= &context_types,
	[ARG_PTR_TO_SOCK_COMMON]	= &sock_types,
#ifdef CONFIG_NET
	[ARG_PTR_TO_BTF_ID_SOCK_COMMON]	= &btf_id_sock_common_types,
#endif
	[ARG_PTR_TO_SOCKET]		= &fullsock_types,
	[ARG_PTR_TO_BTF_ID]		= &btf_ptr_types,
	[ARG_PTR_TO_SPIN_LOCK]		= &map_value_or_alloc_obj_types,
	[ARG_PTR_TO_MEM]		= &mem_types,
	[ARG_PTR_TO_RINGBUF_MEM]	= &ringbuf_mem_types,
	[ARG_PTR_TO_PERCPU_BTF_ID]	= &percpu_btf_ptr_types,
	[ARG_PTR_TO_FUNC]		= &func_ptr_types,
	[ARG_PTR_TO_STACK]		= &stack_ptr_types,
	[ARG_PTR_TO_CONST_STR]		= &const_str_ptr_types,
	[ARG_PTR_TO_TIMER]		= &map_value_types,
	[ARG_KPTR_XCHG_DEST]		= &kptr_xchg_dest_types,
	[ARG_PTR_TO_DYNPTR]		= &dynptr_types,
	[ARG_CONST_SCALAR]		= &scalar_types,
	[ARG_CONST_MEM_SIZE]		= &scalar_types,
	[ARG_PTR_TO_ALLOC_BTF_ID]	= &alloc_obj_drop_types,
	[ARG_PTR_TO_REFCOUNTED_KPTR]	= &alloc_obj_types,
	[ARG_PTR_TO_ITER]		= &stack_ptr_types,
	[ARG_PTR_TO_LIST_HEAD]		= &map_value_or_alloc_obj_types,
	[ARG_PTR_TO_LIST_NODE]		= &alloc_obj_types,
	[ARG_PTR_TO_RB_ROOT]		= &map_value_or_alloc_obj_types,
	[ARG_PTR_TO_RB_NODE]		= &alloc_obj_types,
	[ARG_PTR_TO_RES_SPIN_LOCK]	= &map_value_or_alloc_obj_types,
	[ARG_PTR_TO_WORKQUEUE]		= &map_value_types,
	[ARG_PTR_TO_TASK_WORK]		= &map_value_types,
	[ARG_PTR_TO_RCU_HEAD]		= &map_value_types,
	[ARG_PTR_TO_IRQ_FLAG]		= &stack_ptr_types,
	[ARG_PTR_TO_ARENA]		= &arena_types,
	[ARG_PTR_TO_CTX_OUT]		= &ctx_out_types,
};

static void bpf_diag_call_arg(struct bpf_verifier_env *env, u32 insn_idx, argno_t argno,
			      const char *call_name, const char *reason,
			      const char *suggestion)
{
	int arg = arg_from_argno(argno);
	int regno = reg_from_argno(argno);
	int stack_slot = -1;

	if (arg < 0 && regno >= BPF_REG_1 && regno <= BPF_REG_5)
		arg = regno;
	if (arg > MAX_BPF_FUNC_REG_ARGS)
		stack_slot = arg - MAX_BPF_FUNC_REG_ARGS - 1;

	bpf_diag_call_type(env, insn_idx, arg, regno, stack_slot,
			   call_name && *call_name ? call_name : "call",
			   reg_arg_name(env, argno), reason, suggestion);
}

static const char *bpf_diag_arg_name(struct bpf_verifier_env *env, argno_t argno)
{
	return bpf_diag_fmt(env, "%s", reg_arg_name(env, argno));
}

__printf(6, 7) static void bpf_diag_call_arg_fmt(struct bpf_verifier_env *env, u32 insn_idx,
						 argno_t argno, const char *call_name,
						 const char *suggestion, const char *fmt, ...)
{
	const char *reason;
	va_list args;

	va_start(args, fmt);
	reason = bpf_diag_vfmt(env, fmt, args);
	va_end(args);

	bpf_diag_call_arg(env, insn_idx, argno, call_name, reason, suggestion);
}

static int check_func_arg_nullability(struct bpf_verifier_env *env,
				      struct bpf_reg_state *reg, u32 arg, argno_t argno,
				      enum bpf_arg_type arg_type,
				      struct bpf_call_arg_meta *meta, int insn_idx)
{
	const char *expected_type = "pointer";

	if (arg_type_is_scalar(arg_type) || type_may_be_null(arg_type) ||
	    (!bpf_register_is_null(reg) && !type_may_be_null(reg->type)))
		return 0;

	if (meta->btf) {
		u32 arg_btf_id;

		arg_btf_id = btf_params(meta->func_proto)[arg].type;
		expected_type = bpf_diag_fmt(env, "value of type %s",
					     bpf_diag_fmt_btf_type(env, meta->btf, arg_btf_id));
	}

	verbose(env, "Possibly NULL pointer passed to trusted %s\n",
		reg_arg_name(env, argno));
	bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
			      "Add a NULL check and make the call only on the non-NULL path.",
			      "the pointer may be NULL, but this call requires a non-NULL %s",
			      expected_type);
	return -EACCES;
}

static int check_func_arg_release(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				  u32 arg, argno_t argno, enum bpf_arg_type arg_type,
				  struct bpf_call_arg_meta *meta, int insn_idx)
{
	const char *expected_type = "pointer";

	if (!arg_type_is_release(arg_type))
		return 0;

	if (arg_type_is_dynptr(arg_type) || reg_is_referenced(env, reg) ||
	    bpf_register_is_null(reg))
		return 0;

	verbose(env, "release function %s expects referenced PTR_TO_BTF_ID passed to %s\n",
		meta->func_name, reg_arg_name(env, argno));

	if (is_kfunc(meta)) {
		const struct btf_param *btf_arg;
		const struct btf_type *t;
		u32 ref_id;

		btf_arg = &btf_params(meta->func_proto)[arg];
		ref_id = btf_arg->type;
		t = btf_type_skip_modifiers(meta->btf, btf_arg->type, NULL);
		if (btf_type_is_ptr(t))
			btf_type_skip_modifiers(meta->btf, t->type, &ref_id);
		expected_type = bpf_diag_fmt(env, "value of type %s",
					     bpf_diag_fmt_btf_type(env, meta->btf, ref_id));
	}

	bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
			      bpf_diag_fmt(env, "Pass the resource-owning %s returned by the matching acquire call, or avoid the release function after ownership has already been transferred or released.",
					   expected_type),
			      "release functions require a value that owns a live resource returned by a matching acquire function");
	return -EINVAL;
}

static const char *bpf_diag_expected_reg_types(struct bpf_verifier_env *env,
					       const enum bpf_reg_type *types, int count)
{
	size_t len = 0, size = 1;
	char *buf;
	int i;

	for (i = 0; i < count; i++)
		size += strlen(reg_type_str(env, types[i])) + (i ? 2 : 0);

	buf = bpf_diag_fmt_buf(env, size);
	if (!buf)
		return "";

	for (i = 0; i < count; i++)
		len += scnprintf(buf + len, size - len, "%s%s", i ? ", " : "",
				 reg_type_str(env, types[i]));
	return buf;
}

static int check_reg_type(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
			  enum bpf_arg_type arg_type, struct bpf_call_arg_meta *meta)
{
	enum bpf_reg_type expected, type = reg->type;
	const struct bpf_reg_types *compatible;
	const char *actual, *accepted;
	int i, j;

	compatible = compatible_reg_types[base_type(arg_type)];
	if (!compatible) {
		verifier_bug(env, "unsupported arg type %d", arg_type);
		return -EFAULT;
	}
	if (is_kfunc(meta) && base_type(arg_type) == ARG_PTR_TO_BTF_ID &&
	    (base_type(type) == PTR_TO_BTF_ID || reg2btf_ids[base_type(type)]))
		goto found;

	/* ARG_PTR_TO_MEM + RDONLY is compatible with PTR_TO_MEM and PTR_TO_MEM + RDONLY,
	 * but ARG_PTR_TO_MEM is compatible only with PTR_TO_MEM and NOT with PTR_TO_MEM + RDONLY
	 *
	 * Same for MAYBE_NULL:
	 *
	 * ARG_PTR_TO_MEM + MAYBE_NULL is compatible with PTR_TO_MEM and PTR_TO_MEM + MAYBE_NULL,
	 * but ARG_PTR_TO_MEM is compatible only with PTR_TO_MEM but NOT with PTR_TO_MEM + MAYBE_NULL
	 *
	 * ARG_PTR_TO_MEM is compatible with PTR_TO_MEM that is tagged with a dynptr type.
	 *
	 * Therefore we fold these flags depending on the arg_type before comparison.
	 */
	if (arg_type & MEM_RDONLY)
		type &= ~MEM_RDONLY;
	if (arg_type & PTR_MAYBE_NULL)
		type &= ~PTR_MAYBE_NULL;
	if (base_type(arg_type) == ARG_PTR_TO_MEM)
		type &= ~DYNPTR_TYPE_FLAG_MASK;
	/* Allow allocated memory for BTF-defined ARG_PTR_TO_MEM but not helpers. */
	if (!is_helper(meta) && base_type(arg_type) == ARG_PTR_TO_MEM &&
	    type_is_ptr_alloc_obj(type))
		type = PTR_TO_MEM;

	/* Local kptr types are allowed as the source argument of bpf_kptr_xchg */
	if (is_helper_call(meta, BPF_FUNC_kptr_xchg) && type_is_alloc(type) &&
	    reg_from_argno(argno) == BPF_REG_2) {
		type &= ~MEM_ALLOC;
		type &= ~MEM_PERCPU;
	}

	for (i = 0; i < ARRAY_SIZE(compatible->types); i++) {
		expected = compatible->types[i];
		if (expected == NOT_INIT)
			break;

		if (type == expected)
			goto found;
	}

	verbose(env, "%s type=%s expected=", reg_arg_name(env, argno), reg_type_str(env, reg->type));
	for (j = 0; j + 1 < i; j++)
		verbose(env, "%s, ", reg_type_str(env, compatible->types[j]));
	verbose(env, "%s\n", reg_type_str(env, compatible->types[j]));
	bpf_note_needs_ptr(env, reg);
	actual = bpf_diag_fmt(env, "%s", reg_type_str(env, reg->type));
	accepted = bpf_diag_expected_reg_types(env, compatible->types, i);
	bpf_diag_call_arg_fmt(env, env->insn_idx, argno, meta->func_name,
			      bpf_diag_fmt(env, "Pass %s.", bpf_diag_arg_type_plain(arg_type)),
			      "it has type %s, but this argument accepts %s",
			      actual, accepted);
	return -EACCES;

found:
	return 0;
}

static struct btf_field *
reg_find_field_offset(const struct bpf_reg_state *reg, s32 off, u32 fields)
{
	struct btf_field *field;
	struct btf_record *rec;

	rec = reg_btf_record(reg);
	if (!rec)
		return NULL;

	field = btf_record_find(rec, off, fields);
	if (!field)
		return NULL;

	return field;
}

static int check_func_arg_reg_off(struct bpf_verifier_env *env,
				  const struct bpf_reg_state *reg, argno_t argno,
				  enum bpf_arg_type arg_type)
{
	u32 type = reg->type;

	/* When referenced register is passed to release function, its fixed
	 * offset must be 0.
	 *
	 * We will check arg_type_is_release reg has id when storing
	 * meta->release_regno.
	 */
	if (arg_type_is_release(arg_type)) {
		/* ARG_PTR_TO_DYNPTR with OBJ_RELEASE is a bit special, as it
		 * may not directly point to the object being released, but to
		 * dynptr pointing to such object, which might be at some offset
		 * on the stack. In that case, we simply to fallback to the
		 * default handling.
		 */
		if (arg_type_is_dynptr(arg_type) && type == PTR_TO_STACK)
			return 0;

		/* Doing check_ptr_off_reg check for the offset will catch this
		 * because fixed_off_ok is false, but checking here allows us
		 * to give the user a better error message.
		 */
		if (!tnum_is_const(reg->var_off) || reg->var_off.value != 0) {
			verbose(env, "%s must have zero offset when passed to release func or trusted arg to kfunc\n",
				reg_arg_name(env, argno));
			return -EINVAL;
		}
	}

	switch (type) {
	/* Pointer types where both fixed and variable offset is explicitly allowed: */
	case PTR_TO_STACK:
	case PTR_TO_PACKET:
	case PTR_TO_PACKET_META:
	case PTR_TO_MAP_KEY:
	case PTR_TO_MAP_VALUE:
	case PTR_TO_MEM:
	case PTR_TO_MEM | MEM_RDONLY:
	case PTR_TO_MEM | MEM_RINGBUF:
	case PTR_TO_BUF:
	case PTR_TO_BUF | MEM_RDONLY:
	case PTR_TO_ARENA:
	case SCALAR_VALUE:
		return 0;
	/* All the rest must be rejected, except PTR_TO_BTF_ID which allows
	 * fixed offset.
	 */
	case PTR_TO_BTF_ID:
	case PTR_TO_BTF_ID | MEM_ALLOC:
	case PTR_TO_BTF_ID | PTR_TRUSTED:
	case PTR_TO_BTF_ID | MEM_RCU:
	case PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF:
	case PTR_TO_BTF_ID | MEM_ALLOC | NON_OWN_REF | MEM_RCU:
		/* When referenced PTR_TO_BTF_ID is passed to release function,
		 * its fixed offset must be 0. bpf_refcount_acquire() returns the
		 * pointer it was given while incrementing the refcount at the
		 * refcount field offset, so it needs a zero offset too. In the
		 * other cases, fixed offset can be non-zero. var_off always must
		 * be 0 for PTR_TO_BTF_ID, hence we still need to do checks
		 * instead of returning.
		 */
		return __check_ptr_off_reg(env, reg, argno,
					   base_type(arg_type) != ARG_PTR_TO_REFCOUNTED_KPTR);
	case PTR_TO_CTX:
		/*
		 * Allow fixed and variable offsets for syscall context, but
		 * only when the argument is passed as memory, not ctx,
		 * otherwise we may get modified ctx in tail called programs and
		 * global subprogs (that may act as extension prog hooks).
		 */
		if (base_type(arg_type) != ARG_PTR_TO_CTX && is_var_ctx_off_allowed(env->prog))
			return 0;
		fallthrough;
	default:
		return __check_ptr_off_reg(env, reg, argno, false);
	}
}

static int check_arg_const_str(struct bpf_verifier_env *env,
			       struct bpf_reg_state *reg, argno_t argno)
{
	struct bpf_map *map = reg->map_ptr;
	int err;
	int map_off;
	u64 map_addr;
	char *str_ptr;
	u32 cnt;

	if (reg->type != PTR_TO_MAP_VALUE)
		return -EINVAL;

	if (map->map_type == BPF_MAP_TYPE_INSN_ARRAY) {
		verbose(env, "%s points to insn_array map which cannot be used as const string\n",
			reg_arg_name(env, argno));
		return -EACCES;
	}

	if (map->map_type == BPF_MAP_TYPE_PERCPU_ARRAY) {
		verbose(env, "%s points to percpu_array map which cannot be used as const string\n",
			reg_arg_name(env, argno));
		return -EACCES;
	}

	if (!bpf_map_is_rdonly(map)) {
		verbose(env, "%s does not point to a readonly map'\n", reg_arg_name(env, argno));
		return -EACCES;
	}

	/* the cpu can speculate past the test of a variable offset */
	if (!tnum_is_const(reg->var_off) && !env->bypass_spec_v1) {
		verbose(env, "%s is not a constant address'\n", reg_arg_name(env, argno));
		return -EACCES;
	}

	if (!map->ops->map_direct_value_addr) {
		verbose(env, "no direct value access support for this map type\n");
		return -EACCES;
	}

	err = check_map_access(env, reg, argno, 0, 1, false, ACCESS_HELPER);
	if (err)
		return err;

	/* the zero of the last string ends all strings that start before it */
	map_off = reg_umax(reg);
	err = map->ops->map_direct_value_addr(map, &map_addr, map_off);
	if (err) {
		verbose(env, "direct value access on string failed\n");
		return err;
	}

	str_ptr = (char *)(long)(map_addr);
	if (!strnchr(str_ptr + map_off, map->value_size - map_off, 0)) {
		verbose(env, "string is not zero-terminated\n");
		return -EINVAL;
	}
	/* the bytes of a pointer to a function are not known until the program is jitted */
	map_off += strlen(str_ptr + map_off) + 1;
	if (bpf_map_range_func_ptrs(env, map, reg_umin(reg), map_off - reg_umin(reg), &cnt)) {
		verbose(env, "string overlaps with a pointer to a function\n");
		return -EACCES;
	}
	return 0;
}

/*
 * Returns the largest value of the key in `value` if it is below `max_entries`,
 * else negative error
 */
static int get_max_map_key(struct bpf_verifier_env *env,
			   struct bpf_reg_state *key,
			   u32 key_size, u32 max_entries,
			   u64 *value)
{
	struct bpf_func_state *state = bpf_func(env, key);
	struct bpf_stack_state *ss;
	struct bpf_reg_state *reg;
	int slot, spi, off;
	int spill_size = 0;
	int zero_size = 0;
	int stack_off;
	int i;
	u8 *stype;

	if (!env->bpf_capable)
		return -EOPNOTSUPP;
	if (key->type != PTR_TO_STACK)
		return -EOPNOTSUPP;
	if (!tnum_is_const(key->var_off))
		return -EOPNOTSUPP;

	stack_off = key->var_off.value;
	slot = -stack_off - 1;
	spi = slot / BPF_REG_SIZE;
	off = slot % BPF_REG_SIZE;
	ss = bpf_stack_slot(state, spi);
	stype = ss->slot_type;

	/* First handle precisely tracked STACK_ZERO */
	for (i = off; i >= 0 && stype[i] == STACK_ZERO; i--)
		zero_size++;
	if (zero_size >= key_size) {
		*value = 0;
		return 0;
	}

	/* Check that stack contains a scalar spill of expected size */
	if (!bpf_is_spilled_scalar_reg(ss))
		return -EOPNOTSUPP;
	for (i = off; i >= 0 && stype[i] == STACK_SPILL; i--)
		spill_size++;
	if (spill_size != key_size)
		return -EOPNOTSUPP;

	/*
	 * The slot has the range of the 64-bit register that was spilled. A value
	 * below max_entries fits in the 4 bytes of the key.
	 */
	reg = &ss->spilled_ptr;
	if (reg_umax(reg) >= max_entries)
		/* The lookup can return NULL: nothing depends on the key */
		return -EOPNOTSUPP;

	*value = reg_umax(reg);
	return 0;
}

static bool can_elide_value_nullness(const struct bpf_map *map);

static int process_map_ptr_arg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
			       argno_t argno, struct bpf_call_arg_meta *meta)
{
	/* Use map_uid (which is unique id of inner map) to reject:
	 * inner_map1 = bpf_map_lookup_elem(outer_map, key1)
	 * inner_map2 = bpf_map_lookup_elem(outer_map, key2)
	 * if (inner_map1 && inner_map2) {
	 *     timer = bpf_map_lookup_elem(inner_map1);
	 *     if (timer)
	 *         // mismatch would have been allowed
	 *         bpf_timer_init(timer, inner_map2);
	 * }
	 *
	 * Comparing map_ptr is enough to distinguish normal and outer maps.
	 */
	if (meta->map.ptr &&
	    (meta->map.ptr != reg->map_ptr || meta->map.uid != reg->map_uid)) {
		argno_t obj_argno = argno_from_reg(reg_from_argno(argno) - 1);
		struct btf_record *rec = meta->map.ptr->record;
		const char *obj_name = "workqueue";

		if (rec->timer_off >= 0)
			obj_name = "timer";
		else if (rec->task_work_off >= 0)
			obj_name = "bpf_task_work";
		else if (rec->rcu_head_off >= 0)
			obj_name = "bpf_rcu_head";

		verbose(env, "%s pointer in %s map_uid=%d ",
			obj_name, reg_arg_name(env, obj_argno), meta->map.uid);
		verbose(env, "doesn't match map pointer in %s map_uid=%d\n",
			reg_arg_name(env, argno), reg->map_uid);
		return -EINVAL;
	}

	meta->map.ptr = reg->map_ptr;
	meta->map.uid = reg->map_uid;
	return 0;
}

/*
 * MEM_WRITE alone denotes an input/output buffer. MEM_UNINIT marks an output
 * whose incoming contents are not read.
 */
static enum bpf_access_type func_arg_access_type(enum bpf_arg_type arg_type)
{
	if (!(arg_type & MEM_WRITE))
		return BPF_READ;
	if (arg_type & MEM_UNINIT)
		return BPF_WRITE;
	return BPF_READ | BPF_WRITE;
}

static int check_func_arg(struct bpf_verifier_env *env, u32 arg, u32 slot, u32 prev_slot,
			  struct bpf_call_arg_meta *meta,
			  int insn_idx)
{
	const struct btf_param *btf_arg = is_kfunc(meta) ?
					  &btf_params(meta->func_proto)[arg] : NULL;
	const struct bpf_func_proto *fn = meta->fn;
	struct bpf_func_state *caller = cur_func(env);
	struct bpf_reg_state *regs = cur_regs(env);
	argno_t argno = argno_from_arg(slot + 1);
	struct bpf_reg_state *reg = get_func_arg_reg(caller, regs, slot);
	enum bpf_arg_type arg_type = fn->arg_type[arg];
	int regno = reg_from_argno(argno);
	u32 arg_size = arg_type & MEM_FIXED_SIZE ? fn->arg_size[arg] : 0;
	u32 key_size;
	int err = 0;

	if (arg_type == ARG_PTR_TO_PROG_AUX) {
		cur_aux(env)->arg_prog = regno;
		return 0;
	}

	if (arg_type == ARG_IGNORE)
		return 0;

	if (regno >= 0) {
		err = check_reg_arg(env, regno, SRC_OP);
		if (err)
			return err;
	}

	/* Preserve the legacy helper behavior for privileged pointer leaks. */
	if (arg_type == ARG_ANYTHING) {
		if (__is_pointer_value(env->allow_ptr_leaks, reg)) {
			verbose(env, "%s leaks addr into helper function\n",
				reg_arg_name(env, argno));
			return -EACCES;
		}
		return 0;
	}

	err = resolve_func_arg_type(env, reg, arg, argno, meta, &arg_type, &arg_size);
	if (err)
		return err;

	/*
	 * A slice of a packet is packet data under another name. A helper which
	 * may reallocate the packet must not go on reading from the old one.
	 */
	if (is_helper(meta) && reg_is_dynptr_slice_pkt(reg) &&
	    bpf_helper_changes_pkt_data(meta->func_id)) {
		verbose(env, "function access to the packet is not allowed\n");
		return -EACCES;
	}

	if (arg_type_is_raw_mem(arg_type))
		meta->arg_raw_mem.mask |= BIT(slot);

	if (bpf_register_is_null(reg) && type_may_be_null(arg_type))
		return 0;

	err = check_func_arg_nullability(env, reg, arg, argno, arg_type, meta, insn_idx);
	if (err)
		return err;

	err = check_reg_type(env, reg, argno, arg_type, meta);
	if (err)
		return err;

	err = check_func_arg_reg_off(env, reg, argno, arg_type);
	if (err)
		return err;

	err = check_func_arg_release(env, reg, arg, argno, arg_type, meta, insn_idx);
	if (err)
		return err;

	if (reg_is_referenced(env, reg))
		update_ref_obj(&meta->ref_obj, reg);

	switch (base_type(arg_type)) {
	case ARG_CONST_SCALAR:
		err = process_const_arg(env, reg, argno, meta);
		if (err < 0) {
			if (err == -EINVAL)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
						      "Pass a compile-time constant or a value the verifier can prove is constant at this call.",
						      "the function requires this scalar argument to be a verifier-known constant, but %s is variable on this path",
						      reg_arg_name(env, argno));
			return err;
		}
		break;
	case ARG_SCALAR:
		break;
	case ARG_CONST_MAP_PTR:
		/* bpf_map_xxx(map_ptr) call: remember that map_ptr */
		err = process_map_ptr_arg(env, reg, argno, meta);
		if (err)
			return err;
		break;
	case ARG_PTR_TO_MAP_KEY:
		/* bpf_map_xxx(..., map_ptr, ..., key) call:
		 * check that [key, key + map->key_size) are within
		 * stack limits and initialized
		 */
		if (!meta->map.ptr) {
			/* in function declaration map_ptr must come before
			 * map_key, so that it's verified and known before
			 * we have to check map_key here. Otherwise it means
			 * that kernel subsystem misconfigured verifier
			 */
			verifier_bug(env, "invalid map_ptr to access map->key");
			return -EFAULT;
		}
		key_size = meta->map.ptr->key_size;
		err = check_helper_mem_access(env, reg, argno, key_size, BPF_READ, false, meta,
					      NULL);
		if (err)
			return err;
		if (can_elide_value_nullness(meta->map.ptr)) {
			err = get_max_map_key(env, reg, key_size, meta->map.ptr->max_entries,
					      &meta->max_map_key);
			if (err < 0) {
				meta->max_map_key = U64_MAX;
				if (err == -EOPNOTSUPP)
					err = 0;
				else
					return err;
			}
		}
		break;
	case ARG_PTR_TO_MAP_VALUE:
		if (type_may_be_null(arg_type) && bpf_register_is_null(reg))
			return 0;

		/* bpf_map_xxx(..., map_ptr, ..., value) call:
		 * check [value, value + map->value_size) validity
		 */
		if (!meta->map.ptr) {
			/* kernel subsystem misconfigured verifier */
			verifier_bug(env, "invalid map_ptr to access map->value");
			return -EFAULT;
		}

		err = check_helper_mem_access(env, reg, argno, meta->map.ptr->value_size,
					      arg_type & MEM_WRITE ? BPF_WRITE : BPF_READ,
					      false, meta, NULL);
		break;
	case ARG_PTR_TO_BTF_ID:
	case ARG_PTR_TO_BTF_ID_SOCK_COMMON:
	{
		const u32 *arg_btf_id = fn->arg_btf_id[arg];
		const struct btf *arg_btf = is_kfunc(meta) ? meta->btf : btf_vmlinux;
		enum bpf_reg_type reg_type;

		if (!meta->btf) {
			const struct bpf_reg_types *compatible;

			if (base_type(reg->type) != PTR_TO_BTF_ID)
				break;

			if (is_helper_call(meta, BPF_FUNC_kptr_xchg))
				return map_kptr_match_type(env, meta->kptr_field, reg, regno) ?
				       -EACCES : 0;

			if (!arg_btf_id) {
				compatible = compatible_reg_types[base_type(arg_type)];
				if (!compatible->btf_id) {
					verifier_bug(env, "missing arg compatible BTF ID");
					return -EFAULT;
				}
				arg_btf_id = compatible->btf_id;
			}
			if (arg_btf_id == BPF_PTR_POISON) {
				verbose(env, "verifier internal error:");
				verbose(env, "%s has non-overwritten BPF_PTR_POISON type\n",
					reg_arg_name(env, argno));
				return -EACCES;
			}
		}

		reg_type = reg->type & ~(arg_type & PTR_MAYBE_NULL);
		if ((arg_type & PTR_TRUSTED) &&
		    (!is_trusted_reg_type(env, reg, reg_type) ||
		     bpf_type_has_unsafe_modifiers(reg_type))) {
			if (!(arg_type & MEM_RCU)) {
				const char *actual_type, *arg_name, *expected_type;

				expected_type = bpf_diag_fmt_btf_type(env, arg_btf, *arg_btf_id);
				verbose(env, "%s must be referenced or trusted\n",
					reg_arg_name(env, argno));
				arg_name = reg_arg_name(env, argno);
				actual_type = bpf_diag_reg_type_plain(env, reg->type);
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
						      "Pass a pointer acquired from a verifier-tracked source, or call this function only inside the required protection if it accepts RCU pointers.",
						      "the function requires a trusted or resource-owning pointer to %s, but %s is %s",
						      expected_type, arg_name, actual_type);
				return -EINVAL;
			}
			if (!is_rcu_reg(reg)) {
				const char *actual_type, *arg_name, *expected_type;

				expected_type = bpf_diag_fmt_btf_type(env, arg_btf, *arg_btf_id);
				verbose(env, "%s must be a rcu pointer\n",
					reg_arg_name(env, argno));
				arg_name = reg_arg_name(env, argno);
				actual_type = bpf_diag_reg_type_plain(env, reg->type);
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
						      "Use this function with a pointer that is valid in an RCU read lock region.",
						      "the function requires an RCU-protected pointer to %s, but %s is %s",
						      expected_type, arg_name, actual_type);
				return -EINVAL;
			}
		}

		err = process_arg_ptr_to_btf_id(env, reg, argno, arg_type, arg_btf,
						*arg_btf_id, meta, insn_idx);
		if (err < 0)
			return err;
		break;
	}
	case ARG_PTR_TO_PERCPU_BTF_ID:
		if (!reg->btf_id) {
			verbose(env, "Helper has invalid btf_id in %s\n", reg_arg_name(env, argno));
			return -EACCES;
		}
		meta->ret_btf = reg->btf;
		meta->ret_btf_id = reg->btf_id;
		break;
	case ARG_PTR_TO_SPIN_LOCK:
		if (in_rbtree_lock_required_cb(env)) {
			verbose(env, "can't spin_{lock,unlock} in rbtree cb\n");
			return -EACCES;
		}
		if (is_helper_call(meta, BPF_FUNC_spin_lock)) {
			err = process_spin_lock(env, reg, argno, PROCESS_SPIN_LOCK);
			if (err)
				return err;
		} else if (is_helper_call(meta, BPF_FUNC_spin_unlock)) {
			err = process_spin_lock(env, reg, argno, 0);
			if (err)
				return err;
		} else {
			verifier_bug(env, "spin lock arg on unexpected helper");
			return -EFAULT;
		}
		break;
	case ARG_PTR_TO_TIMER:
		err = process_timer_func(env, reg, argno, &meta->map);
		if (err)
			return err;
		break;
	case ARG_PTR_TO_CTX:
		if (is_bpf_cast_to_kern_ctx_kfunc(meta)) {
			err = get_kern_ctx_btf_id(&env->log, resolve_prog_type(env->prog));
			if (err < 0)
				return -EINVAL;
			meta->ret_btf_id = err;
		}
		break;
	case ARG_PTR_TO_ARENA:
		break;
	case ARG_PTR_TO_ALLOC_BTF_ID:
		if (reg->type == (PTR_TO_BTF_ID | MEM_ALLOC)) {
			if (!is_bpf_obj_drop_kfunc(meta->func_id)) {
				verbose(env, "%s expected for bpf_obj_drop()\n",
					reg_arg_name(env, argno));
				return -EINVAL;
			}
		} else if (reg->type == (PTR_TO_BTF_ID | MEM_ALLOC | MEM_PERCPU)) {
			if (!is_bpf_percpu_obj_drop_kfunc(meta->func_id)) {
				verbose(env, "%s expected for bpf_percpu_obj_drop()\n",
					reg_arg_name(env, argno));
				return -EINVAL;
			}
		}
		if (!reg_is_referenced(env, reg)) {
			verbose(env, "allocated object must be referenced\n");
			bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					      "Pass the owned object pointer before it is released or transferred.",
					      "the allocated object pointer in %s must still carry verifier-tracked ownership, but this pointer no longer owns a live resource",
					      reg_arg_name(env, argno));
			return -EINVAL;
		}
		if (meta->btf == btf_vmlinux) {
			meta->arg_btf = reg->btf;
			meta->arg_btf_id = reg->btf_id;
		}
		break;
	case ARG_PTR_TO_FUNC:
		meta->subprogno = reg->subprogno;
		break;
	case ARG_PTR_TO_MEM:
	{
		enum bpf_access_type access_type;
		bool known_memory;

		/* The access to this pointer is only checked when we hit the
		 * next is_mem_size argument below.
		 */
		if (!(arg_type & MEM_FIXED_SIZE))
			break;

		access_type = func_arg_access_type(arg_type);

		err = check_mem_reg(env, reg, argno, arg_size, access_type, meta, &known_memory);
		if (err < 0) {
			if (known_memory)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					"Pass memory with at least the required number of accessible bytes and suitable read or write access.",
					"the function expects %u bytes of memory, but the verifier cannot prove that %s provides a range of that size with the required read or write access",
					arg_size,
					bpf_diag_reg_type_plain(env, reg->type));
			else
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					"Pass stack, map, context, or other verifier-known memory of the expected type and size, not an integer cast to a pointer.",
					"the function expects %u bytes of memory, but it is %s and not verifier-known memory",
					arg_size,
					bpf_diag_reg_type_plain(env, reg->type));
			return err;
		}
		/*
		 * PTR_TO_PACKET gets passed as PTR_TO_MEM, preventing us from adjusting
		 * bounds tracking information.
		 */
		if (is_subprog(meta) && meta->subprog_may_change_pkt &&
		    (reg_is_pkt_pointer_any(reg) || reg_is_dynptr_slice_pkt(reg))) {
			verbose(env,
				"cannot pass packet pointer %s to %s(): function may change packet data\n",
				reg_arg_name(env, argno), meta->func_name);
			return -EINVAL;
		}
		if (arg_type & MEM_ALIGNED)
			err = check_ptr_alignment(env, reg, 0, arg_size, true);
		break;
	}
	case ARG_CONST_MEM_SIZE:
		err = process_const_arg(env, reg, argno, meta);
		if (err < 0) {
			if (err == -EINVAL)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
						      "Pass a compile-time constant or a value the verifier can prove is constant at this call.",
						      "the function requires this memory size to be a verifier-known constant, but %s is variable on this path",
						      reg_arg_name(env, argno));
			return err;
		}
		fallthrough;
	case ARG_MEM_SIZE:
	case ARG_MEM_SIZE_OR_ZERO:
	{
		struct bpf_reg_state *buff_reg = get_func_arg_reg(caller, regs, prev_slot);
		argno_t buff_argno = argno_from_arg(prev_slot + 1);
		enum bpf_mem_size_failure failure;
		const char *buff_arg, *size_arg;
		bool zero_size_allowed;
		u32 access_type;

		if (meta->btf && bpf_register_is_null(buff_reg))
			break;

		access_type = func_arg_access_type(fn->arg_type[arg - 1]);

		zero_size_allowed = meta->btf || base_type(arg_type) == ARG_MEM_SIZE_OR_ZERO;

		err = check_mem_size_reg(env, buff_reg, reg, buff_argno, argno,
					 access_type, zero_size_allowed, meta, &failure);
		if (!err)
			break;

		buff_arg = bpf_diag_arg_name(env, buff_argno);
		size_arg = bpf_diag_arg_name(env, argno);
		verbose(env, "%s and ", reg_arg_name(env, buff_argno));
		verbose(env, "%s memory, len pair leads to invalid memory access\n",
			reg_arg_name(env, argno));
		if (failure == BPF_MEM_SIZE_FAIL_MEMORY) {
			bpf_diag_call_arg_fmt(env, insn_idx, buff_argno, meta->func_name,
					      "Pass a stack, map, context, or other verifier-known memory pointer, and keep the paired length within that object.",
					      "it is the memory pointer in a memory/length pair with %s, but %s does not provide a verifier-accessible range of the requested length",
					      size_arg, buff_arg);
		} else if (failure == BPF_MEM_SIZE_FAIL_SIZE) {
			if (reg_smin(reg) < 0)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					"Constrain the memory size to a non-negative value smaller than BPF_MAX_VAR_SIZ before this call.",
					"the memory size in %s may be negative because its signed minimum is %lld",
					size_arg, reg_smin(reg));
			else if (!zero_size_allowed && reg_umin(reg) == 0)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					"Ensure the memory size is non-zero before this call.",
					"the memory size in %s may be zero, but the function requires a non-zero size",
					size_arg);
			else
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
					"Constrain the memory size to a non-negative value smaller than BPF_MAX_VAR_SIZ before this call.",
					"the memory size in %s may reach %llu bytes, but variable memory accesses must stay below %u bytes",
					size_arg, reg_umax(reg), BPF_MAX_VAR_SIZ);
		}
		break;
	}
	case ARG_PTR_TO_DYNPTR: {
		if (is_bpf_dynptr_clone_kfunc(meta) &&
		    (arg_type & MEM_UNINIT)) {
			enum bpf_dynptr_type parent_type = meta->dynptr.type;

			if (parent_type == BPF_DYNPTR_TYPE_INVALID) {
				verifier_bug(env, "no dynptr type for parent of clone");
				return -EFAULT;
			}

			arg_type |= (unsigned int)get_dynptr_type_flag(parent_type);
		}

		err = process_dynptr_func(env, reg, argno, insn_idx, arg_type, meta);
		if (err)
			return err;
		if (!arg && is_kfunc_dynptr_write(meta))
			meta->dynptr_write_type = meta->dynptr.type;
		break;
	}
	case ARG_PTR_TO_ITER:
		if (is_bpf_iter_css_task_new_kfunc(meta) &&
		    !check_css_task_iter_allowlist(env)) {
			verbose(env, "css_task_iter is only allowed in bpf_lsm, bpf_iter and sleepable progs\n");
			return -EINVAL;
		}
		err = process_iter_arg(env, reg, arg, argno, insn_idx, meta);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_LIST_HEAD:
		if (reg->type == (PTR_TO_BTF_ID | MEM_ALLOC) &&
		    !reg_is_referenced(env, reg)) {
			verbose(env, "allocated object must be referenced\n");
			return -EINVAL;
		}
		err = process_kf_arg_ptr_to_list_head(env, reg, argno, meta);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_RB_ROOT:
		if (reg->type == (PTR_TO_BTF_ID | MEM_ALLOC) &&
		    !reg_is_referenced(env, reg)) {
			verbose(env, "allocated object must be referenced\n");
			return -EINVAL;
		}
		err = process_kf_arg_ptr_to_rbtree_root(env, reg, argno, meta);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_LIST_NODE:
		if (!(is_kfunc_arg_nonown_allowed(meta->btf, btf_arg) &&
		      type_is_non_owning_ref(reg->type) && !reg_is_referenced(env, reg))) {
			if (reg->type != (PTR_TO_BTF_ID | MEM_ALLOC)) {
				verbose(env, "%s expected pointer to allocated object\n",
					reg_arg_name(env, argno));
				return -EINVAL;
			}
			if (!reg_is_referenced(env, reg)) {
				verbose(env, "allocated object must be referenced\n");
				return -EINVAL;
			}
		}
		err = process_kf_arg_ptr_to_list_node(env, reg, argno, meta);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_RB_NODE:
		if (is_bpf_rbtree_add_kfunc(meta->func_id)) {
			if (reg->type != (PTR_TO_BTF_ID | MEM_ALLOC)) {
				verbose(env, "%s expected pointer to allocated object\n",
					reg_arg_name(env, argno));
				return -EINVAL;
			}
			if (!reg_is_referenced(env, reg)) {
				verbose(env, "allocated object must be referenced\n");
				return -EINVAL;
			}
		} else {
			if (!type_is_non_owning_ref(reg->type) &&
			    !reg_is_referenced(env, reg)) {
				verbose(env, "%s can only take non-owning or refcounted bpf_rb_node pointer\n",
					meta->func_name);
				return -EINVAL;
			}
			if (in_rbtree_lock_required_cb(env)) {
				verbose(env, "%s not allowed in rbtree cb\n", meta->func_name);
				return -EINVAL;
			}
		}
		err = process_kf_arg_ptr_to_rbtree_node(env, reg, argno, meta);
		if (err < 0)
			return err;
		break;
	case ARG_CONST_ALLOC_SIZE_OR_ZERO:
		if (meta->btf && is_kfunc_arg_scalar_with_name(meta->btf, btf_arg,
							       "rdonly_buf_size"))
			meta->r0_rdonly = true;
		err = process_const_alloc_mem_size(env, reg, argno, &meta->ret_mem);
		if (err < 0) {
			if (meta->btf && err == -EINVAL)
				bpf_diag_call_arg_fmt(env, insn_idx, argno, meta->func_name,
						      "Pass a verifier-known constant size for this function's buffer argument.",
						      "the function uses this argument as a return-buffer size, but %s is invalid or variable on this path",
						      reg_arg_name(env, argno));
			return err;
		}
		break;
	case ARG_PTR_TO_REFCOUNTED_KPTR:
	{
		struct btf_record *rec;

		if (!type_is_non_owning_ref(reg->type) && reg_is_referenced(env, reg))
			meta->arg_owning_ref = true;

		rec = reg_btf_record(reg);
		if (!rec) {
			verifier_bug(env, "Couldn't find btf_record");
			return -EFAULT;
		}

		if (rec->refcount_off < 0) {
			verbose(env, "%s doesn't point to a type with bpf_refcount field\n",
				reg_arg_name(env, argno));
			return -EINVAL;
		}

		meta->arg_btf = reg->btf;
		meta->arg_btf_id = reg->btf_id;
		break;
	}
	case ARG_PTR_TO_CONST_STR:
	{
		err = check_arg_const_str(env, reg, argno);
		if (err)
			return err;
		break;
	}
	case ARG_PTR_TO_WORKQUEUE:
		err = check_map_field_pointer(env, reg, argno, BPF_WORKQUEUE, &meta->map);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_TASK_WORK:
		err = check_map_field_pointer(env, reg, argno, BPF_TASK_WORK, &meta->map);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_RCU_HEAD:
		err = check_map_field_pointer(env, reg, argno, BPF_RCU_HEAD, &meta->map);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_IRQ_FLAG:
		err = process_irq_flag(env, reg, argno, meta);
		if (err < 0)
			return err;
		break;
	case ARG_PTR_TO_CTX_OUT:
		if (reg->mem_size != arg_size) {
			verbose(env, "%s expected %u bytes of ctx-provided memory, got %u\n",
				reg_arg_name(env, argno), arg_size, reg->mem_size);
			return -EINVAL;
		}
		break;
	case ARG_PTR_TO_RES_SPIN_LOCK:
	{
		int flags;

		if (in_rbtree_lock_required_cb(env)) {
			verbose(env, "can't res_spin_{lock,unlock} in rbtree cb\n");
			return -EACCES;
		}

		flags = get_bpf_res_spin_lock_kfunc_flags(meta);
		if (!flags)
			return -EFAULT;
		err = process_spin_lock(env, reg, argno, flags);
		if (err < 0)
			return err;
		break;
	}
	case ARG_KPTR_XCHG_DEST:
		err = process_kptr_func(env, regno, meta);
		if (err)
			return err;
		break;
	}

	return err;
}

/*
 * The slots a parameter takes, from its BTF type. This has to agree with
 * btf_func_model_arg_slots(), which answers the same from the size the
 * func model recorded, or the verifier would check an argument at a slot
 * the JIT does not place it at.
 */
static u32 btf_arg_slots(const struct btf_type *t)
{
	if (btf_type_is_int(t) || btf_type_is_struct(t))
		return (t->size + BPF_REG_SIZE - 1) / BPF_REG_SIZE;
	return 1;
}

static u32 btf_proto_slots(const struct btf *btf, const struct btf_type *func_proto)
{
	const struct btf_param *args = btf_params(func_proto);
	u32 i, nargs = btf_type_vlen(func_proto), slots_used = 0;

	for (i = 0; i < nargs; i++)
		slots_used += btf_arg_slots(btf_type_skip_modifiers(btf, args[i].type, NULL));

	return slots_used;
}

/* The argument slot @slot holds an eightbyte of a by-value argument. */
static int check_arg_extra_slot(struct bpf_verifier_env *env, struct bpf_func_state *caller,
				u32 slot, struct bpf_call_arg_meta *meta)
{
	struct bpf_reg_state *reg = get_func_arg_reg(caller, cur_regs(env), slot);
	argno_t argno = argno_from_arg(slot + 1);
	int regno = reg_from_argno(argno);
	int err;

	if (regno >= 0) {
		err = check_reg_arg(env, regno, SRC_OP);
		if (err)
			return err;
	}

	return check_reg_type(env, reg, argno, ARG_SCALAR, meta);
}

static int check_func_args(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
			   int insn_idx)
{
	u32 slot = 0, prev_slot = 0, proto_slots, nslots;
	struct bpf_func_state *caller = cur_func(env);
	const struct btf_param *args = NULL;
	u32 arg, nargs = MAX_BPF_FUNC_REG_ARGS;
	int err;

	if (meta->btf) {
		args = btf_params(meta->func_proto);
		nargs = btf_type_vlen(meta->func_proto);
	}

	/*
	 * A by-value argument of more than one eightbyte takes a slot per
	 * eightbyte, so the slots a call occupies are no longer its parameter
	 * count. Only a proto whose parameters take a slot each can name the
	 * argument a stack slot belongs to.
	 */
	proto_slots = meta->btf ? btf_proto_slots(meta->btf, meta->func_proto) : nargs;

	if (proto_slots > MAX_BPF_FUNC_REG_ARGS) {
		err = check_outgoing_stack_args(env, caller, proto_slots, meta->func_name,
						meta->btf, proto_slots == nargs ? args : NULL);
		if (err)
			return meta->subprog_is_static ? -ENODATA : err;
	}
	/* the other errors only make BTF unreliable, see btf_check_subprog_call() */
	env->no_report |= meta->subprog_is_static;

	for (arg = 0; arg < nargs; arg++, prev_slot = slot, slot += nslots) {
		const struct btf_type *t;
		u32 k;

		nslots = 1;
		if (args) {
			t = btf_type_skip_modifiers(meta->btf, args[arg].type, NULL);
			nslots = btf_arg_slots(t);
		}

		if (meta->fn->arg_type[arg] == ARG_UNUSED)
			break;
		err = check_func_arg(env, arg, slot, prev_slot, meta, insn_idx);
		if (err)
			return err;

		/*
		 * check_func_arg() took the first slot. A parameter of more
		 * than one eightbyte is always a scalar, so every slot it
		 * takes beyond the first holds one too.
		 */
		for (k = 1; k < nslots; k++) {
			err = check_arg_extra_slot(env, caller, slot + k, meta);
			if (err)
				return err;
		}
	}

	return 0;
}

static int mark_raw_stack(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
			  int insn_idx)
{
	struct bpf_func_state *caller = cur_func(env);
	u32 slot;
	int i, err;

	/*
	 * Validate every argument before initializing outputs: an input argument
	 * may alias an output buffer. Use the normal stack-write checks to discard
	 * stale spills and preserve the rules for special stack objects.
	 */
	for (slot = 0; slot < MAX_BPF_FUNC_ARGS; slot++) {
		struct bpf_reg_state *reg;

		if (!meta->arg_raw_mem.size[slot])
			continue;
		reg = get_func_arg_reg(caller, cur_regs(env), slot);

		/*
		 * check_stack_range_initialized() checked the range, its offset is a constant.
		 * Not check_stack_write(): unknown bytes in its buffer leave a dynptr slice valid.
		 */
		for (i = 0; i < meta->arg_raw_mem.size[slot]; i++) {
			err = check_stack_write_fixed_off(env, bpf_func(env, reg),
							  reg->var_off.value + i, 1, -1, insn_idx);
			if (err)
				return err;
		}
	}

	return 0;
}

static bool may_update_sockmap(struct bpf_verifier_env *env, int func_id)
{
	enum bpf_attach_type eatype = env->prog->expected_attach_type;
	enum bpf_prog_type type = resolve_prog_type(env->prog);
	const char *afname = env->prog->aux->attach_func_name;

	if (func_id != BPF_FUNC_map_update_elem &&
	    func_id != BPF_FUNC_map_delete_elem)
		return false;

	/* It's not possible to get access to a locked struct sock in these
	 * contexts, so updating is safe.
	 */
	switch (type) {
	case BPF_PROG_TYPE_TRACING:
		if (eatype == BPF_TRACE_ITER &&
		    !strcmp(afname + strlen(BPF_ITER_FUNC_PREFIX), "sockmap"))
			return true;
		break;
	case BPF_PROG_TYPE_SOCK_OPS:
		/* map_update allowed only via dedicated helpers with event type checks */
		if (func_id == BPF_FUNC_map_delete_elem)
			return true;
		break;
	case BPF_PROG_TYPE_SK_REUSEPORT:
	case BPF_PROG_TYPE_SK_LOOKUP:
		return true;
	default:
		break;
	}

	verbose(env, "cannot update sockmap in this context\n");
	return false;
}

bool bpf_allow_tail_call_in_subprogs(struct bpf_verifier_env *env)
{
	return env->prog->jit_requested &&
	       bpf_jit_supports_subprog_tailcalls();
}

/*
 * Is rcu_read_lock_held() true at run time? Unlike for in_rcu_cs(), disabled
 * preemption or interrupts will not do.
 */
static bool has_rcu_read_lock(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *state = env->cur_state;

	if (state->active_rcu_locks || in_rcu_callback(env))
		return true;
	if (in_sleepable(env))
		return false;
	return !env->no_rcu_read_lock || state->frame[0]->in_async_callback_fn;
}

/* May the map be used outside of an RCU read side critical section? */
static bool map_needs_no_rcu(const struct bpf_map *map)
{
	switch (map->map_type) {
	case BPF_MAP_TYPE_HASH:
	case BPF_MAP_TYPE_RHASH:
	case BPF_MAP_TYPE_LRU_HASH:
	case BPF_MAP_TYPE_ARRAY:
	case BPF_MAP_TYPE_PERCPU_HASH:
	case BPF_MAP_TYPE_PERCPU_ARRAY:
	case BPF_MAP_TYPE_LRU_PERCPU_HASH:
	case BPF_MAP_TYPE_LPM_TRIE:
	case BPF_MAP_TYPE_ARRAY_OF_MAPS:
	case BPF_MAP_TYPE_HASH_OF_MAPS:
	case BPF_MAP_TYPE_RINGBUF:
	case BPF_MAP_TYPE_USER_RINGBUF:
	case BPF_MAP_TYPE_INODE_STORAGE:
	case BPF_MAP_TYPE_SK_STORAGE:
	case BPF_MAP_TYPE_TASK_STORAGE:
	case BPF_MAP_TYPE_CGRP_STORAGE:
	case BPF_MAP_TYPE_QUEUE:
	case BPF_MAP_TYPE_STACK:
	case BPF_MAP_TYPE_ARENA:
	case BPF_MAP_TYPE_INSN_ARRAY:
	case BPF_MAP_TYPE_PROG_ARRAY:
	case BPF_MAP_TYPE_BLOOM_FILTER:
		return true;
	default:
		return false;
	}
}

static int check_map_func_compatibility(struct bpf_verifier_env *env,
					struct bpf_map *map, int func_id)
{
	if (!map)
		return 0;

	if (env->main_cnt > 1 && env->prog->sleepable && !map_needs_no_rcu(map)) {
		verbose(env, "sleepable entry cannot use map '%s'\n", map->name);
		return -EINVAL;
	}

	/*
	 * check_map_prog_compatibility() asks the program.  That misses the
	 * sleepable callback of another program, and an inner map.  They may
	 * use any map under the RCU read lock.  Disabled preemption or
	 * interrupts will not do: the maps ask for rcu_read_lock_held().
	 */
	if (!has_rcu_read_lock(env) && !map_needs_no_rcu(map)) {
		verbose(env, "map '%s' needs bpf_rcu_read_lock() in sleepable context\n",
			map->name);
		return -EINVAL;
	}

	/* We need a two way check, first is from map perspective ... */
	switch (map->map_type) {
	case BPF_MAP_TYPE_PROG_ARRAY:
		if (func_id != BPF_FUNC_tail_call)
			goto error;
		break;
	case BPF_MAP_TYPE_PERF_EVENT_ARRAY:
		if (func_id != BPF_FUNC_perf_event_read &&
		    func_id != BPF_FUNC_perf_event_output &&
		    func_id != BPF_FUNC_skb_output &&
		    func_id != BPF_FUNC_perf_event_read_value &&
		    func_id != BPF_FUNC_xdp_output)
			goto error;
		break;
	case BPF_MAP_TYPE_RINGBUF:
		if (func_id != BPF_FUNC_ringbuf_output &&
		    func_id != BPF_FUNC_ringbuf_reserve &&
		    func_id != BPF_FUNC_ringbuf_query &&
		    func_id != BPF_FUNC_ringbuf_reserve_dynptr &&
		    func_id != BPF_FUNC_ringbuf_submit_dynptr &&
		    func_id != BPF_FUNC_ringbuf_discard_dynptr)
			goto error;
		break;
	case BPF_MAP_TYPE_USER_RINGBUF:
		if (func_id != BPF_FUNC_user_ringbuf_drain)
			goto error;
		break;
	case BPF_MAP_TYPE_STACK_TRACE:
		if (func_id != BPF_FUNC_get_stackid)
			goto error;
		break;
	case BPF_MAP_TYPE_CGROUP_ARRAY:
		if (func_id != BPF_FUNC_skb_under_cgroup &&
		    func_id != BPF_FUNC_current_task_under_cgroup)
			goto error;
		break;
	case BPF_MAP_TYPE_CGROUP_STORAGE:
	case BPF_MAP_TYPE_PERCPU_CGROUP_STORAGE:
		if (func_id != BPF_FUNC_get_local_storage)
			goto error;
		break;
	case BPF_MAP_TYPE_DEVMAP:
	case BPF_MAP_TYPE_DEVMAP_HASH:
		if (func_id != BPF_FUNC_redirect_map &&
		    func_id != BPF_FUNC_map_lookup_elem)
			goto error;
		break;
	/* Restrict bpf side of cpumap and xskmap, open when use-cases
	 * appear.
	 */
	case BPF_MAP_TYPE_CPUMAP:
		if (func_id != BPF_FUNC_redirect_map)
			goto error;
		break;
	case BPF_MAP_TYPE_XSKMAP:
		if (func_id != BPF_FUNC_redirect_map &&
		    func_id != BPF_FUNC_map_lookup_elem)
			goto error;
		break;
	case BPF_MAP_TYPE_ARRAY_OF_MAPS:
	case BPF_MAP_TYPE_HASH_OF_MAPS:
		if (func_id != BPF_FUNC_map_lookup_elem)
			goto error;
		break;
	case BPF_MAP_TYPE_SOCKMAP:
		if (func_id != BPF_FUNC_sk_redirect_map &&
		    func_id != BPF_FUNC_sock_map_update &&
		    func_id != BPF_FUNC_msg_redirect_map &&
		    func_id != BPF_FUNC_sk_select_reuseport &&
		    func_id != BPF_FUNC_map_lookup_elem &&
		    !may_update_sockmap(env, func_id))
			goto error;
		break;
	case BPF_MAP_TYPE_SOCKHASH:
		if (func_id != BPF_FUNC_sk_redirect_hash &&
		    func_id != BPF_FUNC_sock_hash_update &&
		    func_id != BPF_FUNC_msg_redirect_hash &&
		    func_id != BPF_FUNC_sk_select_reuseport &&
		    func_id != BPF_FUNC_map_lookup_elem &&
		    !may_update_sockmap(env, func_id))
			goto error;
		break;
	case BPF_MAP_TYPE_REUSEPORT_SOCKARRAY:
		if (func_id != BPF_FUNC_sk_select_reuseport)
			goto error;
		break;
	case BPF_MAP_TYPE_QUEUE:
	case BPF_MAP_TYPE_STACK:
		if (func_id != BPF_FUNC_map_peek_elem &&
		    func_id != BPF_FUNC_map_pop_elem &&
		    func_id != BPF_FUNC_map_push_elem)
			goto error;
		break;
	case BPF_MAP_TYPE_SK_STORAGE:
		if (func_id != BPF_FUNC_sk_storage_get &&
		    func_id != BPF_FUNC_sk_storage_delete &&
		    func_id != BPF_FUNC_kptr_xchg)
			goto error;
		break;
	case BPF_MAP_TYPE_INODE_STORAGE:
		if (func_id != BPF_FUNC_inode_storage_get &&
		    func_id != BPF_FUNC_inode_storage_delete &&
		    func_id != BPF_FUNC_kptr_xchg)
			goto error;
		break;
	case BPF_MAP_TYPE_TASK_STORAGE:
		if (func_id != BPF_FUNC_task_storage_get &&
		    func_id != BPF_FUNC_task_storage_delete &&
		    func_id != BPF_FUNC_kptr_xchg)
			goto error;
		break;
	case BPF_MAP_TYPE_CGRP_STORAGE:
		if (func_id != BPF_FUNC_cgrp_storage_get &&
		    func_id != BPF_FUNC_cgrp_storage_delete &&
		    func_id != BPF_FUNC_kptr_xchg)
			goto error;
		break;
	case BPF_MAP_TYPE_BLOOM_FILTER:
		if (func_id != BPF_FUNC_map_peek_elem &&
		    func_id != BPF_FUNC_map_push_elem)
			goto error;
		break;
	case BPF_MAP_TYPE_INSN_ARRAY:
		goto error;
	default:
		break;
	}

	/* ... and second from the function itself. */
	switch (func_id) {
	case BPF_FUNC_tail_call:
		if (map->map_type != BPF_MAP_TYPE_PROG_ARRAY)
			goto error;
		if (env->subprog_cnt > 1 && !bpf_allow_tail_call_in_subprogs(env)) {
			verbose(env, "mixing of tail_calls and bpf-to-bpf calls is not supported\n");
			return -EINVAL;
		}
		break;
	case BPF_FUNC_perf_event_read:
	case BPF_FUNC_perf_event_output:
	case BPF_FUNC_perf_event_read_value:
	case BPF_FUNC_skb_output:
	case BPF_FUNC_xdp_output:
		if (map->map_type != BPF_MAP_TYPE_PERF_EVENT_ARRAY)
			goto error;
		break;
	case BPF_FUNC_ringbuf_output:
	case BPF_FUNC_ringbuf_reserve:
	case BPF_FUNC_ringbuf_query:
	case BPF_FUNC_ringbuf_reserve_dynptr:
	case BPF_FUNC_ringbuf_submit_dynptr:
	case BPF_FUNC_ringbuf_discard_dynptr:
		if (map->map_type != BPF_MAP_TYPE_RINGBUF)
			goto error;
		break;
	case BPF_FUNC_user_ringbuf_drain:
		if (map->map_type != BPF_MAP_TYPE_USER_RINGBUF)
			goto error;
		break;
	case BPF_FUNC_get_stackid:
		if (map->map_type != BPF_MAP_TYPE_STACK_TRACE)
			goto error;
		break;
	case BPF_FUNC_current_task_under_cgroup:
	case BPF_FUNC_skb_under_cgroup:
		if (map->map_type != BPF_MAP_TYPE_CGROUP_ARRAY)
			goto error;
		break;
	case BPF_FUNC_redirect_map:
		if (map->map_type != BPF_MAP_TYPE_DEVMAP &&
		    map->map_type != BPF_MAP_TYPE_DEVMAP_HASH &&
		    map->map_type != BPF_MAP_TYPE_CPUMAP &&
		    map->map_type != BPF_MAP_TYPE_XSKMAP)
			goto error;
		break;
	case BPF_FUNC_sk_redirect_map:
	case BPF_FUNC_msg_redirect_map:
	case BPF_FUNC_sock_map_update:
		if (map->map_type != BPF_MAP_TYPE_SOCKMAP)
			goto error;
		break;
	case BPF_FUNC_sk_redirect_hash:
	case BPF_FUNC_msg_redirect_hash:
	case BPF_FUNC_sock_hash_update:
		if (map->map_type != BPF_MAP_TYPE_SOCKHASH)
			goto error;
		break;
	case BPF_FUNC_get_local_storage:
		if (map->map_type != BPF_MAP_TYPE_CGROUP_STORAGE &&
		    map->map_type != BPF_MAP_TYPE_PERCPU_CGROUP_STORAGE)
			goto error;
		break;
	case BPF_FUNC_sk_select_reuseport:
		if (map->map_type != BPF_MAP_TYPE_REUSEPORT_SOCKARRAY &&
		    map->map_type != BPF_MAP_TYPE_SOCKMAP &&
		    map->map_type != BPF_MAP_TYPE_SOCKHASH)
			goto error;
		break;
	case BPF_FUNC_map_pop_elem:
		if (map->map_type != BPF_MAP_TYPE_QUEUE &&
		    map->map_type != BPF_MAP_TYPE_STACK)
			goto error;
		break;
	case BPF_FUNC_map_peek_elem:
	case BPF_FUNC_map_push_elem:
		if (map->map_type != BPF_MAP_TYPE_QUEUE &&
		    map->map_type != BPF_MAP_TYPE_STACK &&
		    map->map_type != BPF_MAP_TYPE_BLOOM_FILTER)
			goto error;
		break;
	case BPF_FUNC_map_lookup_percpu_elem:
		if (map->map_type != BPF_MAP_TYPE_PERCPU_ARRAY &&
		    map->map_type != BPF_MAP_TYPE_PERCPU_HASH &&
		    map->map_type != BPF_MAP_TYPE_LRU_PERCPU_HASH)
			goto error;
		break;
	case BPF_FUNC_sk_storage_get:
	case BPF_FUNC_sk_storage_delete:
		if (map->map_type != BPF_MAP_TYPE_SK_STORAGE)
			goto error;
		break;
	case BPF_FUNC_inode_storage_get:
	case BPF_FUNC_inode_storage_delete:
		if (map->map_type != BPF_MAP_TYPE_INODE_STORAGE)
			goto error;
		break;
	case BPF_FUNC_task_storage_get:
	case BPF_FUNC_task_storage_delete:
		if (map->map_type != BPF_MAP_TYPE_TASK_STORAGE)
			goto error;
		break;
	case BPF_FUNC_cgrp_storage_get:
	case BPF_FUNC_cgrp_storage_delete:
		if (map->map_type != BPF_MAP_TYPE_CGRP_STORAGE)
			goto error;
		break;
	default:
		break;
	}

	return 0;
error:
	verbose(env, "cannot pass map_type %d into func %s#%d\n",
		map->map_type, func_id_name(func_id), func_id);
	return -EINVAL;
}

static bool check_args_pair_invalid(const struct bpf_func_proto *fn, int arg)
{
	bool is_fixed = fn->arg_type[arg] & MEM_FIXED_SIZE;
	bool has_size = fn->arg_size[arg] != 0;
	bool is_next_size = false;

	if (arg + 1 < ARRAY_SIZE(fn->arg_type))
		is_next_size = arg_type_is_mem_size(fn->arg_type[arg + 1]);

	if (base_type(fn->arg_type[arg]) != ARG_PTR_TO_MEM)
		return is_next_size;

	return has_size == is_next_size || is_next_size == is_fixed;
}

static bool check_arg_pair_ok(const struct bpf_func_proto *fn)
{
	/* bpf_xxx(..., buf, len) call will access 'len'
	 * bytes from memory 'buf'. Both arg types need
	 * to be paired, so make sure there's no buggy
	 * helper function specification.
	 */
	if (arg_type_is_mem_size(fn->arg1_type) ||
	    check_args_pair_invalid(fn, 0) ||
	    check_args_pair_invalid(fn, 1) ||
	    check_args_pair_invalid(fn, 2) ||
	    check_args_pair_invalid(fn, 3) ||
	    check_args_pair_invalid(fn, 4))
		return false;

	return true;
}

static bool check_btf_id_ok(const struct bpf_func_proto *fn)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(fn->arg_type); i++) {
		if (fn->arg_type[i] == ARG_UNUSED)
			break;
		if (base_type(fn->arg_type[i]) == ARG_PTR_TO_BTF_ID)
			return !!fn->arg_btf_id[i];
		if (base_type(fn->arg_type[i]) == ARG_PTR_TO_SPIN_LOCK)
			return fn->arg_btf_id[i] == BPF_PTR_POISON;
		if (base_type(fn->arg_type[i]) != ARG_PTR_TO_BTF_ID && fn->arg_btf_id[i] &&
		    /* arg_btf_id and arg_size are in a union. */
		    (base_type(fn->arg_type[i]) != ARG_PTR_TO_MEM ||
		     !(fn->arg_type[i] & MEM_FIXED_SIZE)))
			return false;
	}

	return true;
}

static bool check_mem_arg_rw_flag_ok(const struct bpf_func_proto *fn)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(fn->arg_type); i++) {
		enum bpf_arg_type arg_type = fn->arg_type[i];

		if (arg_type == ARG_UNUSED)
			break;
		if (base_type(arg_type) != ARG_PTR_TO_MEM)
			continue;
		if (!(arg_type & (MEM_WRITE | MEM_RDONLY)))
			return false;
	}

	return true;
}

static bool check_proto_release_reg(const struct bpf_func_proto *fn, struct bpf_call_arg_meta *meta)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(fn->arg_type); i++) {
		enum bpf_arg_type arg_type = fn->arg_type[i];

		if (arg_type == ARG_UNUSED)
			break;
		if (arg_type_is_release(arg_type)) {
			if (meta->release_regno)
				return false;
			meta->release_regno = i + 1;
		}
	}

	return true;
}

static bool check_arg_prog_aux(struct bpf_verifier_env *env,
			       const struct bpf_func_proto *proto)
{
	bool seen = false;
	argno_t argno;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(proto->arg_type); i++) {
		if (proto->arg_type[i] == ARG_UNUSED)
			break;
		if (proto->arg_type[i] != ARG_PTR_TO_PROG_AUX)
			continue;

		if (seen) {
			verifier_bug(env, "Only 1 prog->aux argument supported");
			return false;
		}

		argno = argno_from_arg(i + 1);
		if (reg_from_argno(argno) < 0) {
			verbose(env, "%s prog->aux cannot be a stack argument\n",
				reg_arg_name(env, argno));
			return false;
		}

		seen = true;
	}

	return true;
}

static int check_func_proto(struct bpf_verifier_env *env, const struct bpf_func_proto *fn,
			    struct bpf_call_arg_meta *meta)
{
	return check_arg_prog_aux(env, fn) &&
	       check_arg_pair_ok(fn) &&
	       check_mem_arg_rw_flag_ok(fn) &&
	       check_proto_release_reg(fn, meta) &&
	       check_btf_id_ok(fn) ? 0 : -EINVAL;
}

/* Packet data might have moved, any old PTR_TO_PACKET[_META,_END]
 * are now invalid, so turn them into unknown SCALAR_VALUE.
 *
 * This also applies to dynptr slices belonging to skb and xdp dynptrs,
 * since these slices point to packet data.
 */
static void clear_all_pkt_pointers(struct bpf_verifier_env *env)
{
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;

	bpf_for_each_reg_in_vstate(env->cur_state, state, reg, ({
		if (reg_is_pkt_pointer_any(reg) || reg_is_dynptr_slice_pkt(reg)) {
			bpf_diag_record_scrub(env, reg, BPF_DIAG_MOD_PKT_DATA_CHANGE);
			mark_reg_invalid(env, reg);
		}
	}));
	if (env->cur_state->instance_id)
		env->cur_state->changed_pkt_data = true;
}

static bool holds_pkt_pointers(struct bpf_verifier_env *env)
{
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	bool ret = false;

	bpf_for_each_reg_in_vstate(env->cur_state, state, reg, ({
		if (reg_is_pkt_pointer_any(reg) || reg_is_dynptr_slice_pkt(reg))
			ret = true;
	}));

	return ret;
}

enum {
	AT_PKT_END = -1,
	BEYOND_PKT_END = -2,
};

static void mark_pkt_end(struct bpf_verifier_state *vstate, int regn, bool range_open)
{
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *reg = &state->regs[regn];

	if (reg->type != PTR_TO_PACKET)
		/* PTR_TO_PACKET_META is not supported yet */
		return;

	/* The 'reg' is pkt > pkt_end or pkt >= pkt_end.
	 * How far beyond pkt_end it goes is unknown.
	 * if (!range_open) it's the case of pkt >= pkt_end
	 * if (range_open) it's the case of pkt > pkt_end
	 * hence this pointer is at least 1 byte bigger than pkt_end
	 */
	if (range_open)
		reg->range = BEYOND_PKT_END;
	else
		reg->range = AT_PKT_END;
}

static int __release_reference_nomark(struct bpf_verifier_state *state, int id)
{
	int i;

	for (i = 0; i < state->acquired_refs; i++) {
		if (state->refs[i].type != REF_TYPE_PTR)
			continue;
		if (state->refs[i].id == id) {
			release_reference_state(state, i);
			return 0;
		}
	}
	return -EINVAL;
}

/* The current insn releases the reference @id. Record that for the hidden slots, then drop it. */
static int release_reference_nomark(struct bpf_verifier_env *env, int id)
{
	struct bpf_verifier_state *state = env->cur_state;
	int i;

	for (i = 0; i < state->acquired_refs; i++)
		if (state->refs[i].type == REF_TYPE_PTR && state->refs[i].id == id)
			bpf_pad_note_release(env, i);
	return __release_reference_nomark(state, id);
}

static int idstack_push(struct bpf_idmap *idmap, u32 id)
{
	int i;

	if (!id)
		return 0;

	for (i = 0; i < idmap->cnt; i++)
		if (idmap->map[i].old == id)
			return 0;

	if (WARN_ON_ONCE(idmap->cnt >= BPF_ID_MAP_SIZE))
		return -EFAULT;

	idmap->map[idmap->cnt++].old = id;
	return 0;
}

static int idstack_pop(struct bpf_idmap *idmap)
{
	if (!idmap->cnt)
		return 0;

	return idmap->map[--idmap->cnt].old;
}

/* Invalidate id and objects derived from it iteratively in a DFS manner */
static int invalidate_reference(struct bpf_verifier_env *env, int id)
{
	u32 mask = (1 << STACK_SPILL) | (1 << STACK_DYNPTR);
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_idmap *idstack = &env->idmap_scratch;
	struct bpf_stack_state *stack;
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	int i, err;

	idstack->cnt = 0;
	err = idstack_push(idstack, id);
	if (err)
		return err;

	while ((id = idstack_pop(idstack))) {
		/*
		 * Child references are inaccessible after parent is released,
		 * any child references that exist at this point are a leak.
		 */
		for (i = 0; i < vstate->acquired_refs; i++) {
			if (vstate->refs[i].type != REF_TYPE_PTR)
				continue;
			if (vstate->refs[i].parent_id != id)
				continue;
			verbose(env, "Leaking reference id=%d alloc_insn=%d. Release it first.\n",
				vstate->refs[i].id, vstate->refs[i].insn_idx);
			return -EINVAL;
		}

		bpf_for_each_reg_in_vstate_mask(vstate, state, reg, stack, mask, ({
			if (reg->id != id && reg->parent_id != id)
				continue;

			/* Free objects derived from the current object */
			if (reg->parent_id == id) {
				err = idstack_push(idstack, reg->id);
				if (err)
					return err;
			}

			/*
			 * A dynptr occupies two stack slots that invalidate_dynptr()
			 * clears together. Record both scrubs before invalidating it.
			 */
			if (stack && stack->slot_type[BPF_REG_SIZE - 1] == STACK_DYNPTR) {
				struct bpf_stack_state *dyn_stack = stack;

				if (reg->dynptr.first_slot)
					dyn_stack--;
				bpf_diag_record_scrub(env, &dyn_stack[0].spilled_ptr,
						      BPF_DIAG_MOD_REF_RELEASE);
				bpf_diag_record_scrub(env, &dyn_stack[1].spilled_ptr,
						      BPF_DIAG_MOD_REF_RELEASE);
				invalidate_dynptr(env, dyn_stack);
				continue;
			}
			bpf_diag_record_scrub(env, reg, BPF_DIAG_MOD_REF_RELEASE);
			if (!stack || stack->slot_type[BPF_REG_SIZE - 1] == STACK_SPILL)
				mark_reg_invalid(env, reg);
		}));
	}

	return 0;
}

static int release_reference(struct bpf_verifier_env *env, int id)
{
	if (find_reference_state(env->cur_state, id))
		WARN_ON_ONCE(release_reference_nomark(env, id));

	return invalidate_reference(env, id);
}

static void invalidate_non_owning_refs(struct bpf_verifier_env *env)
{
	struct bpf_func_state *unused;
	struct bpf_reg_state *reg;

	bpf_for_each_reg_in_vstate(env->cur_state, unused, reg, ({
		if (type_is_non_owning_ref(reg->type)) {
			bpf_diag_record_scrub(env, reg, BPF_DIAG_MOD_NON_OWN_REF);
			mark_reg_invalid(env, reg);
		}
	}));
	/* Verified separately, the lock that is still held may be a caller's: tell the caller. */
	if (env->cur_state->instance_id && env->cur_state->active_locks)
		env->cur_state->invalidated_non_owning = true;
}

static void invalidate_rcu_protected_refs(struct bpf_verifier_env *env)
{
	struct bpf_stack_state *stack;
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	u32 clear_mask = (1 << STACK_SPILL) | (1 << STACK_ITER);

	bpf_for_each_reg_in_vstate_mask(env->cur_state, state, reg, stack, clear_mask, ({
		if (reg->type & MEM_RCU) {
			bpf_diag_mod_begin(env, reg, NULL, BPF_DIAG_MOD_WRITE);
			reg->type &= ~(MEM_RCU | PTR_MAYBE_NULL | NON_OWN_REF);
			reg->type |= PTR_UNTRUSTED;
			bpf_diag_mod_end(env);
		}
	}));
}

static int ref_convert_alloc_rcu_protected(struct bpf_verifier_env *env, u32 id)
{
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	int err;

	err = release_reference_nomark(env, id);
	if (err)
		return err;

	bpf_for_each_reg_in_vstate(env->cur_state, state, reg, ({
		if (reg->id != id)
			continue;
		if ((reg->type & MEM_ALLOC) && (reg->type & MEM_PERCPU)) {
			bpf_diag_mod_begin(env, reg, NULL, BPF_DIAG_MOD_WRITE);
			if (!type_may_be_null(reg->type))
				reg->id = 0;
			reg->type &= ~MEM_ALLOC;
			reg->type |= MEM_RCU;
			bpf_diag_mod_end(env);
		}
	}));

	return err;
}

static void clear_caller_saved_regs(struct bpf_verifier_env *env,
				    struct bpf_reg_state *regs)
{
	int i;

	bpf_diag_record_caller_saved(env, regs);

	/* after the call registers r0 - r5 were scratched */
	for (i = 0; i < CALLER_SAVED_REGS; i++) {
		bpf_mark_reg_not_init(env, &regs[caller_saved[i]]);
		__check_reg_arg(env, regs, caller_saved[i], DST_OP_NO_MARK);
	}
}

static void invalidate_outgoing_stack_args(struct bpf_verifier_env *env,
					   struct bpf_func_state *state)
{
	int i, nslots = state->out_stack_arg_cnt;

	for (i = 0; i < nslots; i++) {
		bpf_diag_record_scrub(env, &state->stack_arg_regs[i], BPF_DIAG_MOD_CALLER_SAVED);
		bpf_mark_reg_not_init(env, &state->stack_arg_regs[i]);
	}
}

typedef int (*set_callee_state_fn)(struct bpf_verifier_env *env,
				   struct bpf_func_state *caller,
				   struct bpf_func_state *callee,
				   int insn_idx);

static int set_callee_state(struct bpf_verifier_env *env,
			    struct bpf_func_state *caller,
			    struct bpf_func_state *callee, int insn_idx);

static int setup_func_entry(struct bpf_verifier_env *env, int subprog, int callsite,
			    set_callee_state_fn set_callee_state_cb,
			    struct bpf_verifier_state *state)
{
	struct bpf_func_state *caller, *callee;
	int err;

	if (state->curframe + 1 >= MAX_CALL_FRAMES) {
		verbose(env, "the call stack of %d frames is too deep\n",
			state->curframe + 2);
		/* drop the path: a pass possibly does not have these calls in frames */
		env->cur_state->infeasible |= env->path_sensitive;
		return -E2BIG;
	}
	/* in the frames of the callers it has no end */
	if (state->speculative && env->subprog_info[subprog].recursive)
		return -EACCES;

	if (state->frame[state->curframe + 1]) {
		verifier_bug(env, "Frame %d already allocated", state->curframe + 1);
		return -EFAULT;
	}

	caller = state->frame[state->curframe];
	callee = kzalloc_obj(*callee, BPF_VERIFIER_GFP);
	if (!callee)
		return -ENOMEM;
	state->frame[state->curframe + 1] = callee;

	/* callee cannot access r0, r6 - r9 for reading and has to write
	 * into its own stack before reading from it.
	 * callee can read/write into caller's stack
	 */
	init_func_state(env, callee,
			/* remember the callsite, it will be used by bpf_exit */
			callsite,
			state->curframe + 1 /* frameno within this callchain */,
			subprog /* subprog number within this prog */);
	callee->entry_refs = state->acquired_refs;
	callee->entry_rcu_locks = state->active_rcu_locks;
	callee->entry_preempt_locks = state->active_preempt_locks;
	callee->call_rcu_locks = state->active_rcu_locks;
	callee->call_preempt_locks = state->active_preempt_locks;
	bpf_pad_note_args(callee, caller);
	err = set_callee_state_cb(env, caller, callee, callsite);
	if (err)
		goto err_out;

	/* only increment it after check_reg_arg() finished */
	state->curframe++;

	return 0;

err_out:
	free_func_state(callee);
	state->frame[state->curframe + 1] = NULL;
	return err;
}

static void gen_subprog_arg_proto(const struct bpf_subprog_info *sub, const struct btf *btf,
				  const struct btf_type *func_proto, struct bpf_func_proto *proto)
{
	const struct btf_param *args = btf_params(func_proto);
	u32 arg, slot = 0;

	memset(proto, 0, sizeof(*proto));
	for (arg = 0; arg < btf_type_vlen(func_proto); arg++) {
		enum bpf_arg_type arg_type = sub->args[slot].arg_type;
		const struct btf_type *t;

		if (arg_type & PTR_UNTRUSTED) {
			/*
			 * An __arg_untrusted argument accepts any caller value. The
			 * callee treats it as read-only and uses probe-read instructions
			 * to protect against invalid memory access.
			 */
			arg_type = ARG_IGNORE;
		} else if (base_type(arg_type) == ARG_PTR_TO_ARENA) {
			arg_type |= PTR_MAYBE_NULL;
		} else if (base_type(arg_type) == ARG_PTR_TO_MEM) {
			proto->arg_size[arg] = sub->args[slot].mem_size;
			arg_type |= MEM_FIXED_SIZE | MEM_WRITE;
		} else if (base_type(arg_type) == ARG_PTR_TO_BTF_ID) {
			proto->arg_btf_id[arg] = &sub->args[slot].btf_id;
		}
		proto->arg_type[arg] = arg_type;
		t = btf_type_skip_modifiers(btf, args[arg].type, NULL);
		slot += btf_arg_slots(t);
	}
}

/*
 * The argument slots that the code of a static subprog takes, whatever its BTF says.
 * Liveness errs on the safe side: a callx in the subprog counts as a read of all that the subprogs
 * whose address is taken read or declare.
 * But it misses r3-r5 of bpf_trace_printk() and the flags of bpf_get_branch_snapshot(), which
 * their protos do not declare. Such a subprog prints or passes a wrong number under a tracer.
 * The helpers are safe with any value there: the verifier never checks these registers.
 */
static u32 code_arg_slots(struct bpf_verifier_env *env, struct bpf_subprog_info *sub)
{
	u32 live_regs = env->insn_aux_data[sub->start].live_regs_before;

	if (bpf_in_stack_arg_cnt(sub))
		return MAX_BPF_FUNC_REG_ARGS + bpf_in_stack_arg_cnt(sub);
	return fls((live_regs & GENMASK(BPF_REG_5, BPF_REG_1)) >> BPF_REG_1);
}

static int btf_check_func_arg_match(struct bpf_verifier_env *env, int subprog, struct btf *btf)
{
	struct bpf_subprog_info *sub = subprog_info(env, subprog);
	struct bpf_func_state *caller = cur_func(env);
	const struct btf_type *func, *func_proto;
	struct bpf_call_arg_meta meta;
	struct bpf_func_proto *fn;
	int ret;
	u32 i;

	memset(&meta, 0, sizeof(meta));
	meta.btf = btf;
	meta.subprog_may_change_pkt = sub->changes_pkt_data;
	meta.subprog_is_static = !bpf_subprog_is_global(env, subprog);
	meta.func_name = bpf_subprog_name(env, subprog);

	ret = btf_prepare_func_args(env, subprog);
	if (ret)
		return ret;

	func = btf_type_by_id(btf, env->prog->aux->func_info[subprog].type_id);
	func_proto = btf_type_by_id(btf, func->type);

	fn = &env->bpf_subprog_scratch;
	gen_subprog_arg_proto(sub, btf, func_proto, fn);
	meta.fn = fn;
	meta.func_proto = func_proto;

	/*
	 * Check if all arguments declared in BTF are initialized,
	 * and if the code takes no other arguments: a trampoline keeps only
	 * what BTF declares. If not, the BTF is unreliable.
	 */
	if (!bpf_subprog_is_global(env, subprog)) {
		if (code_arg_slots(env, sub) > sub->arg_slot_cnt)
			return -EINVAL;
		for (i = 0; i < min_t(u32, sub->arg_slot_cnt, MAX_BPF_FUNC_REG_ARGS); i++)
			if (caller->regs[BPF_REG_1 + i].type == NOT_INIT)
				return -EINVAL;
		/* check_func_args() reports a missing slot that the code loads: it has the name */
		for (i = max(i, code_arg_slots(env, sub)); i < sub->arg_slot_cnt; i++)
			if (!bpf_get_spilled_stack_arg(i - MAX_BPF_FUNC_REG_ARGS, caller))
				return -EINVAL;
	}
	return check_func_args(env, &meta, env->insn_idx);
}

/*
 * Check that call-site argument states match a subprog's BTF signature.
 *
 * Returns:
 * EFAULT - there is a verifier bug. Abort verification.
 * ENODATA - a static function loads a stack argument that is not there.
 * Other errors - there is a type mismatch or BTF is not available.
 * 0 - BTF matches with what bpf_reg_state expects.
 */
static int btf_check_subprog_call(struct bpf_verifier_env *env, int subprog)
{
	struct bpf_prog *prog = env->prog;
	struct btf *btf = prog->aux->btf;
	bool no_report = env->no_report;
	u32 btf_id;
	int err;

	if (!prog->aux->func_info)
		return -EINVAL;

	btf_id = prog->aux->func_info[subprog].type_id;
	if (!btf_id)
		return -EFAULT;

	if (prog->aux->func_info_aux[subprog].unreliable)
		return -EINVAL;

	err = btf_check_func_arg_match(env, subprog, btf);
	env->no_report = no_report;
	/* Compiler optimizations can remove arguments from static functions
	 * or mismatched type can be passed into a global function.
	 * Mark a static function as unreliable from BTF point of view. The other call is unproven.
	 */
	if (err && !bpf_subprog_is_global(env, subprog))
		prog->aux->func_info_aux[subprog].unreliable = true;
	return err;
}

/* The helper returns */
static void leave_callback(struct bpf_func_state *caller)
{
	struct loop_stack_entry *entry = bpf_top_loop(caller);

	caller->callback_depth = 0;
	if (entry && entry->loop->kind == BPF_LOOP_CALLBACK)
		leave_loops(caller, caller->loop_stack_cnt - 1);
}

/* The helper has an unwind label for its callback (a "pad" in identifiers), see bpf_call_cb() */
static bool helper_has_cb_pad(enum bpf_func_id func_id)
{
	switch (func_id) {
	case BPF_FUNC_loop:
	case BPF_FUNC_for_each_map_elem:
	case BPF_FUNC_find_vma:
	case BPF_FUNC_user_ringbuf_drain:
		return true;
	default:
		return false;
	}
}

static bool kfunc_has_cb_pad(u32 btf_id)
{
	return is_bpf_rbtree_add_kfunc(btf_id);
}

static bool insn_has_cb_pad(const struct bpf_insn *insn)
{
	return BPF_HAS_CB_PADS &&
	       ((bpf_helper_call(insn) && helper_has_cb_pad(insn->imm)) ||
		(bpf_pseudo_kfunc_call(insn) && kfunc_has_cb_pad(insn->imm)));
}

extern struct exception_table_entry __start___ex_table[];
extern struct exception_table_entry __stop___ex_table[];

/*
 * Does the function at @addr call a callback with bpf_call_cb()? Such a call has an exception
 * table entry whose key is its return address.
 */
static bool func_has_cb_pad(unsigned long addr)
{
#ifdef ARCH_HAS_RELATIVE_EXTABLE
	const struct exception_table_entry *e = __start___ex_table, *end = __stop___ex_table;
	unsigned long size, off, key;
	struct module *mod;

	/* Only a JIT that unwinds can recognize such an entry. Without one, trust the lists. */
	if (!bpf_jit_supports_unwind())
		return true;
	/* Without kallsyms the size of the function is not known, and the lists are trusted. */
	if (!kallsyms_lookup_size_offset(addr, &size, &off))
		return true;
	addr -= off;
	guard(rcu)();
	mod = __module_address(addr);
	if (mod) {
		e = mod->extable;
		end = e + mod->num_exentries;
	}
	for (; e < end; e++) {
		key = (unsigned long)&e->insn + e->insn;
		/* bpf_unwind_target() returns the key itself for an entry of any other kind */
		if (key > addr && key - addr <= size && bpf_unwind_target(key) != key)
			return true;
	}
#endif
	return false;
}

/*
 * The lists above say that the function @name at @addr has an unwind label. They are kept by hand,
 * so check it. If a listed function had no label, unwind_exit or cancel_exit of its callback would
 * find no exception table entry and return to the function like exit, and nothing would warn.
 * Each function is checked once per load.
 */
static int check_cb_pad(struct bpf_verifier_env *env, unsigned long addr, const char *name)
{
	int i;

	for (i = 0; i < env->cb_pad_cnt; i++)
		if (env->cb_pads[i] == addr)
			return 0;
	if (verifier_bug_if(!func_has_cb_pad(addr), env,
			    "%s has no landing pad for its callback", name))
		return -EFAULT;
	if (env->cb_pad_cnt < ARRAY_SIZE(env->cb_pads))
		env->cb_pads[env->cb_pad_cnt++] = addr;
	return 0;
}

/*
 * A helper or a kfunc is a C frame between its callback and the BPF code that called it. When the
 * callback unwinds, a helper with an unwind label releases what it holds and leaves to the
 * unwind_goto or cancel_goto after its own call, with the R0 of the callback. Reject a callback
 * that can unwind if the helper has no label. A callback without unwind_exit can unwind too, at
 * the stack check of a recursive function, see check_recursion_guard().
 */
static int check_cb_unwind(struct bpf_verifier_env *env, struct bpf_insn *insn, int subprog)
{
	if (!bpf_subprog_unwinds(&env->subprog_info[subprog]))
		return 0;
	/* The helpers have unwind labels only with asm goto outputs, see bpf_call_cb(). */
	if (!BPF_HAS_CB_PADS) {
		verbose(env, "callback cannot unwind: the helpers have no pads\n");
		return -ENOTSUPP;
	}
	if (!insn_has_cb_pad(insn)) {
		verbose(env, "callback cannot unwind\n");
		return -EINVAL;
	}
	return 0;
}

/*
 * @subprog is entered without a call that hands a reference over: as a callback, or verified
 * separately from its callers. If it owns an argument, the store at its entry would fill a hidden
 * slot with a pointer that the frame does not hold. So it gets no hidden slots for references.
 */
static void enter_empty_handed(struct bpf_verifier_env *env, int subprog)
{
	if (env->subprog_info[subprog].owns_args)
		env->subprog_info[subprog].no_slots |= BIT(BPF_PAD_GROUP_REFS);
}

static int push_callback_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
			      int insn_idx, int subprog,
			      set_callee_state_fn set_callee_state_cb)
{
	struct bpf_verifier_state *state = env->cur_state, *callback_state;
	struct bpf_func_state *caller, *callee;
	int err;

	caller = state->frame[state->curframe];
	/* The callback unwound. This second visit only applies the effects of the helper. */
	if (state->unwound) {
		leave_callback(caller);
		return 0;
	}
	err = btf_check_subprog_call(env, subprog);
	if (err == -EFAULT)
		return err;
	if (bpf_in_stack_arg_cnt(&env->subprog_info[subprog])) {
		verbose(env, "callback subprog cannot have stack args\n");
		return -EINVAL;
	}

	/* set_callee_state is used for direct subprog calls, but we are
	 * interested in validating only BPF helpers that can call subprogs as
	 * callbacks
	 */
	env->subprog_info[subprog].is_cb = true;
	if (bpf_pseudo_kfunc_call(insn) || insn->imm != BPF_FUNC_loop ||
	    !env->insn_aux_data[insn_idx].loop_inline_state.fit_for_inline)
		env->subprog_info[subprog].called_by_kernel = true;
	enter_empty_handed(env, subprog);
	if (bpf_pseudo_kfunc_call(insn) &&
	    !is_callback_calling_kfunc(insn->imm)) {
		verifier_bug(env, "kfunc %s#%d not marked as callback-calling",
			     func_id_name(insn->imm), insn->imm);
		return -EFAULT;
	} else if (!bpf_pseudo_kfunc_call(insn) &&
		   !is_callback_calling_function(insn->imm)) { /* helper */
		verifier_bug(env, "helper %s#%d not marked as callback-calling",
			     func_id_name(insn->imm), insn->imm);
		return -EFAULT;
	}

	if (bpf_is_async_callback_calling_insn(insn)) {
		struct bpf_verifier_state *async_cb;

		if (state->speculative)
			return 0;
		/* there is no real recursion here. timer and workqueue callbacks are async */
		/* there is no cgroup to take the storage from */
		if (env->prog->aux->cgroup_storage[BPF_CGROUP_STORAGE_SHARED] ||
		    env->prog->aux->cgroup_storage[BPF_CGROUP_STORAGE_PERCPU]) {
			verbose(env, "async callback in a program with cgroup storage\n");
			return -EINVAL;
		}
		env->subprog_info[subprog].is_async_cb = true;
		async_cb = push_async_cb(env, env->subprog_info[subprog].start,
					 insn_idx, subprog,
					 is_async_cb_sleepable(env, insn));
		if (IS_ERR(async_cb))
			return PTR_ERR(async_cb);
		if (is_async_cb_sleepable(env, insn))
			env->sleepable_async_cb = true;
		callee = async_cb->frame[0];

		/* Convert bpf_timer_set_callback() args into timer callback args */
		err = set_callee_state_cb(env, caller, callee, insn_idx);
		if (err)
			return err;

		return 0;
	}

	/*
	 * The address of the callback might be taken in another function or
	 * read from a map, see check_func_ptr_read(). Like with callx it's
	 * known here what is called.
	 */
	err = record_callx_edge(env, caller->subprogno, subprog);
	if (err)
		return err;
	stuck_frame_calls(env, subprog);

	if (!bpf_pseudo_kfunc_call(insn) &&
	    (insn->imm == BPF_FUNC_loop || insn->imm == BPF_FUNC_for_each_map_elem))
		env->subprog_info[subprog].is_loop_cb = true;
	else
		env->subprog_info[subprog].is_other_cb = true;

	err = check_cb_unwind(env, insn, subprog);
	if (err)
		return err;
	if (!insn_has_cb_pad(insn)) {
		err = subprog_cannot_unwind(env, subprog);
		if (err)
			return err;
	}

	/* for callback functions enqueue entry to callback and
	 * proceed with next instruction within current frame.
	 */
	callback_state = push_stack(env, env->subprog_info[subprog].start, insn_idx, false);
	if (IS_ERR(callback_state))
		return PTR_ERR(callback_state);

	err = setup_func_entry(env, subprog, insn_idx, set_callee_state_cb,
			       callback_state);
	if (err)
		return err;

	callback_state->frame[callback_state->curframe - 1]->callback_depth++;
	leave_callback(caller);
	return 0;
}

enum {
	PROCESS_BPF_EXIT = 1,
	INSN_IDX_UPDATED = 2,
};

static void account_current_path(struct bpf_verifier_env *env);

/*
 * The function can be verified on its own, for the state at its entry, when
 * what it does depends on its arguments only and it cannot get to what its
 * callers have: nothing points to their stack.
 *
 * What the callers hold, references, locks and so on, is a part of that state:
 * it matters for what the function can do.
 */

/* What func_is_on_its_own() asks of an argument, be it in a register or on the stack */
static bool arg_needs_caller(struct bpf_verifier_env *env, const struct bpf_verifier_state *state,
			     const struct bpf_subprog_info *sub, const struct bpf_reg_state *reg)
{
	/* it can load a __ref argument from the context and release it */
	if (reg->type == PTR_TO_CTX && state->acquired_refs &&
	    env->prog->type == BPF_PROG_TYPE_STRUCT_OPS)
		return true;
	/* only the ids of what is held mean something without the caller */
	if (bpf_id_is_xreg(reg->id | reg->parent_id | reg->map_uid))
		return true;
	/*
	 * Packet pointers that share an id have ranges of the same size, see
	 * find_good_pkt_pointers(). The result has the range of all calls of the instance.
	 */
	if (reg_is_pkt_pointer(reg) && reg->id)
		return true;
	/* it checks how much of the packet is there, for the caller */
	if ((reg->type == PTR_TO_PACKET_END ||
	     (reg->type == PTR_TO_PACKET && sub->loads_pkt_end)) && !sub->recursive)
		return true;
	/* or whether there is something to point to */
	return type_may_be_null(reg->type) && !sub->recursive;
}

static bool func_is_on_its_own(struct bpf_verifier_env *env, struct bpf_verifier_state *state,
			       int subprog)
{
	struct bpf_func_state *caller = state->frame[state->curframe];
	struct bpf_subprog_info *sub = &env->subprog_info[subprog];
	u16 live = env->insn_aux_data[sub->start].live_regs_before;
	u32 i;

	if (sub->changes_pkt_data || sub->has_tail_call || sub->has_ld_abs ||
	    sub->is_cb || sub->is_async_cb || sub->is_exception_cb)
		return false;
	if (env->path_sensitive)
		return false;
	if (sub->releases_inherited &&
	    (state->acquired_refs || state->active_rcu_locks || state->active_preempt_locks))
		return false;
	/* what must not be done in that callback is refused by looking at the frames */
	if (in_rbtree_lock_required_cb(env))
		return false;
	for (i = BPF_REG_1; i <= BPF_REG_5; i++) {
		if (!(live & BIT(i)))
			continue;
		if (caller->regs[i].type == PTR_TO_STACK ||
		    base_type(caller->regs[i].type) == CONST_PTR_TO_DYNPTR)
			return false;
		if (arg_needs_caller(env, state, sub, &caller->regs[i]))
			return false;
		/* A call that hands a reference over is verified in the frames of its caller. */
		if ((sub->owns_args & BIT(i - BPF_REG_1)) &&
		    bpf_pad_handed_ref(env, state, caller, subprog, i) >= 0)
			return false;
	}
	/* callx of one function of a set asks before it is checked that the arguments are there */
	for (i = 0; i < bpf_in_stack_arg_cnt(sub) && i < caller->out_stack_arg_cnt; i++) {
		if (caller->stack_arg_regs[i].type == PTR_TO_STACK ||
		    base_type(caller->stack_arg_regs[i].type) == CONST_PTR_TO_DYNPTR)
			return false;
		if (arg_needs_caller(env, state, sub, &caller->stack_arg_regs[i]))
			return false;
	}
	return sub->recursive || !bpf_call_needs_frames(env, state, live);
}

static int enter_recursion(struct bpf_verifier_env *env, struct bpf_func_state *callee);
static int check_held_in_leftover(struct bpf_verifier_env *env,
				  const struct loop_stack_entry *entry);

static int call_func_on_its_own(struct bpf_verifier_env *env, int subprog, int insn_idx)
{
	u16 live = env->insn_aux_data[env->subprog_info[subprog].start].live_regs_before;
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_func_state *caller = state->frame[state->curframe], *callee, *frame;
	struct bpf_verifier_state entry = {};
	struct bpf_reg_state *reg;
	int i, err;

	callee = kzalloc_obj(*callee, BPF_VERIFIER_GFP);
	if (!callee)
		return -ENOMEM;
	entry.frame[0] = callee;
	entry.speculative = state->speculative;
	entry.in_sleepable = state->in_sleepable;
	entry.suspect_loops = state->suspect_loops;
	init_func_state(env, callee, BPF_MAIN_FUNC, 0, subprog);
	/* the frame that says so is not there when the function is verified */
	callee->in_rcu_callback_fn = in_rcu_callback(env);
	for (i = BPF_REG_1; i <= BPF_REG_5; i++)
		if (live & BIT(i))
			callee->regs[i] = caller->regs[i];
	i = bpf_in_stack_arg_cnt(&env->subprog_info[subprog]);
	err = grow_stack_arg_slots(env, callee, i) ?: enter_recursion(env, callee);
	if (err) {
		bpf_free_verifier_state(env, &entry, false);
		return err;
	}
	for (i = 0; i < callee->out_stack_arg_cnt; i++)
		callee->stack_arg_regs[i] = caller->stack_arg_regs[i];

	err = copy_reference_state(&entry, state);
	if (err) {
		bpf_free_verifier_state(env, &entry, false);
		return err;
	}
	bpf_for_each_reg_in_vstate(&entry, frame, reg, reg->grew_once = false);
	entry.max_held_cnt = state->max_held_cnt;
	callee->entry_refs = entry.acquired_refs;
	callee->entry_rcu_locks = entry.active_rcu_locks;
	callee->entry_preempt_locks = entry.active_preempt_locks;
	callee->call_rcu_locks = entry.active_rcu_locks;
	callee->call_preempt_locks = entry.active_preempt_locks;
	bpf_pad_note_args(callee, NULL);

	account_current_path(env);
	env->subprog_info[subprog].on_its_own = true;
	enter_empty_handed(env, subprog);
	err = bpf_flow_call(env, state, &entry, subprog, insn_idx);
	bpf_free_verifier_state(env, &entry, false);
	/* the call waits, there is nothing to go on with */
	return err ?: PROCESS_BPF_EXIT;
}

/*
 * A void function can leave a pointer to the stack in r0. The caller cannot read it. That holds
 * for the stack of a caller too: for stack liveness a call returns no pointer to the stack.
 */
static void hide_returned_stack_ptrs(struct bpf_verifier_env *env, u32 nregs,
				     struct bpf_reg_state *regs)
{
	u32 i;

	for (i = 0; i < nregs; i++) {
		if (regs[ret_regs[i]].type != PTR_TO_STACK)
			continue;
		verbose(env, "the caller cannot read the stack pointer in R%d\n", ret_regs[i]);
		bpf_diag_record_scrub(env, &regs[ret_regs[i]], BPF_DIAG_MOD_RET_STACK_PTR);
		bpf_mark_reg_not_init(env, &regs[ret_regs[i]]);
	}
}

/*
 * The current state leaves a function that is verified separately.
 * @exit_idx: the exit insn that the state is at, or else any exit of the function.
 */
static int exit_func_on_its_own(struct bpf_verifier_env *env, int exit_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_func_state *callee = state->frame[0];
	int err;

	hide_returned_stack_ptrs(env, bpf_ret_reg_pair(env, callee->subprogno) ? 2 : 1,
				 callee->regs);
	/* unwind_frame() has already marked a state that it brings here. */
	if (!state->unwound && bpf_is_unwind_exit(&env->prog->insnsi[env->insn_idx]))
		state->unwound = BPF_UNWOUND;

	/* Invalidate callee-local dynptrs and their slices before the frame goes away. */
	err = destroy_dynptrs_in_stack_slots(env, callee, 0,
					     callee->allocated_stack / BPF_REG_SIZE - 1);
	if (err)
		return err;

	account_current_path(env);
	err = bpf_flow_exit(env, state, exit_idx);
	return err ?: PROCESS_BPF_EXIT;
}

/*
 * @callee did not return to the call at @call_idx: it left with unwind_exit, or with cancel_exit if
 * @kernel. Record @callee at the site that the call becomes, see check_unwound_arrival(). There is
 * no site if @callee left with unwind_exit and the program has an unwind_goto after the call.
 */
static int check_unwound_return(struct bpf_verifier_env *env, int call_idx, int callee,
				bool kernel)
{
	if (kernel)
		return bpf_pad_note_callee(env, call_idx, callee, BPF_SITE_CANCEL_CALL);
	if (bpf_is_unwind_goto(&env->prog->insnsi[call_idx + 1]))
		return 0;
	return bpf_pad_note_callee(env, call_idx, callee, BPF_SITE_CALL);
}

static void mark_ptr_or_null_regs(struct bpf_verifier_state *vstate, u32 regno, bool is_null);

static u32 returned_id(u32 id)
{
	return bpf_id_is_xreg(id) ? BPF_RETURNED_ID(id) : id;
}

/*
 * Did the function find a pointer to be NULL whose reference @caller holds? @caller waits at the
 * call and does not know that yet, see ref_of_caller().
 */
static bool found_null_of_caller(const struct bpf_verifier_state *caller,
				 const struct bpf_verifier_state *exit)
{
	u32 i;

	for (i = 0; i < caller->acquired_refs; i++)
		if (exit->refs[i].type == REF_TYPE_PTR && exit->refs[i].found_null &&
		    !caller->refs[i].found_null)
			return true;
	return false;
}

/*
 * @caller waits at the call at @call_idx. @exit is the state at the exit of the
 * function. Make @caller the state after the call.
 */
int bpf_flow_return(struct bpf_verifier_env *env, struct bpf_verifier_state *caller,
		    const struct bpf_verifier_state *exit, int call_idx)
{
	struct bpf_func_state *frame = caller->frame[caller->curframe];
	const struct bpf_func_state *callee = exit->frame[0];
	u32 i, nregs, nheld = caller->acquired_refs;
	struct bpf_reg_state *reg;
	bool found_null;
	int err;

	caller->speculative |= exit->speculative;
	/*
	 * Keep only what the function held all the time. The state at its exit looks the same if
	 * the function released a lock and acquired it again. Else verify the function in the
	 * instance of the caller. Do the same if the function invalidated non-owning references
	 * and the caller holds anything: it has such references only under a lock. And do the
	 * same if the function returns after it found a pointer of the caller to be NULL.
	 */
	found_null = callee->entry_refs == nheld && !exit->unwound &&
		     found_null_of_caller(caller, exit);
	if (callee->entry_refs < nheld || (exit->invalidated_non_owning && nheld) ||
	    callee->entry_rcu_locks < caller->active_rcu_locks ||
	    callee->entry_preempt_locks < caller->active_preempt_locks || found_null) {
		if (exit->speculative)
			return -EACCES;
		if (env->log.level & BPF_LOG_LEVEL2)
			verbose(env, "func#%d %s what its caller holds at insn %d\n",
				callee->subprogno, found_null ? "finds NULL" : "releases",
				call_idx);
		env->subprog_info[callee->subprogno].releases_inherited = true;
		return BPF_EXIT_NEEDS_CALLER;
	}
	if (exit->unwound) {
		err = check_unwound_return(env, call_idx, callee->subprogno,
					   bpf_unwound_cancelled(exit->unwound));
		if (err)
			return err;
	}
	caller->unwound = exit->unwound;
	caller->max_held_cnt = max(caller->max_held_cnt, exit->max_held_cnt);
	caller->suspect_loops |= exit->suspect_loops;

	/*
	 * bpf_check_cfg() takes the subprog that loads the address of a function for the
	 * one that calls it. This one got the address from its caller. What it means for
	 * the packet pointers of the caller is found out in the context of the caller.
	 */
	if (exit->changed_pkt_data) {
		if (exit->speculative)
			return -EACCES;
		env->subprog_info[callee->subprogno].changes_pkt_data = true;
		return BPF_EXIT_NEEDS_CALLER;
	}

	bpf_pad_note_return(env, exit, frame, call_idx, !exit->unwound);
	for (i = 0; i < CALLER_SAVED_REGS; i++)
		bpf_mark_reg_not_init(env, &frame->regs[caller_saved[i]]);
	for (i = 0; i < frame->out_stack_arg_cnt; i++)
		bpf_mark_reg_not_init(env, &frame->stack_arg_regs[i]);

	/* what is held now is what was held at the call and what the function took */
	err = resize_reference_state(caller, exit->acquired_refs);
	if (err)
		return err;
	for (i = nheld; i < exit->acquired_refs; i++) {
		caller->refs[i] = exit->refs[i];
		caller->refs[i].origin = call_idx;
	}
	caller->held = exit->held;

	nregs = bpf_ret_reg_pair(env, callee->subprogno) ? 2 : 1;
	for (i = 0; i < nregs; i++) {
		reg = &frame->regs[ret_regs[i]];
		*reg = callee->regs[ret_regs[i]];
		reg->id = returned_id(reg->id);
		reg->parent_id = returned_id(reg->parent_id);
		reg->map_uid = returned_id(reg->map_uid);
		/* the function saw that a reference of the caller is not NULL */
		if (reg->id && !type_may_be_null(reg->type))
			mark_ptr_or_null_regs(caller, ret_regs[i], false);
	}
	return 0;
}

/*
 * At the entry of the current frame of @state, record which argument registers have a pointer whose
 * reference the caller holds (arg_refs[]). If the function owns such an argument, see
 * hand_over_more(), the call hands the reference over: it moves to the end of refs[] and counts as
 * acquired by the callee, whose landing pads release it. The caller holds it again if the callee
 * returns with it. No store follows a reference from one frame to another, so the callers get no
 * hidden slots for references. Nor does the callee if a call passes an owned argument that the
 * caller does not hold.
 */
static void hand_over_refs(struct bpf_verifier_env *env, struct bpf_verifier_state *state)
{
	const struct bpf_func_state *caller = state->frame[state->curframe - 1];
	struct bpf_func_state *callee = state->frame[state->curframe];
	struct bpf_subprog_info *sub = &env->subprog_info[callee->subprogno];
	u8 owns = sub->owns_args;
	struct bpf_reference_state ref;
	int i, f, idx;

	for (i = 0; i < MAX_BPF_FUNC_REG_ARGS; i++) {
		idx = bpf_pad_handed_ref(env, state, caller, callee->subprogno, BPF_REG_1 + i);
		if (idx < 0) {
			if (owns & BIT(i))
				sub->no_slots |= BIT(BPF_PAD_GROUP_REFS);
			continue;
		}
		callee->arg_refs[i] = idx < U8_MAX ? idx + 1 : 0;
		if (!bpf_pad_reg_is_handle(&caller->regs[BPF_REG_1 + i], &state->refs[idx]))
			callee->args_off |= BIT(i);
		if (!(owns & BIT(i)))
			continue;
		bpf_pad_note_entry(env, state, BPF_REG_1 + i, idx);
		ref = state->refs[idx];
		release_reference_state(state, idx);
		state->refs[state->acquired_refs++] = ref;
		for (f = 0; f < state->curframe; f++)
			env->subprog_info[state->frame[f]->subprogno].no_slots |=
				BIT(BPF_PAD_GROUP_REFS);
	}
}

/*
 * Call of a static subprog. Unless the callee is verified on its own it is
 * verified in the context of the caller, hence set up a new frame and
 * continue from the first instruction of the callee.
 */
static int check_static_func_call(struct bpf_verifier_env *env, int subprog,
				  int *insn_idx)
{
	struct bpf_subprog_info *caller_info, *callee_info = &env->subprog_info[subprog];
	struct bpf_verifier_state *state = env->cur_state;
	u16 callee_incoming, stack_arg_cnt;
	struct bpf_func_state *caller;
	int err;

	caller = state->frame[state->curframe];
	env->subprog_info[subprog].is_called = true;

	/*
	 * Track caller's total stack arg count (incoming + max outgoing).
	 * This is needed so the JIT knows how much stack arg space to allocate.
	 * The callee can load less than its prototype has, and the caller can still store
	 * all of it. Count the slots of the prototype only as far as the caller has stored
	 * them: compilers store before the call. check_after_pass() fails for the rest.
	 */
	caller_info = &env->subprog_info[caller->subprogno];
	callee_incoming = bpf_in_stack_arg_cnt(callee_info);
	stack_arg_cnt = bpf_in_stack_arg_cnt(caller_info) +
			max_t(int, callee_incoming,
			      min_t(int, caller_info->max_out_stack_arg_cnt,
				    callee_info->arg_slot_cnt - MAX_BPF_FUNC_REG_ARGS));
	if (stack_arg_cnt > caller_info->stack_arg_cnt)
		caller_info->stack_arg_cnt = stack_arg_cnt;
	/* btf_check_subprog_call() doesn't get to it when BTF is not reliable */
	err = check_outgoing_stack_args(env, caller, MAX_BPF_FUNC_REG_ARGS + callee_incoming,
					bpf_subprog_name(env, subprog), NULL, NULL);
	if (err)
		return err;

	if (func_is_on_its_own(env, state, subprog))
		return call_func_on_its_own(env, subprog, *insn_idx);

	/*
	 * For regular function entry setup new frame and continue
	 * from that frame.
	 */
	err = setup_func_entry(env, subprog, *insn_idx, set_callee_state, state);
	if (err)
		return err;
	hand_over_refs(env, state);

	bpf_diag_record_scrub(env, &caller->regs[BPF_REG_0], BPF_DIAG_MOD_CALLER_SAVED);
	clear_caller_saved_regs(env, caller->regs);

	/* and go analyze first insn of the callee */
	*insn_idx = env->subprog_info[subprog].start - 1;

	if (env->log.level & BPF_LOG_LEVEL) {
		verbose(env, "caller:\n");
		print_verifier_state(env, state, caller->frameno, true);
		verbose(env, "callee:\n");
		print_verifier_state(env, state, state->curframe, true);
	}

	return 0;
}

enum { SUBPROG_IN_PASS = BIT(0), SUBPROG_CHECK_AGAIN = BIT(1) };

/* A global subprog is checked when this is not the main prog that it's verified for */
static u32 subprog_caller(struct bpf_verifier_env *env, int subprog, int context)
{
	u32 verified = subprog_aux(env, subprog)->verified[context];

	if (verified && !(env->calls.marks[subprog] & SUBPROG_CHECK_AGAIN))
		return verified;
	return 1 + env->cur_main;
}

static int check_func_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
			   int *insn_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_func_state *caller;
	int err, subprog, target_insn;
	u32 i, nregs;

	target_insn = *insn_idx + insn->imm + 1;
	subprog = bpf_find_subprog(env, target_insn);
	if (verifier_bug_if(subprog < 0, env, "target of func call at insn %d is not a program",
			    target_insn))
		return -EFAULT;

	caller = state->frame[state->curframe];
	err = btf_check_subprog_call(env, subprog);
	if (err == -EFAULT)
		return err;
	if (err == -ENODATA)
		return -EINVAL;
	stuck_frame_calls(env, subprog);
	if (bpf_subprog_is_global(env, subprog)) {
		struct bpf_func_info_aux *sub_aux = subprog_aux(env, subprog);
		const char *sub_name = bpf_subprog_name(env, subprog);
		const char *operation;
		bool returns_void;

		if (env->cur_state->active_locks) {
			verbose(env, "global function calls are not allowed while holding a lock,\n"
				     "use static function instead\n");
			operation = bpf_diag_fmt(env, "global function %s()", sub_name);
			bpf_diag_ctx_active(env, *insn_idx, operation, BPF_DIAG_CONTEXT_LOCK,
					    "Release the lock before calling the global function, or use a static function instead.");
			return -EINVAL;
		}

		if (env->subprog_info[subprog].might_sleep && !in_sleepable_context(env)) {
			const char *suggestion;

			verbose(env, "sleepable global function %s() called in %s\n",
				sub_name, non_sleepable_context_description(env));
			if (in_sleepable(env))
				suggestion = "Move the call outside the critical section, or use a non-sleepable function.";
			else
				suggestion = "Mark the program sleepable if the program type allows it, or use a non-sleepable function.";
			operation = bpf_diag_fmt(env, "sleepable global function %s()", sub_name);
			bpf_diag_ctx_forbidden(env, *insn_idx, operation, suggestion);
			return -EINVAL;
		}

		if (err) {
			verbose(env, "Caller passes invalid args into func#%d ('%s')\n",
				subprog, sub_name);
			return err;
		}

		if (env->log.level & BPF_LOG_LEVEL)
			verbose(env, "Func#%d ('%s') is global and assumed valid.\n",
				subprog, sub_name);
		i = in_sleepable_context(env) ? BPF_FUNC_CTX_SLEEPABLE :
		    has_rcu_read_lock(env) ? BPF_FUNC_CTX_NON_SLEEPABLE : BPF_FUNC_CTX_NO_RCU_LOCK;
		sub_aux->called[i] = subprog_caller(env, subprog, i);
		returns_void = subprog_returns_void(env, subprog);
		if (env->subprog_info[subprog].changes_pkt_data)
			clear_all_pkt_pointers(env);
		if (returns_void)
			bpf_diag_record_scrub(env, &caller->regs[BPF_REG_0], BPF_DIAG_MOD_CALLER_SAVED);
		else
			bpf_diag_mod_begin(env, &caller->regs[BPF_REG_0], NULL, BPF_DIAG_MOD_WRITE);
		clear_caller_saved_regs(env, caller->regs);
		invalidate_outgoing_stack_args(env, cur_func(env));
		/*
		 * What the callers of a global function hold is not known
		 * while it is verified.
		 */
		if (!env->subprog_info[subprog].changes_pkt_data &&
		    (!bpf_subprog_is_main(env, state->frame[0]->subprogno) ||
		     holds_pkt_pointers(env)))
			sub_aux->called_with_pkt_ptrs = true;

		/*
		 * A non-void global function returns a 64-bit SCALAR_VALUE in
		 * R0, or a >8 byte SCALAR_VALUE in the R0:R2 register pair.
		 */
		if (!returns_void) {
			nregs = bpf_ret_reg_pair(env, subprog) ? 2 : 1;
			mark_reg_unknown(env, caller->regs, ret_regs[0]);
			bpf_diag_mod_end(env);
			for (i = 1; i < nregs; i++) {
				bpf_diag_mod_begin(env, &caller->regs[ret_regs[i]], NULL,
						   BPF_DIAG_MOD_WRITE);
				mark_reg_unknown(env, caller->regs, ret_regs[i]);
				bpf_diag_mod_end(env);
			}
		}

		/*
		 * No state comes back from a global subprog. Push one for each way in which it is
		 * known to leave without returning: with unwind_exit and with cancel_exit.
		 */
		for (i = 0; i < 2; i++) {
			struct bpf_subprog_info *sub = &env->subprog_info[subprog];
			struct bpf_verifier_state *branch;
			bool kernel = i;

			sub->call_skips_unwind |= !sub->did_unwind;
			sub->call_skips_cancel |= !sub->did_cancel;
			if (!(kernel ? sub->did_cancel : sub->did_unwind) || !sub->bail_unwinds)
				continue;
			err = check_unwound_return(env, *insn_idx, subprog, kernel);
			if (err)
				return err;
			branch = push_stack(env, *insn_idx + 1, *insn_idx, false);
			if (IS_ERR(branch))
				return PTR_ERR(branch);
			branch->unwound = bpf_unwound_mark(kernel, false);
			/* R0 has the value of the unwinding, also after a void function. */
			mark_reg_unknown(env, branch->frame[branch->curframe]->regs, BPF_REG_0);
		}

		/* continue with next insn after call */
		return 0;
	}

	return check_static_func_call(env, subprog, insn_idx);
}

/*
 * callx dst_reg: call a bpf subprog whose address is in dst_reg.
 *
 * The address of a subprog is either loaded into a register by ld_imm64 with
 * src_reg == BPF_PSEUDO_FUNC, or it is read from a frozen read-only map, see
 * resolve_func_ptrs(). Both are possible for static subprogs only. Hence all
 * possible callees of callx are discovered by add_subprogs() and are reachable
 * in the control flow graph before the main verification pass begins.
 * PTR_TO_FUNC register identifies the callee, so from here on callx is verified
 * as a direct call of that static subprog.
 */
static int check_func_callx_one(struct bpf_verifier_env *env, int subprog, int *insn_idx)
{
	int err;

	err = btf_check_subprog_call(env, subprog);
	if (err == -EFAULT)
		return err;
	if (err == -ENODATA)
		return -EINVAL;

	/* bpf_compute_live_registers() counts on it */
	if (verifier_bug_if(!env->subprog_info[subprog].addr_taken, env,
			    "callx of %s() whose address is not taken",
			    bpf_subprog_name(env, subprog)))
		return -EFAULT;

	err = record_callx_edge(env, cur_func(env)->subprogno, subprog);
	if (err)
		return err;
	stuck_frame_calls(env, subprog);
	env->subprog_info[subprog].via_callx = true;

	return check_static_func_call(env, subprog, insn_idx);
}

/* The insn needs to know the function: go on with each function of the set. */
static int split_func_set(struct bpf_verifier_env *env, int regno)
{
	struct bpf_reg_state *reg = reg_state(env, regno);
	struct bpf_verifier_state *branch;
	struct bpf_func_set *set;
	u32 i;

	if (reg->type != PTR_TO_FUNC || !reg->func_set)
		return 0;
	set = env->func_sets[reg->func_set - 1];
	reg->func_set = 0;
	for (i = 0; i < set->cnt; i++) {
		reg->subprogno = set->subprog[i];
		if (i == set->cnt - 1)
			break;
		branch = push_stack(env, env->insn_idx, env->insn_idx, false);
		if (IS_ERR(branch))
			return PTR_ERR(branch);
		env->head->again = true;
	}
	return 0;
}

/*
 * callx of one of the functions of a set. A function that is verified on its own
 * gets a copy of the state that waits for it. Nothing meets at an insn.
 */
static int check_func_callx_set(struct bpf_verifier_env *env, int regno, int *insn_idx)
{
	struct bpf_verifier_state *cur = env->cur_state, *copy, *branch;
	struct bpf_reg_state *reg = reg_state(env, regno);
	struct bpf_func_set *set = env->func_sets[reg->func_set - 1];
	int err = 0;
	u32 i;

	/* once, and not in every copy */
	account_current_path(env);
	reg->func_set = 0;
	for (i = 0; i < set->cnt && !err; i++) {
		reg->subprogno = set->subprog[i];
		if (!func_is_on_its_own(env, cur, set->subprog[i])) {
			branch = push_stack(env, *insn_idx, *insn_idx, false);
			if (IS_ERR(branch))
				return PTR_ERR(branch);
			env->head->again = true;
			continue;
		}
		copy = kzalloc_obj(*copy, BPF_VERIFIER_GFP);
		if (!copy)
			return -ENOMEM;
		err = bpf_copy_verifier_state(env, copy, cur);
		if (!err) {
			env->cur_state = copy;
			err = check_func_callx_one(env, set->subprog[i], insn_idx);
			env->cur_state = cur;
			/* do_check_block() looks at the state that failed */
			if (err < 0)
				swap(*cur, *copy);
		}
		bpf_free_verifier_state(env, copy, true);
		if (err == PROCESS_BPF_EXIT)
			err = 0;
		else if (verifier_bug_if(!err, env, "callx: func#%d doesn't wait", set->subprog[i]))
			err = -EFAULT;
	}
	/* all that is to be done has a state of its own */
	return err ?: PROCESS_BPF_EXIT;
}

static int check_func_callx(struct bpf_verifier_env *env, struct bpf_insn *insn,
			    int *insn_idx)
{
	struct bpf_reg_state *reg;
	const char *reason;
	int err;

	err = check_reg_arg(env, insn->dst_reg, SRC_OP);
	if (err)
		return err;

	reg = reg_state(env, insn->dst_reg);
	if (reg->type != PTR_TO_FUNC) {
		bpf_note_needs_ptr(env, reg);
		verbose(env, "R%d has type %s, expected func\n", insn->dst_reg,
			reg_type_str(env, reg->type));
		reason = bpf_diag_fmt(
			env, "R%d holds %s, but callx can only call through the address of a static BPF function.",
			insn->dst_reg, bpf_diag_reg_type_plain(env, reg->type));
		bpf_diag_register_type(
			env, *insn_idx, insn->dst_reg, "indirect call through a non-function pointer", reason,
			"Load the address of a static BPF function into the register before callx.");
		return -EACCES;
	}

	/*
	 * Arithmetic on PTR_TO_FUNC is allowed, but only unmodified address
	 * of a subprog can be called.
	 */
	err = check_ptr_off_reg(env, reg, insn->dst_reg);
	if (err)
		return err;

	/* the callx is valid, but only a JIT can execute it */
	err = require_callx_jit(env);
	if (err)
		return err;

	/* PTR_TO_FUNC is a pointer to a static subprog */
	if (reg->func_set)
		return check_func_callx_set(env, insn->dst_reg, insn_idx);
	return check_func_callx_one(env, reg->subprogno, insn_idx);
}

static void mark_map_callback_reg(struct bpf_reg_state *reg,
				  const struct bpf_reg_state *map_reg,
				  enum bpf_reg_type type)
{
	reg->type = type;
	__mark_reg_known_zero(reg);
	reg->map_ptr = map_reg->map_ptr;
	reg->map_uid = map_reg->map_uid;
}

int map_set_for_each_callback_args(struct bpf_verifier_env *env,
				   struct bpf_func_state *caller,
				   struct bpf_func_state *callee)
{
	/* bpf_for_each_map_elem(struct bpf_map *map, void *callback_fn,
	 *      void *callback_ctx, u64 flags);
	 * callback_fn(struct bpf_map *map, void *key, void *value,
	 *      void *callback_ctx);
	 */
	callee->regs[BPF_REG_1] = caller->regs[BPF_REG_1];

	mark_map_callback_reg(&callee->regs[BPF_REG_2], &caller->regs[BPF_REG_1], PTR_TO_MAP_KEY);
	mark_map_callback_reg(&callee->regs[BPF_REG_3], &caller->regs[BPF_REG_1], PTR_TO_MAP_VALUE);
	callee->regs[BPF_REG_3].id = bpf_new_id(env);

	/* pointer to stack or null */
	callee->regs[BPF_REG_4] = caller->regs[BPF_REG_3];
	return 0;
}

/* The arg points into the stack frame of the helper that calls the callback */
void mark_frame_scoped_arg(struct bpf_verifier_env *env,
			   struct bpf_func_state *callee, u32 regno)
{
	if (!callee->frame_id)
		callee->frame_id = bpf_new_id(env);
	callee->regs[regno].id = callee->frame_id;
	callee->regs[regno].parent_id = callee->frame_id;
}

static int set_callee_state(struct bpf_verifier_env *env,
			    struct bpf_func_state *caller,
			    struct bpf_func_state *callee, int insn_idx)
{
	int i;

	/* copy r1 - r5 args that callee can access.  The copy includes parent
	 * pointers, which connects us up to the liveness chain
	 */
	for (i = BPF_REG_1; i <= BPF_REG_5; i++)
		callee->regs[i] = caller->regs[i];
	return 0;
}

static int set_map_elem_callback_state(struct bpf_verifier_env *env,
				       struct bpf_func_state *caller,
				       struct bpf_func_state *callee,
				       int insn_idx)
{
	struct bpf_insn_aux_data *insn_aux = &env->insn_aux_data[insn_idx];
	struct bpf_map *map;
	int err;

	/* valid map_ptr and poison value does not matter */
	map = insn_aux->map_ptr_state.map_ptr;
	if (!map->ops->map_set_for_each_callback_args ||
	    !map->ops->map_for_each_callback) {
		verbose(env, "callback function not allowed for map\n");
		return -ENOTSUPP;
	}

	err = map->ops->map_set_for_each_callback_args(env, caller, callee);
	if (err)
		return err;

	switch (map->map_type) {
	case BPF_MAP_TYPE_HASH:
	case BPF_MAP_TYPE_PERCPU_HASH:
	case BPF_MAP_TYPE_LRU_HASH:
	case BPF_MAP_TYPE_LRU_PERCPU_HASH:
	case BPF_MAP_TYPE_RHASH:
		/* Hash tables run the callback under rcu_read_lock(). */
		callee->in_rcu_callback_fn = true;
		break;
	default:
		break;
	}

	callee->in_callback_fn = true;
	callee->callback_ret_range = retval_range(0, 1);
	return 0;
}

static int set_loop_callback_state(struct bpf_verifier_env *env,
				   struct bpf_func_state *caller,
				   struct bpf_func_state *callee,
				   int insn_idx)
{
	/* bpf_loop(u32 nr_loops, void *callback_fn, void *callback_ctx,
	 *	    u64 flags);
	 * callback_fn(u64 index, void *callback_ctx);
	 */
	callee->regs[BPF_REG_1].type = SCALAR_VALUE;
	callee->regs[BPF_REG_2] = caller->regs[BPF_REG_3];

	callee->in_callback_fn = true;
	callee->callback_ret_range = retval_range(0, 1);
	return 0;
}

static int set_timer_callback_state(struct bpf_verifier_env *env,
				    struct bpf_func_state *caller,
				    struct bpf_func_state *callee,
				    int insn_idx)
{
	/* bpf_timer_set_callback(struct bpf_timer *timer, void *callback_fn);
	 * callback_fn(struct bpf_map *map, void *key, void *value);
	 */
	mark_map_callback_reg(&callee->regs[BPF_REG_1], &caller->regs[BPF_REG_1], CONST_PTR_TO_MAP);
	mark_map_callback_reg(&callee->regs[BPF_REG_2], &caller->regs[BPF_REG_1], PTR_TO_MAP_KEY);
	mark_map_callback_reg(&callee->regs[BPF_REG_3], &caller->regs[BPF_REG_1], PTR_TO_MAP_VALUE);
	callee->regs[BPF_REG_3].id = bpf_new_id(env);

	callee->in_async_callback_fn = true;
	return 0;
}

static int set_find_vma_callback_state(struct bpf_verifier_env *env,
				       struct bpf_func_state *caller,
				       struct bpf_func_state *callee,
				       int insn_idx)
{
	/* bpf_find_vma(struct task_struct *task, u64 addr,
	 *               void *callback_fn, void *callback_ctx, u64 flags)
	 * (callback_fn)(struct task_struct *task,
	 *               struct vm_area_struct *vma, void *callback_ctx);
	 */
	callee->regs[BPF_REG_1] = caller->regs[BPF_REG_1];

	callee->regs[BPF_REG_2].type = PTR_TO_BTF_ID;
	__mark_reg_known_zero(&callee->regs[BPF_REG_2]);
	callee->regs[BPF_REG_2].btf =  btf_vmlinux;
	callee->regs[BPF_REG_2].btf_id = btf_tracing_ids[BTF_TRACING_TYPE_VMA];

	/* pointer to stack or null */
	callee->regs[BPF_REG_3] = caller->regs[BPF_REG_4];
	callee->in_callback_fn = true;
	/* bpf_find_vma() runs the callback under mmap_lock and RCU. */
	callee->in_rcu_callback_fn = true;
	callee->callback_ret_range = retval_range(0, 1);
	return 0;
}

static int set_user_ringbuf_callback_state(struct bpf_verifier_env *env,
					   struct bpf_func_state *caller,
					   struct bpf_func_state *callee,
					   int insn_idx)
{
	/* bpf_user_ringbuf_drain(struct bpf_map *map, void *callback_fn, void
	 *			  callback_ctx, u64 flags);
	 * callback_fn(const struct bpf_dynptr_t* dynptr, void *callback_ctx);
	 */
	mark_dynptr_cb_reg(env, &callee->regs[BPF_REG_1], BPF_DYNPTR_TYPE_LOCAL);
	mark_frame_scoped_arg(env, callee, BPF_REG_1);
	callee->regs[BPF_REG_2] = caller->regs[BPF_REG_3];

	callee->in_callback_fn = true;
	callee->callback_ret_range = retval_range(0, 1);
	return 0;
}

static int set_rbtree_add_callback_state(struct bpf_verifier_env *env,
					 struct bpf_func_state *caller,
					 struct bpf_func_state *callee,
					 int insn_idx)
{
	/* void bpf_rbtree_add_impl(struct bpf_rb_root *root, struct bpf_rb_node *node,
	 *                     bool (less)(struct bpf_rb_node *a, const struct bpf_rb_node *b));
	 *
	 * 'struct bpf_rb_node *node' arg to bpf_rbtree_add_impl is the same PTR_TO_BTF_ID w/ offset
	 * that 'less' callback args will be receiving. However, 'node' arg was release_reference'd
	 * by this point, so look at 'root'
	 */
	struct btf_field *field;

	field = reg_find_field_offset(&caller->regs[BPF_REG_1],
				      caller->regs[BPF_REG_1].var_off.value,
				      BPF_RB_ROOT);
	if (!field || !field->graph_root.value_btf_id)
		return -EFAULT;

	mark_reg_graph_node(callee->regs, BPF_REG_1, &field->graph_root);
	ref_set_non_owning(env, &callee->regs[BPF_REG_1]);
	mark_reg_graph_node(callee->regs, BPF_REG_2, &field->graph_root);
	ref_set_non_owning(env, &callee->regs[BPF_REG_2]);

	callee->in_callback_fn = true;
	callee->callback_ret_range = retval_range(0, 1);
	return 0;
}

static int set_task_work_schedule_callback_state(struct bpf_verifier_env *env,
						 struct bpf_func_state *caller,
						 struct bpf_func_state *callee,
						 int insn_idx)
{
	/*
	 * callback_fn(struct bpf_map *map, void *key, void *value);
	 */
	mark_map_callback_reg(&callee->regs[BPF_REG_1], &caller->regs[BPF_REG_3], CONST_PTR_TO_MAP);
	mark_map_callback_reg(&callee->regs[BPF_REG_2], &caller->regs[BPF_REG_3], PTR_TO_MAP_KEY);
	mark_map_callback_reg(&callee->regs[BPF_REG_3], &caller->regs[BPF_REG_3], PTR_TO_MAP_VALUE);
	callee->regs[BPF_REG_3].id = bpf_new_id(env);

	callee->in_async_callback_fn = true;
	callee->callback_ret_range = retval_range(S32_MIN, S32_MAX);
	return 0;
}

static int set_rcu_callback_state(struct bpf_verifier_env *env,
				  struct bpf_func_state *caller,
				  struct bpf_func_state *callee,
				  int insn_idx)
{
	/*
	 * callback_fn(struct bpf_map *map, void *key, void *value);
	 */
	mark_map_callback_reg(&callee->regs[BPF_REG_1], &caller->regs[BPF_REG_2], CONST_PTR_TO_MAP);
	mark_map_callback_reg(&callee->regs[BPF_REG_2], &caller->regs[BPF_REG_2], PTR_TO_MAP_KEY);
	mark_map_callback_reg(&callee->regs[BPF_REG_3], &caller->regs[BPF_REG_2], PTR_TO_MAP_VALUE);

	callee->in_async_callback_fn = true;
	callee->callback_ret_range = retval_range(S32_MIN, S32_MAX);
	return 0;
}

static bool is_rbtree_lock_required_kfunc(u32 btf_id);

static void account_processed_insn(struct bpf_verifier_env *env)
{
	struct bpf_func_state *frame = cur_func(env);

	env->insn_processed++;
	bpf_add_cost(env, 1, BPF_COST_INSN);
	frame->insns_subtotal++;
	env->subprog_info[frame->subprogno].insns_self++;
}

static void account_processed_insns(struct bpf_verifier_env *env,
				    struct bpf_func_state *callee,
				    struct bpf_func_state *caller)
{
	u32 insns;

	if (!callee)
		return;

	insns = callee->insns_subtotal;

	env->subprog_info[callee->subprogno].insns_total += insns;
	if (caller)
		caller->insns_subtotal += insns;
	callee->insns_subtotal = 0;
}

static void account_current_path(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *state = env->cur_state;
	int frame;

	for (frame = state->curframe; frame >= 0; frame--)
		account_processed_insns(env, state->frame[frame],
					frame ? state->frame[frame - 1] : NULL);
}

/*
 * Are we currently verifying the callback for an rbtree kfunc that must
 * be called with a lock held, or one of that callback's subprogs? If so,
 * no need to complain about an unreleased lock.
 */
static bool in_rbtree_lock_required_cb(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_insn *insn = env->prog->insnsi;
	struct bpf_func_state *callee;
	int kfunc_btf_id;
	u32 frame;

	for (frame = state->curframe; frame; frame--) {
		callee = state->frame[frame];
		if (!callee->in_callback_fn)
			continue;

		kfunc_btf_id = insn[callee->callsite].imm;
		if (is_rbtree_lock_required_kfunc(kfunc_btf_id))
			return true;
	}

	return false;
}

static bool retval_range_within(struct bpf_retval_range range, const struct bpf_reg_state *reg)
{
	if (range.return_32bit)
		return range.minval <= reg_s32_min(reg) && reg_s32_max(reg) <= range.maxval;
	else
		return range.minval <= reg_smin(reg) && reg_smax(reg) <= range.maxval;
}

static int prepare_func_exit(struct bpf_verifier_env *env, int *insn_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_func_state *caller, *callee;
	struct bpf_reg_state *r0;
	bool unwinds;
	u32 i, nregs;
	int err;

	callee = state->frame[state->curframe];
	r0 = &callee->regs[BPF_REG_0];
	/*
	 * A callback passes on R0 alone, whatever its prototype says, both when it returns to
	 * the helper and when it unwinds through the unwind label of the helper. R2 stays the
	 * caller's, because the second visit of the call reads the arguments.
	 */
	nregs = !callee->in_callback_fn && bpf_ret_reg_pair(env, callee->subprogno) ? 2 : 1;

	caller = state->frame[state->curframe - 1];
	unwinds = bpf_is_unwind_exit(&env->prog->insnsi[*insn_idx]) || state->unwound;
	if (unwinds) {
		/* unwind_frame() has already marked a state that it brings here. */
		bool kernel = bpf_unwound_cancelled(state->unwound);

		err = check_unwound_return(env, callee->callsite, callee->subprogno, kernel);
		if (err)
			return err;
		state->unwound = bpf_unwound_mark(kernel, callee->in_callback_fn);
	}
	bpf_pad_note_return(env, state, caller, callee->callsite,
			    !unwinds && !callee->in_callback_fn);
	if (callee->in_callback_fn && !unwinds) {
		/* the helper continues after the barrier of its call */
		if (state->speculative)
			return -EACCES;
		if (r0->type != SCALAR_VALUE) {
			verbose(env, "R0 not a scalar value\n");
			return -EACCES;
		}

		/* It's called any number of times: what it takes it has to release. */
		for (i = callee->entry_refs; i < state->acquired_refs; i++) {
			if (state->refs[i].type != REF_TYPE_PTR)
				continue;
			verbose(env, "Unreleased reference id=%d alloc_insn=%d\n",
				state->refs[i].id, state->refs[i].insn_idx);
			bpf_diag_leak(env, &state->refs[i], *insn_idx);
			return -EINVAL;
		}

		/* enforce R0 return value range, and bpf_callback_t returns 64bit */
		if (!retval_range_within(callee->callback_ret_range, r0)) {
			verbose_invalid_scalar(env, r0, callee->callback_ret_range,
					       "At callback return", "R0");
			return -EINVAL;
		}
		if (!bpf_calls_callback(env, callee->callsite)) {
			verifier_bug(env, "in callback at %d, callsite %d !calls_callback",
				     *insn_idx, callee->callsite);
			return -EFAULT;
		}
	} else {
		/*
		 * return to the caller whatever the callee had in the
		 * return register(s)
		 */
		for (i = 0; i < nregs; i++) {
			u32 regno = ret_regs[i];

			bpf_diag_mod_begin(env, &caller->regs[regno], &callee->regs[regno],
					   BPF_DIAG_MOD_WRITE);
			caller->regs[regno] = callee->regs[regno];
			bpf_diag_mod_end(env);
		}
		hide_returned_stack_ptrs(env, nregs, caller->regs);
		/* To the caller, the call acquired what the callee still holds. */
		for (i = callee->entry_refs; i < state->acquired_refs; i++)
			state->refs[i].origin = callee->callsite;
	}

	/* Invalidate callee-local dynptrs and their slices before the frame goes away. */
	err = destroy_dynptrs_in_stack_slots(env, callee, 0,
					     callee->allocated_stack / BPF_REG_SIZE - 1);
	if (err)
		return err;
	invalidate_stack_slices(env, callee->frameno, INT_MIN, 0);
	if (callee->frame_id) {
		err = invalidate_reference(env, callee->frame_id);
		if (err)
			return err;
	}

	/* for callbacks like bpf_loop or bpf_for_each_map_elem go back to callsite,
	 * there function call logic would reschedule callback visit.
	 */
	/*
	 * A callback that unwound goes back to the call too, because the helper has effects of
	 * its own, such as releasing what it consumed. For a state that is marked unwound the
	 * call starts no further iteration, and R0 stays what the callback unwound with.
	 */
	if (callee->in_callback_fn)
		*insn_idx = callee->callsite;
	else
		*insn_idx = callee->callsite + 1;

	if (env->log.level & BPF_LOG_LEVEL) {
		verbose(env, "returning from callee:\n");
		print_verifier_state(env, state, callee->frameno, true);
		verbose(env, "to caller at %d:\n", *insn_idx);
		print_verifier_state(env, state, caller->frameno, true);
	}
	account_processed_insns(env, callee, caller);
	/* clear everything in the callee */
	free_func_state(callee);
	state->frame[state->curframe--] = NULL;
	invalidate_outgoing_stack_args(env, caller);
	return 0;
}

static int do_refine_retval_range(struct bpf_verifier_env *env,
				  struct bpf_reg_state *regs, int ret_type,
				  int func_id,
				  struct bpf_call_arg_meta *meta)
{
	struct bpf_retval_range range;
	struct bpf_reg_state *ret_reg = &regs[BPF_REG_0];
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);

	if (ret_type != RET_INTEGER)
		return 0;

	switch (func_id) {
	case BPF_FUNC_get_stack:
	case BPF_FUNC_get_task_stack:
	case BPF_FUNC_probe_read_str:
	case BPF_FUNC_probe_read_kernel_str:
	case BPF_FUNC_probe_read_user_str:
		reg_set_srange64(ret_reg, -MAX_ERRNO, meta->msize_max_value);
		reg_set_srange32(ret_reg, -MAX_ERRNO, meta->msize_max_value);
		reg_bounds_sync(ret_reg);
		break;
	case BPF_FUNC_get_smp_processor_id:
		reg_set_urange64(ret_reg, 0, nr_cpu_ids - 1);
		reg_set_urange32(ret_reg, 0, nr_cpu_ids - 1);
		reg_bounds_sync(ret_reg);
		break;
	case BPF_FUNC_get_retval:
		/*
		 * bpf_get_retval may see arbitrary value passed by bpf_prog_run_array_cg for
		 * CGROUP_GETSOCKOPT type.
		 */
		if (prog_type == BPF_PROG_TYPE_CGROUP_SOCKOPT &&
		    env->prog->expected_attach_type == BPF_CGROUP_GETSOCKOPT)
			break;

		/* It is what the previous struct bpf_tcp_ops returned, any int */
		if (prog_type == BPF_PROG_TYPE_STRUCT_OPS)
			break;

		if (prog_type == BPF_PROG_TYPE_LSM &&
		    env->prog->expected_attach_type == BPF_LSM_CGROUP) {
			if (!env->prog->aux->attach_func_proto->type)
				break;
			bpf_lsm_get_retval_range(env->prog, &range);
		} else {
			range.minval = -MAX_ERRNO;
			range.maxval = 0;
		}

		reg_set_srange64(ret_reg, range.minval, range.maxval);
		reg_set_srange32(ret_reg, range.minval, range.maxval);
		reg_bounds_sync(ret_reg);
		break;
	}

	return reg_bounds_sanity_check(env, ret_reg, "retval");
}

/*
 * The call is rewritten with @num and @meta. One call has one rewrite:
 *
 *   if (...) p = type1; else p = type2;
 *   bpf_obj_drop(p);                      <- the check fails if the special fields differ
 */
static int record_call_fixup(struct bpf_verifier_env *env, u64 num, struct btf_struct_meta *meta)
{
	struct bpf_insn_aux_data *aux = cur_aux(env);
	struct btf_struct_meta *first = aux->kptr_struct_meta;

	if (!aux->call_recorded) {
		aux->call_recorded = true;
		aux->call_num = num;
		aux->kptr_struct_meta = meta;
		return 0;
	}
	if (aux->call_num == num &&
	    btf_record_equal(first ? first->record : NULL, meta ? meta->record : NULL))
		return 0;
	bpf_diag_program_structure(
		env, env->insn_idx, "one call for two types",
		"Use one call for each type. "
		"If the call is in a static function, inline that function. "
		"If a compiler merged two calls, mark the callee with __attribute__((nomerge)).",
		"This call gets objects with different sizes, special fields or offsets, "
		"or two kinds of percpu pointers.");
	return fixups_differ(env, "same call cannot be used with different types");
}

static int
record_func_map(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
		int func_id, int insn_idx)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[insn_idx];
	struct bpf_map *map = meta->map.ptr;
	bool other;

	if (func_id != BPF_FUNC_tail_call &&
	    func_id != BPF_FUNC_map_lookup_elem &&
	    func_id != BPF_FUNC_map_update_elem &&
	    func_id != BPF_FUNC_map_delete_elem &&
	    func_id != BPF_FUNC_map_push_elem &&
	    func_id != BPF_FUNC_map_pop_elem &&
	    func_id != BPF_FUNC_map_peek_elem &&
	    func_id != BPF_FUNC_for_each_map_elem &&
	    func_id != BPF_FUNC_redirect_map &&
	    func_id != BPF_FUNC_map_lookup_percpu_elem)
		return 0;

	if (map == NULL) {
		verifier_bug(env, "expected map for helper call");
		return -EFAULT;
	}

	/* In case of read-only, some additional restrictions
	 * need to be applied in order to prevent altering the
	 * state of the map from program side.
	 */
	if ((map->map_flags & BPF_F_RDONLY_PROG) &&
	    (func_id == BPF_FUNC_map_delete_elem ||
	     func_id == BPF_FUNC_map_update_elem ||
	     func_id == BPF_FUNC_map_push_elem ||
	     func_id == BPF_FUNC_map_pop_elem)) {
		verbose(env, "write into map forbidden\n");
		return -EACCES;
	}

	other = aux->map_ptr_state.map_ptr && aux->map_ptr_state.map_ptr != map;
	/* the index is masked for one map */
	if (func_id == BPF_FUNC_tail_call && other &&
	    (bpf_map_ptr_unpriv(aux) || !map->bypass_spec_v1))
		return fixups_differ(env, "tail_call abusing map_ptr");
	if (other || !aux->map_ptr_state.map_ptr)
		bpf_map_ptr_store(aux, map, !map->bypass_spec_v1, other);
	return 0;
}

static int
record_func_key(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
		int func_id, int insn_idx)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[insn_idx];
	struct bpf_reg_state *reg;
	struct bpf_map *map = meta->map.ptr;
	u64 val, max;

	if (func_id != BPF_FUNC_tail_call)
		return 0;
	if (!map || map->map_type != BPF_MAP_TYPE_PROG_ARRAY) {
		verbose(env, "expected prog array map for tail call");
		return -EINVAL;
	}

	reg = reg_state(env, BPF_REG_3);
	val = reg->var_off.value;
	max = map->max_entries;

	if (!(is_reg_const(reg, false) && val < max)) {
		bpf_map_key_store(aux, BPF_MAP_KEY_POISON);
		return 0;
	}

	if (bpf_map_key_unseen(aux))
		bpf_map_key_store(aux, val);
	else if (!bpf_map_key_poisoned(aux) &&
		  bpf_map_key_immediate(aux) != val)
		bpf_map_key_store(aux, BPF_MAP_KEY_POISON);
	return 0;
}

static bool st_ops_returns_ptr(const struct bpf_prog *prog)
{
	const struct bpf_prog_aux *aux = prog->aux;

	return prog->type == BPF_PROG_TYPE_STRUCT_OPS &&
	       btf_type_resolve_ptr(aux->attach_btf, aux->attach_func_proto->type, NULL);
}

/* What leaves frame 0 gets to the caller of the program */
static bool returns_to_kernel(const struct bpf_verifier_env *env)
{
	const struct bpf_func_state *frame = env->cur_state->frame[0];

	return bpf_subprog_is_main(env, frame->subprogno) || frame->in_exception_callback_fn;
}

static int check_reference_leak(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_reg_state *reg = reg_state(env, BPF_REG_0);
	bool refs_lingering = false;
	int i;

	if (cur_func(env)->frameno)
		return 0;

	for (i = 0; i < state->acquired_refs; i++) {
		if (state->refs[i].type != REF_TYPE_PTR)
			continue;
		/* Allow struct_ops programs to return a referenced kptr back to
		 * kernel. Type checks are performed later in check_return_code.
		 */
		if (reg->id == state->refs[i].id &&
		    env->prog->insnsi[env->insn_idx].code == (BPF_JMP | BPF_EXIT) &&
		    st_ops_returns_ptr(env->prog) && returns_to_kernel(env))
			continue;
		verbose(env, "Unreleased reference id=%d alloc_insn=%d\n",
			state->refs[i].id, state->refs[i].insn_idx);
		bpf_diag_leak(env, &state->refs[i], env->insn_idx);
		refs_lingering = true;
	}
	return refs_lingering ? -EINVAL : 0;
}

static int check_resource_leak(struct bpf_verifier_env *env, bool check_lock, const char *prefix)
{
	int err;

	if (check_lock && env->cur_state->active_locks) {
		verbose(env, "%s cannot be used inside bpf_spin_lock-ed region\n", prefix);
		bpf_diag_ctx_active(env, env->insn_idx, prefix, BPF_DIAG_CONTEXT_LOCK,
				    "Release the BPF spin lock before this operation on every path.");
		return -EINVAL;
	}

	err = check_reference_leak(env);
	if (err) {
		verbose(env, "%s would lead to reference leak\n", prefix);
		return err;
	}

	if (check_lock && env->cur_state->active_irq_id) {
		verbose(env, "%s cannot be used inside bpf_local_irq_save-ed region\n", prefix);
		bpf_diag_ctx_active(env, env->insn_idx, prefix, BPF_DIAG_CONTEXT_IRQ,
				    "Restore the saved IRQ state before this operation on every path.");
		return -EINVAL;
	}

	if (check_lock && env->cur_state->active_rcu_locks) {
		verbose(env, "%s cannot be used inside bpf_rcu_read_lock-ed region\n", prefix);
		bpf_diag_ctx_active(env, env->insn_idx, prefix, BPF_DIAG_CONTEXT_RCU,
				    "Call bpf_rcu_read_unlock() before this operation on every path.");
		return -EINVAL;
	}

	if (check_lock && env->cur_state->active_preempt_locks) {
		verbose(env, "%s cannot be used inside bpf_preempt_disable-ed region\n", prefix);
		bpf_diag_ctx_active(
			env, env->insn_idx, prefix, BPF_DIAG_CONTEXT_PREEMPT,
			"Call bpf_preempt_enable() before this operation on every path.");
		return -EINVAL;
	}

	return 0;
}

static int check_bpf_snprintf_call(struct bpf_verifier_env *env,
				   struct bpf_reg_state *regs)
{
	struct bpf_reg_state *fmt_reg = &regs[BPF_REG_3];
	struct bpf_reg_state *data_len_reg = &regs[BPF_REG_5];
	struct bpf_map *fmt_map = fmt_reg->map_ptr;
	struct bpf_bprintf_data data = {};
	int err, fmt_map_off, num_args;
	u64 fmt_addr;
	char *fmt;

	/* data must be an array of u64 */
	if (data_len_reg->var_off.value % 8)
		return -EINVAL;
	num_args = data_len_reg->var_off.value / 8;

	if (!tnum_is_const(fmt_reg->var_off)) {
		verbose(env, "R3 is not a constant address\n");
		return -EACCES;
	}

	/* fmt being ARG_PTR_TO_CONST_STR guarantees that map_direct_value_addr is set */
	fmt_map_off = fmt_reg->var_off.value;
	err = fmt_map->ops->map_direct_value_addr(fmt_map, &fmt_addr,
						  fmt_map_off);
	if (err) {
		verbose(env, "failed to retrieve map value address\n");
		return -EFAULT;
	}
	fmt = (char *)(long)fmt_addr + fmt_map_off;

	/* We are also guaranteed that fmt+fmt_map_off is NULL terminated, we
	 * can focus on validating the format specifiers.
	 */
	err = bpf_bprintf_prepare(fmt, UINT_MAX, NULL, num_args, &data);
	if (err < 0)
		verbose(env, "Invalid format string\n");

	return err;
}

static int check_get_func_ip(struct bpf_verifier_env *env)
{
	enum bpf_prog_type type = resolve_prog_type(env->prog);
	int func_id = BPF_FUNC_get_func_ip;

	if (type == BPF_PROG_TYPE_TRACING) {
		if (!bpf_prog_has_trampoline(env->prog)) {
			verbose(env, "func %s#%d supported only for fentry/fexit/fsession/fmod_ret programs\n",
				func_id_name(func_id), func_id);
			return -ENOTSUPP;
		}
		return 0;
	} else if (type == BPF_PROG_TYPE_KPROBE) {
		return 0;
	}

	verbose(env, "func %s#%d not supported for program type %d\n",
		func_id_name(func_id), func_id, type);
	return -ENOTSUPP;
}

static struct bpf_insn_aux_data *cur_aux(const struct bpf_verifier_env *env)
{
	return &env->insn_aux_data[env->insn_idx];
}

/* An insn has one fixup for all states. The state that was here first can be wrong too. */
static int fixups_differ(struct bpf_verifier_env *env, const char *msg)
{
	verbose(env, "%s\n", msg);
	bpf_note_fixups_differ(env);
	return -EINVAL;
}

static bool loop_flag_is_zero(struct bpf_verifier_env *env)
{
	return bpf_register_is_null(reg_state(env, BPF_REG_4));
}

static void update_loop_inline_state(struct bpf_verifier_env *env, u32 subprogno)
{
	struct bpf_loop_inline_state *state = &cur_aux(env)->loop_inline_state;

	if (!state->initialized) {
		state->initialized = 1;
		state->fit_for_inline = loop_flag_is_zero(env);
		state->callback_subprogno = subprogno;
		return;
	}

	if (!state->fit_for_inline)
		return;

	state->fit_for_inline = (loop_flag_is_zero(env) &&
				 state->callback_subprogno == subprogno);
}

/* Returns whether or not the given map can potentially elide
 * lookup return value nullness check. This is possible if the largest
 * value of the key is statically known.
 */
static bool can_elide_value_nullness(const struct bpf_map *map)
{
	if (map->map_flags & BPF_F_INNER_MAP)
		return false;

	switch (map->map_type) {
	case BPF_MAP_TYPE_ARRAY:
	case BPF_MAP_TYPE_PERCPU_ARRAY:
		return true;
	default:
		return false;
	}
}

int bpf_get_helper_proto(struct bpf_verifier_env *env, int func_id,
			 const struct bpf_func_proto **ptr)
{
	if (func_id < 0 || func_id >= __BPF_FUNC_MAX_ID)
		return -ERANGE;

	if (!env->ops->get_func_proto)
		return -EINVAL;

	/* An insn has one proto: that of the first main prog, see enter_main() */
	*ptr = env->ops->get_func_proto(func_id, env->cur_main ? env->mains[env->cur_main].prog :
						 env->prog);
	return *ptr && (*ptr)->func ? 0 : -EINVAL;
}

/* Is any frame on the current path a callback that runs under RCU? */
static bool in_rcu_callback(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *state = env->cur_state;
	int i;

	for (i = 0; i <= state->curframe; i++)
		if (state->frame[i]->in_rcu_callback_fn)
			return true;
	return false;
}

/* Check if we're in a sleepable context. */
static inline bool in_sleepable_context(struct bpf_verifier_env *env)
{
	return !in_rcu_cs(env) && !in_rcu_callback(env);
}

static const char *non_sleepable_context_description(struct bpf_verifier_env *env)
{
	if (in_sleepable(env)) {
		if (env->cur_state->active_rcu_locks)
			return "rcu_read_lock region";
		if (env->cur_state->active_preempt_locks)
			return "non-preemptible region";
		if (env->cur_state->active_irq_id)
			return "IRQ-disabled region";
		if (env->cur_state->active_locks)
			return "lock region";
		return "callback running under rcu_read_lock";
	}
	return "non-sleepable prog";
}

static int release_reg(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
		       bool convert_rcu, bool release_dynptr)
{
	int err = -EINVAL;

	if (bpf_register_is_null(reg))
		return 0;

	if (release_dynptr)
		err = unmark_stack_slots_dynptr(env, reg);
	else if (convert_rcu)
		err = ref_convert_alloc_rcu_protected(env, reg->id);
	else if (reg_is_referenced(env, reg))
		err = release_reference(env, reg->id);

	return err;
}

static int check_helper_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
			     int *insn_idx_p)
{
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);
	bool returns_cpu_specific_alloc_ptr = false;
	const struct bpf_func_proto *fn = NULL;
	enum bpf_return_type ret_type;
	enum bpf_type_flag ret_flag;
	struct bpf_reg_state *regs, unwound_r0;
	struct bpf_call_arg_meta meta;
	const char *operation;
	int insn_idx = *insn_idx_p;
	bool changes_data;
	int i, err, func_id;

	/* find function prototype */
	func_id = insn->imm;
	err = bpf_get_helper_proto(env, insn->imm, &fn);
	if (err == -ERANGE) {
		verbose(env, "invalid func %s#%d\n", func_id_name(func_id), func_id);
		return -EINVAL;
	}

	if (!err && env->cur_main && fn != env->ops->get_func_proto(func_id, env->prog))
		err = -EINVAL;
	if (err) {
		verbose(env, "program of this type cannot use helper %s#%d\n",
			func_id_name(func_id), func_id);
		operation = bpf_diag_fmt(env, "helper %s#%d", func_id_name(func_id), func_id);
		bpf_diag_policy(
			env, insn_idx, operation, "this program type does not allow the helper",
			"Use a helper allowed for this program type, or move the logic to a compatible program type.");
		return err;
	}

	/* eBPF programs must be GPL compatible to use GPL-ed functions */
	if (!env->prog->gpl_compatible && fn->gpl_only) {
		verbose(env, "cannot call GPL-restricted function from non-GPL compatible program\n");
		operation = bpf_diag_fmt(env, "helper %s#%d", func_id_name(func_id), func_id);
		bpf_diag_policy(
			env, insn_idx, operation,
			"this helper is restricted to GPL-compatible programs",
			"Use a GPL-compatible license, or replace the helper with one that is available to non-GPL programs.");
		return -EINVAL;
	}

	if (fn->allowed && !fn->allowed(env->prog)) {
		verbose(env, "helper call is not allowed in probe\n");
		operation = bpf_diag_fmt(env, "helper %s#%d", func_id_name(func_id), func_id);
		bpf_diag_policy(
			env, insn_idx, operation,
			"the helper-specific policy callback rejected this program",
			"Use the helper only from an allowed attach point or program configuration.");
		return -EINVAL;
	}

	/* With LD_ABS/IND some JITs save/restore skb from r1. */
	changes_data = bpf_helper_changes_pkt_data(func_id);
	if (changes_data && fn->arg1_type != ARG_PTR_TO_CTX) {
		verifier_bug(env, "func %s#%d: r1 != ctx", func_id_name(func_id), func_id);
		return -EFAULT;
	}

	memset(&meta, 0, sizeof(meta));

	err = check_func_proto(env, fn, &meta);
	if (err) {
		verifier_bug(env, "incorrect func proto %s#%d", func_id_name(func_id), func_id);
		return err;
	}

	if (fn->might_sleep && !in_sleepable_context(env)) {
		const char *suggestion;

		verbose(env, "sleepable helper %s#%d in %s\n", func_id_name(func_id), func_id,
			non_sleepable_context_description(env));
		if (in_sleepable(env))
			suggestion = "Move the helper call outside the critical section, or use a non-sleepable helper.";
		else
			suggestion = "Mark the program sleepable if the program type allows it, or use a non-sleepable helper.";
		operation = bpf_diag_fmt(env, "sleepable helper %s#%d",
					 func_id_name(func_id), func_id);
		bpf_diag_ctx_forbidden(env, insn_idx, operation, suggestion);
		return -EINVAL;
	}

	/* Track non-sleepable context for helpers. */
	if (!in_sleepable_context(env))
		env->insn_aux_data[insn_idx].non_sleepable = true;

	meta.func_id = func_id;
	meta.func_name = func_id_name(func_id);
	meta.fn = fn;
	err = check_func_args(env, &meta, insn_idx);
	if (err)
		return err;

	/* A per-CPU value stays the run's own only while no other run starts on the CPU */
	if (meta.map.ptr && bpf_map_is_percpu_map(meta.map.ptr->map_type))
		env->prog->percpu_state = true;

	err = record_func_map(env, &meta, func_id, insn_idx);
	if (err)
		return err;

	err = record_func_key(env, &meta, func_id, insn_idx);
	if (err)
		return err;

	regs = cur_regs(env);

	err = mark_raw_stack(env, &meta, insn_idx);
	if (err)
		return err;

	if (insn_has_cb_pad(insn)) {
		err = check_cb_pad(env, (unsigned long)fn->func, func_id_name(func_id));
		if (err)
			return err;
	}

	if (meta.release_regno) {
		struct bpf_reg_state *reg = &regs[meta.release_regno];
		bool convert_rcu = (func_id == BPF_FUNC_kptr_xchg) && in_rcu_cs(env) &&
				   (reg->type & MEM_ALLOC) && (reg->type & MEM_PERCPU);

		err = release_reg(env, reg, convert_rcu, !!meta.dynptr.id);
		if (err)
			return err;
	}

	switch (func_id) {
	case BPF_FUNC_tail_call:
		/* The target runs without a recursion check of its own */
		env->prog->percpu_state = true;
		err = check_resource_leak(env, true, "tail_call");
		if (err)
			return err;
		break;
	case BPF_FUNC_get_smp_processor_id:
		/* The CPU id often indexes per-CPU slots that the program keeps itself */
		env->prog->percpu_state = true;
		break;
	case BPF_FUNC_get_local_storage:
		/* check that flags argument in get_local_storage(map, flags) is 0,
		 * this is required because get_local_storage() can't return an error.
		 */
		if (!bpf_register_is_null(&regs[BPF_REG_2])) {
			verbose(env, "get_local_storage() doesn't support non-zero flags\n");
			return -EINVAL;
		}
		break;
	case BPF_FUNC_for_each_map_elem:
		/* The helper calls the op of the map, which calls the callback: check the op. */
		err = BPF_HAS_CB_PADS ?
		      check_cb_pad(env, (unsigned long)meta.map.ptr->ops->map_for_each_callback,
				   "map_for_each_callback()") : 0;
		err = err ?: push_callback_call(env, insn, insn_idx, meta.subprogno,
						set_map_elem_callback_state);
		break;
	case BPF_FUNC_timer_set_callback:
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_timer_callback_state);
		break;
	case BPF_FUNC_find_vma:
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_find_vma_callback_state);
		break;
	case BPF_FUNC_snprintf:
		err = check_bpf_snprintf_call(env, regs);
		break;
	case BPF_FUNC_loop:
		update_loop_inline_state(env, meta.subprogno);
		if (cur_func(env)->callback_depth < reg_umax(&regs[BPF_REG_1])) {
			err = push_callback_call(env, insn, insn_idx, meta.subprogno,
						 set_loop_callback_state);
		} else {
			leave_callback(cur_func(env));
			if (env->log.level & BPF_LOG_LEVEL2)
				verbose(env, "frame%d bpf_loop iteration limit reached\n",
					env->cur_state->curframe);
		}
		break;
	case BPF_FUNC_dynptr_from_mem:
		/* no insn invalidates such memory while the dynptr is alive */
		if (regs[BPF_REG_1].type != PTR_TO_MAP_VALUE &&
		    (regs[BPF_REG_1].type != PTR_TO_MEM ||
		     reg_lifetime_id(env, &regs[BPF_REG_1]))) {
			verbose(env, "Unsupported reg type %s for bpf_dynptr_from_mem data\n",
				reg_type_str(env, regs[BPF_REG_1].type));
			return -EACCES;
		}
		break;
	case BPF_FUNC_set_retval:
	{
		struct bpf_retval_range range = {
			.minval = -MAX_ERRNO,
			.maxval = 0,
			.return_32bit = true
		};
		struct bpf_reg_state *r1 = &regs[BPF_REG_1];

		if (r1->type != SCALAR_VALUE) {
			verbose(env, "R1 is not a scalar\n");
			return -EINVAL;
		}

		/* CGROUP_GETSOCKOPT is allowed to return arbitrary value */
		if (prog_type == BPF_PROG_TYPE_CGROUP_SOCKOPT &&
		    env->prog->expected_attach_type == BPF_CGROUP_GETSOCKOPT)
			break;

		if (prog_type == BPF_PROG_TYPE_LSM &&
		    env->prog->expected_attach_type == BPF_LSM_CGROUP) {
			if (!env->prog->aux->attach_func_proto->type) {
				/* Make sure programs that attach to void
				 * hooks don't try to modify return value.
				 */
				verbose(env, "BPF_LSM_CGROUP that attach to void LSM hooks can't modify return value!\n");
				return -EINVAL;
			}
			bpf_lsm_get_retval_range(env->prog, &range);
		}

		if (!retval_range_within(range, r1)) {
			verbose_invalid_scalar(env, r1, range, "At bpf_set_retval", "R1");
			return -EINVAL;
		}

		break;
	}
	case BPF_FUNC_dynptr_write:
	{
		enum bpf_dynptr_type dynptr_type = meta.dynptr.type;

		if (dynptr_type == BPF_DYNPTR_TYPE_INVALID)
			return -EFAULT;

		if (dynptr_write_changes_pkt_data(dynptr_type))
			/* this will trigger clear_all_pkt_pointers(), which will
			 * invalidate all dynptr slices associated with the skb
			 */
			changes_data = true;

		break;
	}
	case BPF_FUNC_override_return:
		/* see bpf_check_tail_call() */
		for (i = 0; i < env->used_map_cnt; i++) {
			if (!map_type_contains_progs(env->used_maps[i]))
				continue;
			verbose(env, "bpf_override_return() and a map of programs are used\n");
			return -EINVAL;
		}
		break;
	case BPF_FUNC_per_cpu_ptr:
	case BPF_FUNC_this_cpu_ptr:
	{
		struct bpf_reg_state *reg = &regs[BPF_REG_1];
		const struct btf_type *type;

		env->prog->percpu_state = true;

		if (reg->type & MEM_RCU) {
			type = btf_type_by_id(reg->btf, reg->btf_id);
			if (!type || !btf_type_is_struct(type)) {
				verbose(env, "Helper has invalid btf/btf_id in R1\n");
				return -EFAULT;
			}
			returns_cpu_specific_alloc_ptr = true;
		}
		err = record_call_fixup(env, returns_cpu_specific_alloc_ptr, NULL);
		break;
	}
	case BPF_FUNC_user_ringbuf_drain:
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_user_ringbuf_callback_state);
		break;
	}

	if (err)
		return err;

	/* reset caller saved regs */
	bpf_diag_record_caller_saved(env, regs);
	/* The callback unwound: the helper leaves with the R0 of the callback, so keep R0. */
	if (env->cur_state->unwound)
		unwound_r0 = regs[BPF_REG_0];
	else
		bpf_diag_mod_begin(env, &regs[BPF_REG_0], NULL, BPF_DIAG_MOD_WRITE);
	for (i = 0; i < CALLER_SAVED_REGS; i++) {
		bpf_mark_reg_not_init(env, &regs[caller_saved[i]]);
		check_reg_arg(env, caller_saved[i], DST_OP_NO_MARK);
	}
	invalidate_outgoing_stack_args(env, cur_func(env));
	if (env->cur_state->unwound) {
		regs[BPF_REG_0] = unwound_r0;
		goto unwound;
	}

	/* update return register (already marked as written above) */
	ret_type = fn->ret_type;
	ret_flag = type_flag(ret_type);

	switch (base_type(ret_type)) {
	case RET_INTEGER:
		/* sets type to SCALAR_VALUE */
		mark_reg_unknown(env, regs, BPF_REG_0);
		break;
	case RET_VOID:
		regs[BPF_REG_0].type = NOT_INIT;
		break;
	case RET_PTR_TO_MAP_VALUE:
		/* There is no offset yet applied, variable or fixed */
		mark_reg_known_zero(env, regs, BPF_REG_0);
		/* remember map_ptr, so that check_map_access()
		 * can check 'value_size' boundary of memory access
		 * to map element returned from bpf_map_lookup_elem()
		 */
		if (meta.map.ptr == NULL) {
			verifier_bug(env, "unexpected null map_ptr");
			return -EFAULT;
		}

		if (func_id == BPF_FUNC_map_lookup_elem &&
		    can_elide_value_nullness(meta.map.ptr) &&
		    meta.max_map_key < meta.map.ptr->max_entries)
			ret_flag &= ~PTR_MAYBE_NULL;

		regs[BPF_REG_0].map_ptr = meta.map.ptr;
		regs[BPF_REG_0].map_uid = meta.map.uid;
		regs[BPF_REG_0].type = PTR_TO_MAP_VALUE | ret_flag;
		if (type_may_be_null(ret_flag) ||
		    btf_record_has_field(meta.map.ptr->record, BPF_SPIN_LOCK | BPF_RES_SPIN_LOCK)) {
			regs[BPF_REG_0].id = bpf_new_id(env);
		}
		/* requires regs[BPF_REG_0].id to be set because of the map-in-map case */
		refine_map_lookup_value(&regs[BPF_REG_0]);
		break;
	case RET_PTR_TO_SOCKET:
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_SOCKET | ret_flag;
		break;
	case RET_PTR_TO_SOCK_COMMON:
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_SOCK_COMMON | ret_flag;
		break;
	case RET_PTR_TO_TCP_SOCK:
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_TCP_SOCK | ret_flag;
		break;
	case RET_PTR_TO_MEM:
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_MEM | ret_flag;
		regs[BPF_REG_0].mem_size = meta.ret_mem.size;
		break;
	case RET_PTR_TO_MEM_OR_BTF_ID:
	{
		const struct btf_type *t;

		mark_reg_known_zero(env, regs, BPF_REG_0);
		t = btf_type_skip_modifiers(meta.ret_btf, meta.ret_btf_id, NULL);
		if (!btf_type_is_struct(t)) {
			u32 tsize;
			const struct btf_type *ret;
			const char *tname;

			/* resolve the type size of ksym. */
			ret = btf_resolve_size(meta.ret_btf, t, &tsize);
			if (IS_ERR(ret)) {
				tname = btf_name_by_offset(meta.ret_btf, t->name_off);
				verbose(env, "unable to resolve the size of type '%s': %ld\n",
					tname, PTR_ERR(ret));
				return -EINVAL;
			}
			regs[BPF_REG_0].type = PTR_TO_MEM | ret_flag;
			regs[BPF_REG_0].mem_size = tsize;
		} else {
			if (returns_cpu_specific_alloc_ptr) {
				regs[BPF_REG_0].type = PTR_TO_BTF_ID | MEM_ALLOC | MEM_RCU;
			} else {
				/* MEM_RDONLY may be carried from ret_flag, but it
				 * doesn't apply on PTR_TO_BTF_ID. Fold it, otherwise
				 * it will confuse the check of PTR_TO_BTF_ID in
				 * check_mem_access().
				 */
				ret_flag &= ~MEM_RDONLY;
				regs[BPF_REG_0].type = PTR_TO_BTF_ID | ret_flag;
			}

			regs[BPF_REG_0].btf = meta.ret_btf;
			regs[BPF_REG_0].btf_id = meta.ret_btf_id;
		}
		break;
	}
	case RET_PTR_TO_BTF_ID:
	{
		struct btf *ret_btf;
		int ret_btf_id;

		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_BTF_ID | ret_flag;
		if (func_id == BPF_FUNC_kptr_xchg) {
			ret_btf = meta.kptr_field->kptr.btf;
			ret_btf_id = meta.kptr_field->kptr.btf_id;
			if (!btf_is_kernel(ret_btf)) {
				regs[BPF_REG_0].type |= MEM_ALLOC;
				if (meta.kptr_field->type == BPF_KPTR_PERCPU)
					regs[BPF_REG_0].type |= MEM_PERCPU;
			}
		} else {
			if (fn->ret_btf_id == BPF_PTR_POISON) {
				verifier_bug(env, "func %s has non-overwritten BPF_PTR_POISON return type",
					     func_id_name(func_id));
				return -EFAULT;
			}
			ret_btf = btf_vmlinux;
			ret_btf_id = *fn->ret_btf_id;
		}
		if (ret_btf_id == 0) {
			verbose(env, "invalid return type %u of func %s#%d\n",
				base_type(ret_type), func_id_name(func_id),
				func_id);
			return -EINVAL;
		}
		regs[BPF_REG_0].btf = ret_btf;
		regs[BPF_REG_0].btf_id = ret_btf_id;
		break;
	}
	default:
		verbose(env, "unknown return type %u of func %s#%d\n",
			base_type(ret_type), func_id_name(func_id), func_id);
		return -EINVAL;
	}

	if (type_may_be_null(regs[BPF_REG_0].type) && !regs[BPF_REG_0].id)
		regs[BPF_REG_0].id = bpf_new_id(env);

	if (is_ptr_cast_function(func_id) &&
	    find_reference_state(env->cur_state, meta.ref_obj.id)) {
		struct bpf_verifier_state *branch;
		struct bpf_reg_state *r0;

		err = validate_ref_obj(env, &meta.ref_obj);
		if (err)
			return err;

		bpf_diag_mod_end(env);

		/*
		 * In order for a release of any of the original or cast pointers
		 * to invalidate all other pointers, reuse the same reference id for
		 * the cast result.
		 * This reference id can't be used for nullness propagation,
		 * as cast might return NULL for a non-NULL input.
		 * Hence, explore the NULL case as a separate branch.
		 */
		branch = push_stack(env, env->insn_idx + 1, env->insn_idx, false);
		if (IS_ERR(branch))
			return PTR_ERR(branch);

		r0 = &branch->frame[branch->curframe]->regs[BPF_REG_0];
		__mark_reg_known_zero(r0);
		r0->type = SCALAR_VALUE;

		bpf_diag_mod_begin(env, &regs[BPF_REG_0], NULL, BPF_DIAG_MOD_WRITE);
		regs[BPF_REG_0].type &= ~PTR_MAYBE_NULL;
		regs[BPF_REG_0].id = meta.ref_obj.id;
	} else if (is_acquire_function(func_id, meta.map.ptr)) {
		int id = acquire_reference(env, insn_idx, 0);

		if (id < 0)
			return id;

		regs[BPF_REG_0].id = id;
		bpf_pad_note_acquire(env, &regs[BPF_REG_0]);
	}

	if (func_id == BPF_FUNC_dynptr_data)
		regs[BPF_REG_0].parent_id = meta.dynptr.id;

	err = do_refine_retval_range(env, regs, fn->ret_type, func_id, &meta);
	if (err)
		return err;

	bpf_diag_mod_end(env);
unwound:
	err = check_map_func_compatibility(env, meta.map.ptr, func_id);
	if (err)
		return err;

	if ((func_id == BPF_FUNC_get_stack ||
	     func_id == BPF_FUNC_get_task_stack) &&
	    !env->prog->has_callchain_buf) {
		const char *err_str;

#ifdef CONFIG_PERF_EVENTS
		err = get_callchain_buffers(sysctl_perf_event_max_stack);
		err_str = "cannot get callchain buffer for func %s#%d\n";
#else
		err = -ENOTSUPP;
		err_str = "func %s#%d not supported without CONFIG_PERF_EVENTS\n";
#endif
		if (err) {
			verbose(env, err_str, func_id_name(func_id), func_id);
			return err;
		}

		env->prog->has_callchain_buf = true;
	}

	if (func_id == BPF_FUNC_get_stackid || func_id == BPF_FUNC_get_stack)
		env->prog->call_get_stack = true;

	if (func_id == BPF_FUNC_get_func_ip) {
		if (check_get_func_ip(env))
			return -ENOTSUPP;
		env->prog->call_get_func_ip = true;
	}

	/* a call that only a speculative state reaches is dead code */
	if (func_id == BPF_FUNC_override_return && !env->cur_state->speculative)
		env->prog->kprobe_override = 1;

	if (func_id == BPF_FUNC_tail_call && !env->cur_state->speculative) {
		/* the other program can access all of it */
		if (env->prog->expected_attach_type == BPF_TRACE_ITER)
			env->prog->aux->max_rdonly_access =
				env->prog->aux->max_rdwr_access = U32_MAX;
		if (env->prog->type == BPF_PROG_TYPE_RAW_TRACEPOINT_WRITABLE)
			env->prog->aux->max_tp_access = U32_MAX;
	}

	if (func_id == BPF_FUNC_tail_call) {
		/*
		 * The program which a tail call jumps to returns for this one,
		 * and a program array does not check the values it may return.
		 */
		if (env->fmodret_retvals) {
			verbose(env, "tail calls are not allowed in fmod_ret programs with restricted return values\n");
			return -EINVAL;
		}
		/* It can return a reference. The caller of a subprog takes r0 for a scalar. */
		if (st_ops_returns_ptr(env->prog) &&
		    (env->cur_state->curframe || !returns_to_kernel(env))) {
			verbose(env, "tail_call in a subprog would lead to reference leak\n");
			return -EINVAL;
		}
		if (env->cur_state->curframe) {
			struct bpf_verifier_state *branch;

			/*
			 * A taken tail call is modeled as a return from the current
			 * frame. A callback frame cannot be left that way because
			 * prepare_func_exit() would apply its return contract to the
			 * unknown R0 synthesized below. Stack-depth validation rejects
			 * this construct anyway.
			 */
			if (cur_func(env)->in_callback_fn) {
				verbose(env, "cannot tail call within callback\n");
				return -EINVAL;
			}
			mark_reg_scratched(env, BPF_REG_0);
			branch = push_stack(env, env->insn_idx + 1, env->insn_idx, false);
			if (IS_ERR(branch))
				return PTR_ERR(branch);
			clear_all_pkt_pointers(env);
			mark_reg_unknown(env, regs, BPF_REG_0);
			err = prepare_func_exit(env, &env->insn_idx);
			if (err)
				return err;
			env->insn_idx--;
		} else {
			changes_data = false;
		}
	}

	if (changes_data)
		clear_all_pkt_pointers(env);
	return 0;
}

/*
 * Mark the register(s) holding a @size byte kfunc return value as unknown
 * scalars and return how many registers that took. Both halves of a register
 * pair are treated the same way.
 *
 * R0 is written in the diagnostic modification scope the caller opened before
 * the caller-saved scrub, since R0 gets no scrub record of its own and that
 * scope is what carries its pre-call value into the history. A scope tracks a
 * single register and does not nest, so close it before recording the rest of
 * the return value. A value that fits in R0 leaves the caller's scope open for
 * the caller to close, so a later write to R0 still lands in it.
 */
static u32 mark_kfunc_ret_regs(struct bpf_verifier_env *env,
			       struct bpf_reg_state *regs, u32 size)
{
	u32 i, nregs = ret_regs_cnt(size);

	mark_reg_unknown(env, regs, ret_regs[0]);
	if (nregs == 1)
		return nregs;

	bpf_diag_mod_end(env);
	for (i = 1; i < nregs; i++) {
		bpf_diag_mod_begin(env, &regs[ret_regs[i]], NULL, BPF_DIAG_MOD_WRITE);
		mark_reg_unknown(env, regs, ret_regs[i]);
		bpf_diag_mod_end(env);
	}

	return nregs;
}

static bool is_kfunc_acquire(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_ACQUIRE;
}

static bool is_kfunc_release(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_RELEASE;
}

static bool is_kfunc_destructive(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_DESTRUCTIVE;
}

static bool is_kfunc_perfmon(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_PERFMON;
}

static bool is_kfunc_rcu(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_RCU;
}

static bool is_kfunc_rcu_protected(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_RCU_PROTECTED;
}

static bool is_kfunc_arg_mem_size(const struct btf *btf,
				  const struct btf_param *arg)
{
	const struct btf_type *t;

	t = btf_type_skip_modifiers(btf, arg->type, NULL);
	if (!btf_type_is_scalar(t))
		return false;

	return btf_param_match_suffix(btf, arg, "__sz");
}

static bool is_kfunc_arg_const_mem_size(const struct btf *btf,
					const struct btf_param *arg)
{
	const struct btf_type *t;

	t = btf_type_skip_modifiers(btf, arg->type, NULL);
	if (!btf_type_is_scalar(t))
		return false;

	return btf_param_match_suffix(btf, arg, "__szk");
}

/* A kfunc only reads through 'const T *arg'. The compiler enforces it. */
static enum bpf_type_flag kfunc_arg_mem_flag(const struct btf *btf,
					     const struct btf_param *arg)
{
	const struct btf_type *t = btf_type_skip_modifiers(btf, arg->type, NULL);
	u32 id, ref_id;

	btf_type_skip_modifiers(btf, t->type, &ref_id);
	for (id = t->type; id != ref_id; id = t->type) {
		t = btf_type_by_id(btf, id);
		if (btf_kind(t) == BTF_KIND_CONST)
			return MEM_RDONLY;
	}
	return MEM_WRITE;
}

static bool is_kfunc_arg_constant(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__k");
}

static bool is_kfunc_arg_ignore(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__ign");
}

static bool is_kfunc_arg_map(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__map");
}

static bool is_kfunc_arg_const_map(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__const_map");
}

static bool is_kfunc_arg_alloc_obj(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__alloc");
}

static bool is_kfunc_arg_uninit(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__uninit");
}

static bool is_kfunc_arg_refcounted_kptr(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__refcounted_kptr");
}

static bool is_kfunc_arg_nullable(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__nullable") ||
	       btf_param_match_suffix(btf, arg, "__arena");
}

static bool is_kfunc_arg_nonown_allowed(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__nonown_allowed");
}

static bool is_kfunc_arg_const_str(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__str");
}

static bool is_kfunc_arg_irq_flag(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__irq_flag");
}

static bool is_kfunc_arg_ctx_out(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__ctx_out");
}

static bool is_kfunc_arg_arena(const struct btf *btf, const struct btf_param *arg)
{
	return btf_param_match_suffix(btf, arg, "__arena__nullable") ||
	       btf_param_match_suffix(btf, arg, "__arena");
}

static bool is_kfunc_arg_scalar_with_name(const struct btf *btf,
					  const struct btf_param *arg,
					  const char *name)
{
	int len, target_len = strlen(name);
	const char *param_name;

	param_name = btf_name_by_offset(btf, arg->name_off);
	if (str_is_empty(param_name))
		return false;
	len = strlen(param_name);
	if (len != target_len)
		return false;
	if (strcmp(param_name, name))
		return false;

	return true;
}

enum {
	KF_ARG_DYNPTR_ID,
	KF_ARG_LIST_HEAD_ID,
	KF_ARG_LIST_NODE_ID,
	KF_ARG_RB_ROOT_ID,
	KF_ARG_RB_NODE_ID,
	KF_ARG_WORKQUEUE_ID,
	KF_ARG_RES_SPIN_LOCK_ID,
	KF_ARG_TASK_WORK_ID,
	KF_ARG_PROG_AUX_ID,
	KF_ARG_TIMER_ID,
	KF_ARG_RCU_HEAD_ID
};

BTF_ID_LIST(kf_arg_btf_ids)
BTF_ID(struct, bpf_dynptr)
BTF_ID(struct, bpf_list_head)
BTF_ID(struct, bpf_list_node)
BTF_ID(struct, bpf_rb_root)
BTF_ID(struct, bpf_rb_node)
BTF_ID(struct, bpf_wq)
BTF_ID(struct, bpf_res_spin_lock)
BTF_ID(struct, bpf_task_work)
BTF_ID(struct, bpf_prog_aux)
BTF_ID(struct, bpf_timer)
BTF_ID(struct, bpf_rcu_head)

static bool __is_kfunc_ptr_arg_type(const struct btf *btf,
				    const struct btf_param *arg, int type)
{
	const struct btf_type *t;
	u32 res_id;

	t = btf_type_skip_modifiers(btf, arg->type, NULL);
	if (!t)
		return false;
	if (!btf_type_is_ptr(t))
		return false;
	t = btf_type_skip_modifiers(btf, t->type, &res_id);
	if (!t)
		return false;
	return btf_types_are_same(btf, res_id, btf_vmlinux, kf_arg_btf_ids[type]);
}

static bool is_kfunc_arg_dynptr(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_DYNPTR_ID);
}

static bool is_kfunc_arg_list_head(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_LIST_HEAD_ID);
}

static bool is_kfunc_arg_list_node(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_LIST_NODE_ID);
}

static bool is_kfunc_arg_rbtree_root(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_RB_ROOT_ID);
}

static bool is_kfunc_arg_rbtree_node(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_RB_NODE_ID);
}

static bool is_kfunc_arg_timer(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_TIMER_ID);
}

static bool is_kfunc_arg_wq(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_WORKQUEUE_ID);
}

static bool is_kfunc_arg_task_work(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_TASK_WORK_ID);
}

static bool is_kfunc_arg_rcu_head(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_RCU_HEAD_ID);
}

static bool is_kfunc_arg_res_spin_lock(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_RES_SPIN_LOCK_ID);
}

static bool is_rbtree_node_type(const struct btf_type *t)
{
	return t == btf_type_by_id(btf_vmlinux, kf_arg_btf_ids[KF_ARG_RB_NODE_ID]);
}

static bool is_list_node_type(const struct btf_type *t)
{
	return t == btf_type_by_id(btf_vmlinux, kf_arg_btf_ids[KF_ARG_LIST_NODE_ID]);
}

static bool is_kfunc_arg_callback(struct bpf_verifier_env *env, const struct btf *btf,
				  const struct btf_param *arg)
{
	const struct btf_type *t;

	t = btf_type_resolve_func_ptr(btf, arg->type, NULL);
	if (!t)
		return false;

	return true;
}

static bool is_kfunc_arg_prog_aux(const struct btf *btf, const struct btf_param *arg)
{
	return __is_kfunc_ptr_arg_type(btf, arg, KF_ARG_PROG_AUX_ID);
}

/*
 * A kfunc with KF_IMPLICIT_ARGS has two prototypes in BTF:
 *   - the _impl prototype with full arg list (meta->func_proto)
 *   - the BPF API prototype w/o implicit args (func->type in BTF)
 * To determine whether an argument is implicit, we compare its position
 * against the number of arguments in the prototype w/o implicit args.
 */
static bool is_kfunc_arg_implicit(const struct bpf_call_arg_meta *meta, u32 arg_idx)
{
	const struct btf_type *func, *func_proto;
	u32 argn;

	if (!(meta->kfunc_flags & KF_IMPLICIT_ARGS))
		return false;

	func = btf_type_by_id(meta->btf, meta->func_id);
	func_proto = btf_type_by_id(meta->btf, func->type);
	argn = btf_type_vlen(func_proto);

	return argn <= arg_idx;
}

#define BTF_MEMBER_MAX_DEPTH	4
#define BTF_MEMBER_PATH_LEN	64

struct btf_member_path {
	const struct btf_member *member[BTF_MEMBER_MAX_DEPTH];
	bool in_array[BTF_MEMBER_MAX_DEPTH];
	const struct btf_type *bad_type;
	int depth;
	bool too_deep;
};

static bool btf_member_kind_allowed(const struct btf *btf, const struct btf_type *t,
				    u32 member_kinds)
{
	if ((member_kinds & BTF_MEMBER_SCALAR) && btf_type_is_scalar(t))
		return true;
	if ((member_kinds & BTF_MEMBER_ARENA_PTR) && btf_type_is_arena_ptr(btf, t))
		return true;
	return false;
}

/*
 * Returns true if every member of struct @t is of a kind listed in
 * @member_kinds, 4 levels of nesting allowed. An array member counts as its
 * element type.
 */
static bool btf_struct_member_walk(struct bpf_verifier_env *env, const struct btf *btf,
				   const struct btf_type *t, u32 member_kinds, int rec,
				   struct btf_member_path *path)
{
	const struct btf_type *member_type;
	const struct btf_member *member;
	bool in_array;
	u32 i;

	if (!btf_type_is_struct(t))
		return false;

	for_each_member(i, t, member) {
		const struct btf_array *array;

		in_array = false;
		member_type = btf_type_skip_modifiers(btf, member->type, NULL);
		/*
		 * Every element of an array is laid out in the value being
		 * returned, so an array counts as its element type however many
		 * dimensions deep that is.
		 */
		while (btf_type_is_array(member_type)) {
			array = btf_array(member_type);
			if (!array->nelems) {
				member_type = NULL;
				goto bad_member;
			}
			member_type = btf_type_skip_modifiers(btf, array->type, NULL);
			in_array = true;
		}
		if (btf_type_is_struct(member_type)) {
			if (rec >= BTF_MEMBER_MAX_DEPTH - 1) {
				verbose(env, "max struct nesting depth exceeded\n");
				if (path)
					path->too_deep = true;
				return false;
			}
			if (!btf_struct_member_walk(env, btf, member_type, member_kinds,
						    rec + 1, path))
				goto bad_path;
			continue;
		}
		if (!btf_member_kind_allowed(btf, member_type, member_kinds))
			goto bad_member;
	}
	return true;

bad_member:
	if (path) {
		path->depth = rec + 1;
		path->bad_type = member_type;
	}
bad_path:
	if (path && path->depth) {
		path->member[rec] = member;
		path->in_array[rec] = in_array;
	}
	return false;
}

bool btf_struct_is_composed_of(struct bpf_verifier_env *env,
			       const struct btf *btf,
			       const struct btf_type *t, u32 member_kinds)
{
	return btf_struct_member_walk(env, btf, t, member_kinds, 0, NULL);
}

static bool btf_type_is_scalar_struct(struct bpf_verifier_env *env,
				      const struct btf *btf,
				      const struct btf_type *t)
{
	return btf_struct_is_composed_of(env, btf, t, BTF_MEMBER_SCALAR);
}

static int resolve_func_arg_type(struct bpf_verifier_env *env,
				 struct bpf_reg_state *reg, u32 arg, argno_t argno,
				 struct bpf_call_arg_meta *meta,
				 enum bpf_arg_type *arg_type, u32 *arg_size)
{
	const struct btf_param *args;
	const struct btf_type *ref_t, *resolve_ret;
	const struct btf *btf;
	const char *ref_tname;
	u32 ref_id;

	if (base_type(*arg_type) == ARG_PTR_TO_MAP_VALUE)
		return resolve_map_arg_type(env, meta, arg_type);

	if (base_type(*arg_type) != ARG_PTR_TO_BTF_ID)
		return 0;

	/*
	 * A kfunc that releases an object, or that takes a reference to one,
	 * needs the object itself: memory of the program cannot stand in for it.
	 */
	if (!is_kfunc(meta) || arg_type_is_release(*arg_type) ||
	    is_kfunc_acquire(meta) ||
	    base_type(reg->type) == PTR_TO_BTF_ID ||
	    reg2btf_ids[base_type(reg->type)])
		return 0;

	args = btf_params(meta->func_proto);
	ref_id = *meta->fn->arg_btf_id[arg];
	btf = is_kfunc_arg_map(meta->btf, &args[arg]) ? btf_vmlinux : meta->btf;
	ref_t = btf_type_skip_modifiers(btf, ref_id, &ref_id);
	ref_tname = btf_name_by_offset(btf, ref_t->name_off);

	/*
	 * A kfunc that takes a projection type (ie. xdp_md) casts it to the
	 * underlying type. So memory of the program cannot stand in for it,
	 * even if the projection type holds only scalars. A struct without
	 * members (ie. iou_ctx) is a handle for an object of another type.
	 */
	if (btf_is_projection_type(ref_tname) ||
	    !btf_type_is_scalar_struct(env, btf, ref_t) ||
	    !btf_type_vlen(ref_t))
		return 0;

	resolve_ret = btf_resolve_size(btf, ref_t, arg_size);
	if (IS_ERR(resolve_ret)) {
		verbose(env, "%s reference type('%s %s') size cannot be determined: %ld\n",
			reg_arg_name(env, argno), btf_type_str(ref_t), ref_tname,
			PTR_ERR(resolve_ret));
		return -EINVAL;
	}
	*arg_type = ARG_PTR_TO_MEM | MEM_FIXED_SIZE |
		    kfunc_arg_mem_flag(meta->btf, &args[arg]) |
		    (*arg_type & (PTR_MAYBE_NULL | MEM_UNINIT));

	return 0;
}

static void btf_member_path_str(const struct btf *btf, const struct btf_member_path *path,
				char *buf, size_t buf_sz)
{
	size_t len = 0;
	int i;

	buf[0] = '\0';
	for (i = 0; i < path->depth; i++) {
		const char *name = btf_name_by_offset(btf, path->member[i]->name_off);

		/* An anonymous struct or union has no name to spell. */
		if (!name || !name[0])
			continue;
		len += scnprintf(buf + len, buf_sz - len, "%s%s", len ? "." : "", name);
		if (path->in_array[i])
			len += scnprintf(buf + len, buf_sz - len, "[]");
	}
}

enum special_kfunc_type {
	KF_bpf_obj_new_impl,
	KF_bpf_obj_new,
	KF_bpf_obj_drop_impl,
	KF_bpf_obj_drop,
	KF_bpf_refcount_acquire_impl,
	KF_bpf_refcount_acquire,
	KF_bpf_list_push_front_impl,
	KF_bpf_list_push_front,
	KF_bpf_list_push_back_impl,
	KF_bpf_list_push_back,
	KF_bpf_list_add,
	KF_bpf_list_pop_front,
	KF_bpf_list_pop_back,
	KF_bpf_list_del,
	KF_bpf_list_front,
	KF_bpf_list_back,
	KF_bpf_list_is_first,
	KF_bpf_list_is_last,
	KF_bpf_list_empty,
	KF_bpf_cast_to_kern_ctx,
	KF_bpf_rdonly_cast,
	KF_bpf_rcu_read_lock,
	KF_bpf_rcu_read_unlock,
	KF_bpf_rbtree_remove,
	KF_bpf_rbtree_add_impl,
	KF_bpf_rbtree_add,
	KF_bpf_rbtree_first,
	KF_bpf_rbtree_root,
	KF_bpf_rbtree_left,
	KF_bpf_rbtree_right,
	KF_bpf_dynptr_from_skb,
	KF_bpf_dynptr_from_xdp,
	KF_bpf_dynptr_from_skb_meta,
	KF_bpf_xdp_pull_data,
	KF_bpf_dynptr_slice,
	KF_bpf_dynptr_slice_rdwr,
	KF_bpf_dynptr_clone,
	KF_bpf_percpu_obj_new_impl,
	KF_bpf_percpu_obj_new,
	KF_bpf_percpu_obj_drop_impl,
	KF_bpf_percpu_obj_drop,
	KF_bpf_throw,
	KF_bpf_wq_set_callback,
	KF_bpf_preempt_disable,
	KF_bpf_preempt_enable,
	KF_bpf_iter_css_task_new,
	KF_bpf_session_cookie,
	KF_bpf_get_kmem_cache,
	KF_bpf_local_irq_save,
	KF_bpf_local_irq_restore,
	KF_bpf_iter_num_new,
	KF_bpf_iter_num_next,
	KF_bpf_iter_num_destroy,
	KF_bpf_set_dentry_xattr,
	KF_bpf_remove_dentry_xattr,
	KF_bpf_res_spin_lock,
	KF_bpf_res_spin_unlock,
	KF_bpf_res_spin_lock_irqsave,
	KF_bpf_res_spin_unlock_irqrestore,
	KF_bpf_dynptr_from_file,
	KF_bpf_dynptr_file_discard,
	KF___bpf_trap,
	KF_bpf_task_work_schedule_signal,
	KF_bpf_task_work_schedule_resume,
	KF_bpf_call_rcu,
	KF_bpf_call_rcu_tasks_trace,
	KF_bpf_arena_alloc_pages,
	KF_bpf_arena_free_pages,
	KF_bpf_session_is_return,
	KF_bpf_stream_print_stack,
};

BTF_ID_LIST(special_kfunc_list)
BTF_ID(func, bpf_obj_new_impl)
BTF_ID(func, bpf_obj_new)
BTF_ID(func, bpf_obj_drop_impl)
BTF_ID(func, bpf_obj_drop)
BTF_ID(func, bpf_refcount_acquire_impl)
BTF_ID(func, bpf_refcount_acquire)
BTF_ID(func, bpf_list_push_front_impl)
BTF_ID(func, bpf_list_push_front)
BTF_ID(func, bpf_list_push_back_impl)
BTF_ID(func, bpf_list_push_back)
BTF_ID(func, bpf_list_add)
BTF_ID(func, bpf_list_pop_front)
BTF_ID(func, bpf_list_pop_back)
BTF_ID(func, bpf_list_del)
BTF_ID(func, bpf_list_front)
BTF_ID(func, bpf_list_back)
BTF_ID(func, bpf_list_is_first)
BTF_ID(func, bpf_list_is_last)
BTF_ID(func, bpf_list_empty)
BTF_ID(func, bpf_cast_to_kern_ctx)
BTF_ID(func, bpf_rdonly_cast)
BTF_ID(func, bpf_rcu_read_lock)
BTF_ID(func, bpf_rcu_read_unlock)
BTF_ID(func, bpf_rbtree_remove)
BTF_ID(func, bpf_rbtree_add_impl)
BTF_ID(func, bpf_rbtree_add)
BTF_ID(func, bpf_rbtree_first)
BTF_ID(func, bpf_rbtree_root)
BTF_ID(func, bpf_rbtree_left)
BTF_ID(func, bpf_rbtree_right)
#ifdef CONFIG_NET
BTF_ID(func, bpf_dynptr_from_skb)
BTF_ID(func, bpf_dynptr_from_xdp)
BTF_ID(func, bpf_dynptr_from_skb_meta)
BTF_ID(func, bpf_xdp_pull_data)
#else
BTF_ID_UNUSED
BTF_ID_UNUSED
BTF_ID_UNUSED
BTF_ID_UNUSED
#endif
BTF_ID(func, bpf_dynptr_slice)
BTF_ID(func, bpf_dynptr_slice_rdwr)
BTF_ID(func, bpf_dynptr_clone)
BTF_ID(func, bpf_percpu_obj_new_impl)
BTF_ID(func, bpf_percpu_obj_new)
BTF_ID(func, bpf_percpu_obj_drop_impl)
BTF_ID(func, bpf_percpu_obj_drop)
BTF_ID(func, bpf_throw)
BTF_ID(func, bpf_wq_set_callback)
BTF_ID(func, bpf_preempt_disable)
BTF_ID(func, bpf_preempt_enable)
#ifdef CONFIG_CGROUPS
BTF_ID(func, bpf_iter_css_task_new)
#else
BTF_ID_UNUSED
#endif
#ifdef CONFIG_BPF_EVENTS
BTF_ID(func, bpf_session_cookie)
#else
BTF_ID_UNUSED
#endif
BTF_ID(func, bpf_get_kmem_cache)
BTF_ID(func, bpf_local_irq_save)
BTF_ID(func, bpf_local_irq_restore)
BTF_ID(func, bpf_iter_num_new)
BTF_ID(func, bpf_iter_num_next)
BTF_ID(func, bpf_iter_num_destroy)
#ifdef CONFIG_BPF_LSM
BTF_ID(func, bpf_set_dentry_xattr)
BTF_ID(func, bpf_remove_dentry_xattr)
#else
BTF_ID_UNUSED
BTF_ID_UNUSED
#endif
BTF_ID(func, bpf_res_spin_lock)
BTF_ID(func, bpf_res_spin_unlock)
BTF_ID(func, bpf_res_spin_lock_irqsave)
BTF_ID(func, bpf_res_spin_unlock_irqrestore)
BTF_ID(func, bpf_dynptr_from_file)
BTF_ID(func, bpf_dynptr_file_discard)
BTF_ID(func, __bpf_trap)
BTF_ID(func, bpf_task_work_schedule_signal)
BTF_ID(func, bpf_task_work_schedule_resume)
BTF_ID(func, bpf_call_rcu)
BTF_ID(func, bpf_call_rcu_tasks_trace)
#if defined(CONFIG_MMU) && defined(CONFIG_64BIT)
BTF_ID(func, bpf_arena_alloc_pages)
BTF_ID(func, bpf_arena_free_pages)
#else
BTF_ID_UNUSED
BTF_ID_UNUSED
#endif
#ifdef CONFIG_BPF_EVENTS
BTF_ID(func, bpf_session_is_return)
#else
BTF_ID_UNUSED
#endif
BTF_ID(func, bpf_stream_print_stack)

/* The kfunc can call bpf_may_goto_clear_cnt() */
bool bpf_kfunc_may_dump_stack(const struct bpf_insn *insn)
{
	return bpf_pseudo_kfunc_call(insn) && !insn->off &&
	       (insn->imm == special_kfunc_list[KF_bpf_stream_print_stack] ||
		insn->imm == special_kfunc_list[KF_bpf_res_spin_lock] ||
		insn->imm == special_kfunc_list[KF_bpf_res_spin_lock_irqsave]);
}

static bool is_bpf_cast_to_kern_ctx_kfunc(const struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_cast_to_kern_ctx]);
}

static bool is_bpf_dynptr_clone_kfunc(const struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_clone]);
}

static bool is_bpf_iter_css_task_new_kfunc(const struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_iter_css_task_new]);
}

static bool is_bpf_obj_new_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_obj_new] ||
	       func_id == special_kfunc_list[KF_bpf_obj_new_impl];
}

static bool is_bpf_percpu_obj_new_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_percpu_obj_new] ||
	       func_id == special_kfunc_list[KF_bpf_percpu_obj_new_impl];
}

static bool is_bpf_obj_drop_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_obj_drop] ||
	       func_id == special_kfunc_list[KF_bpf_obj_drop_impl];
}

static bool is_bpf_percpu_obj_drop_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_percpu_obj_drop] ||
	       func_id == special_kfunc_list[KF_bpf_percpu_obj_drop_impl];
}

static bool is_bpf_refcount_acquire_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_refcount_acquire] ||
	       func_id == special_kfunc_list[KF_bpf_refcount_acquire_impl];
}

static bool is_bpf_list_push_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_list_push_front] ||
	       func_id == special_kfunc_list[KF_bpf_list_push_front_impl] ||
	       func_id == special_kfunc_list[KF_bpf_list_push_back] ||
	       func_id == special_kfunc_list[KF_bpf_list_push_back_impl] ||
	       func_id == special_kfunc_list[KF_bpf_list_add];
}

static bool is_bpf_rbtree_add_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_rbtree_add] ||
	       func_id == special_kfunc_list[KF_bpf_rbtree_add_impl];
}

static bool is_call_rcu_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_call_rcu] ||
	       func_id == special_kfunc_list[KF_bpf_call_rcu_tasks_trace];
}

static bool is_task_work_add_kfunc(u32 func_id)
{
	return func_id == special_kfunc_list[KF_bpf_task_work_schedule_signal] ||
	       func_id == special_kfunc_list[KF_bpf_task_work_schedule_resume];
}

static bool is_kfunc_ret_null(struct bpf_call_arg_meta *meta)
{
	if (is_bpf_refcount_acquire_kfunc(meta->func_id) && meta->arg_owning_ref)
		return false;

	return meta->kfunc_flags & KF_RET_NULL;
}

static bool is_kfunc_bpf_rcu_read_lock(struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_rcu_read_lock]);
}

static bool is_kfunc_bpf_rcu_read_unlock(struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_rcu_read_unlock]);
}

static bool is_kfunc_bpf_preempt_disable(struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_preempt_disable]);
}

static bool is_kfunc_bpf_preempt_enable(struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_preempt_enable]);
}

/* These write to what their first argument, a dynptr, points to */
BTF_SET_START(dynptr_write_kfuncs)
BTF_ID(func, bpf_dynptr_copy)
BTF_ID(func, bpf_dynptr_memset)
#ifdef CONFIG_BPF_EVENTS
BTF_ID(func, bpf_probe_read_user_dynptr)
BTF_ID(func, bpf_probe_read_kernel_dynptr)
BTF_ID(func, bpf_probe_read_user_str_dynptr)
BTF_ID(func, bpf_probe_read_kernel_str_dynptr)
BTF_ID(func, bpf_copy_from_user_dynptr)
BTF_ID(func, bpf_copy_from_user_str_dynptr)
BTF_ID(func, bpf_copy_from_user_task_dynptr)
BTF_ID(func, bpf_copy_from_user_task_str_dynptr)
#endif
BTF_SET_END(dynptr_write_kfuncs)

static bool is_kfunc_dynptr_write(struct bpf_call_arg_meta *meta)
{
	return meta->btf == btf_vmlinux &&
	       btf_id_set_contains(&dynptr_write_kfuncs, meta->func_id);
}

/*
 * A write through the dynptr of an skb may reallocate its head. Before the
 * arguments are checked nobody knows what kind of dynptr it is.
 */
bool bpf_is_kfunc_pkt_changing(struct bpf_call_arg_meta *meta)
{
	return is_kfunc_call(meta, special_kfunc_list[KF_bpf_xdp_pull_data]) ||
	       is_kfunc_dynptr_write(meta);
}

static u32 kfunc_abi_slots(const struct btf_func_model *fm)
{
	const struct bpf_jit_arg_abi *abi = bpf_jit_arg_abi();
	u8 pos_of_slot[MAX_BPF_FUNC_ARG_SLOTS];
	u32 i, nslots, slots = 0;

	for (i = 0; i < fm->nr_args; i++)
		slots += btf_func_model_arg_slots(fm, i);

	if (!abi)
		return slots;

	nslots = bpf_jit_place_args(abi, fm, pos_of_slot);
	for (i = 0; i < nslots; i++)
		if (pos_of_slot[i] + 1 > slots)
			slots = pos_of_slot[i] + 1;

	return slots;
}

static u32 __btf_func_arg_align(const struct btf *btf, const struct btf_type *t, int rec)
{
	const struct btf_member *member;
	const struct btf_type *mt;
	u32 align, i;

	while (btf_type_is_array(t))
		t = btf_type_skip_modifiers(btf, btf_array(t)->type, NULL);

	if (btf_type_is_int(t))
		return t->size > BPF_REG_SIZE ? t->size : BPF_REG_SIZE;
	if (!btf_type_is_struct(t))
		return BPF_REG_SIZE;
	if (rec >= BTF_MEMBER_MAX_DEPTH)
		return 0;

	for_each_member(i, t, member) {
		mt = btf_type_skip_modifiers(btf, member->type, NULL);
		align = __btf_func_arg_align(btf, mt, rec + 1);
		if (!align)
			return 0;
		if (align > BPF_REG_SIZE)
			return 2 * BPF_REG_SIZE;
	}
	return BPF_REG_SIZE;
}

u32 btf_func_arg_align(const struct btf *btf, const struct btf_type *t)
{
	return __btf_func_arg_align(btf, t, 0);
}

static int
get_kfunc_arg_type(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
		   const struct btf_param *args, int arg, int nargs, u32 slot,
		   struct bpf_func_proto *proto)
{
	const struct btf_type *t, *ref_t = NULL, *resolve_ret;
	const u32 *ref_id_ptr = NULL;
	argno_t argno = argno_from_arg(slot + 1);
	const char *ref_tname = NULL;
	u32 ref_id, type_size;
	int arg_type;

	proto->arg_btf_id[arg] = NULL;

	if (is_kfunc_arg_prog_aux(meta->btf, &args[arg]))
		return ARG_PTR_TO_PROG_AUX;

	if (is_kfunc_arg_ignore(meta->btf, &args[arg]) || is_kfunc_arg_implicit(meta, arg))
		return ARG_IGNORE;

	t = btf_type_skip_modifiers(meta->btf, args[arg].type, NULL);

	/* Scalar arguments are classified from their BTF suffix/name alone. */
	if (btf_type_is_scalar(t)) {
		if (is_kfunc_arg_constant(meta->btf, &args[arg]))
			return ARG_CONST_SCALAR;
		if (is_kfunc_arg_const_mem_size(meta->btf, &args[arg]))
			return ARG_CONST_MEM_SIZE;
		if (is_kfunc_arg_mem_size(meta->btf, &args[arg]))
			return ARG_MEM_SIZE;
		if (is_kfunc_arg_scalar_with_name(meta->btf, &args[arg], "rdonly_buf_size") ||
		    is_kfunc_arg_scalar_with_name(meta->btf, &args[arg], "rdwr_buf_size"))
			return ARG_CONST_ALLOC_SIZE_OR_ZERO;
		return ARG_SCALAR;
	}

	if (btf_type_is_struct(t)) {
		if (!t->size || t->size > 2 * BPF_REG_SIZE) {
			verbose(env,
				"%s type %s has size %u, only 1 to %d bytes "
				"can be passed by value\n",
				reg_arg_name(env, argno), btf_type_str(t), t->size,
				2 * BPF_REG_SIZE);
			return -EINVAL;
		}
		if (!btf_type_is_scalar_struct(env, meta->btf, t)) {
			verbose(env, "%s type %s is not composed of scalars\n",
				reg_arg_name(env, argno), btf_type_str(t));
			return -EINVAL;
		}
		return ARG_SCALAR;
	}

	if (!btf_type_is_ptr(t)) {
		verbose(env, "Unrecognized %s type %s\n",
			reg_arg_name(env, argno), btf_type_str(t));
		return -EINVAL;
	}
	/* Keep a pointer to the BTF field containing the resolved referent ID. */
	ref_id_ptr = &t->type;
	ref_t = btf_type_skip_modifiers(meta->btf, *ref_id_ptr, &ref_id);
	while (*ref_id_ptr != ref_id)
		ref_id_ptr = &btf_type_by_id(meta->btf, *ref_id_ptr)->type;
	ref_tname = btf_name_by_offset(meta->btf, ref_t->name_off);

	/* In this function, we verify the kfunc's BTF as per the argument type,
	 * leaving the rest of the verification with respect to the register
	 * type to our caller. When a set of conditions hold in the BTF type of
	 * arguments, we resolve it to a known bpf_arg_type.
	 */
	if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_cast_to_kern_ctx]) ||
	    is_kfunc_call(meta, special_kfunc_list[KF_bpf_session_is_return]) ||
	    is_kfunc_call(meta, special_kfunc_list[KF_bpf_session_cookie]))
		arg_type = ARG_PTR_TO_CTX;
	else if (btf_is_prog_ctx_type(&env->log, meta->btf, t, resolve_prog_type(env->prog), arg))
		arg_type = ARG_PTR_TO_CTX;
	else if (is_kfunc_arg_alloc_obj(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_ALLOC_BTF_ID;
	else if (is_kfunc_arg_refcounted_kptr(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_REFCOUNTED_KPTR;
	else if (is_kfunc_arg_dynptr(meta->btf, &args[arg])) {
		arg_type = ARG_PTR_TO_DYNPTR;

		if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_from_skb]))
			arg_type |= DYNPTR_TYPE_SKB;
		else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_from_xdp]))
			arg_type |= DYNPTR_TYPE_XDP;
		else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_from_skb_meta]))
			arg_type |= DYNPTR_TYPE_SKB_META;
		else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_from_file]) ||
			 is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_file_discard]))
			/* OBJ_RELEASE for the latter comes from KF_RELEASE below */
			arg_type |= DYNPTR_TYPE_FILE;
	} else if (is_kfunc_arg_iter(meta, arg, &args[arg]))
		arg_type = ARG_PTR_TO_ITER;
	else if (is_kfunc_arg_list_head(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_LIST_HEAD;
	else if (is_kfunc_arg_list_node(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_LIST_NODE;
	else if (is_kfunc_arg_rbtree_root(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_RB_ROOT;
	else if (is_kfunc_arg_rbtree_node(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_RB_NODE;
	else if (is_kfunc_arg_const_str(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_CONST_STR;
	else if (is_kfunc_arg_const_map(meta->btf, &args[arg]))
		arg_type = ARG_CONST_MAP_PTR;
	else if (is_kfunc_arg_map(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_BTF_ID;
	else if (is_kfunc_arg_wq(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_WORKQUEUE;
	else if (is_kfunc_arg_timer(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_TIMER;
	else if (is_kfunc_arg_task_work(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_TASK_WORK;
	else if (is_kfunc_arg_rcu_head(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_RCU_HEAD;
	else if (is_kfunc_arg_irq_flag(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_IRQ_FLAG;
	else if (is_kfunc_arg_res_spin_lock(meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_RES_SPIN_LOCK;
	else if (is_kfunc_arg_ctx_out(meta->btf, &args[arg])) {
		if (!btf_type_is_scalar(ref_t)) {
			verbose(env, "%s __ctx_out argument must point to a scalar\n",
				reg_arg_name(env, argno));
			return -EINVAL;
		}
		resolve_ret = btf_resolve_size(meta->btf, ref_t, &type_size);
		if (IS_ERR(resolve_ret)) {
			verbose(env,
				"%s reference type('%s %s') size cannot be determined: %ld\n",
				reg_arg_name(env, argno), btf_type_str(ref_t),
				ref_tname, PTR_ERR(resolve_ret));
			return -EINVAL;
		}
		proto->arg_size[arg] = type_size;
		arg_type = ARG_PTR_TO_CTX_OUT | MEM_FIXED_SIZE;
	} else if (is_kfunc_arg_callback(env, meta->btf, &args[arg]))
		arg_type = ARG_PTR_TO_FUNC;
	else if (is_kfunc_arg_arena(meta->btf, &args[arg])) {
		if (!bpf_jit_supports_arena_args()) {
			verbose(env, "JIT does not support kfunc %s() with arena pointer arguments\n",
				meta->func_name);
			return -ENOTSUPP;
		}
		if (!env->prog->aux->arena) {
			verbose(env,
				"%s arena pointer requires a program with an associated arena\n",
				reg_arg_name(env, argno));
			return -EINVAL;
		}
		if (reg_from_argno(argno) < 0) {
			verbose(env, "%s arena pointer cannot be a stack argument\n",
				reg_arg_name(env, argno));
			return -EINVAL;
		}
		/*
		 * Both suffixes accept a constant zero. The function model determines
		 * whether the JIT rebases it to the arena base or preserves NULL.
		 * The common nullable path below records that verifier property.
		 */
		arg_type = ARG_PTR_TO_ARENA;
	} else if (arg + 1 < nargs &&
		 (is_kfunc_arg_mem_size(meta->btf, &args[arg + 1]) ||
		  is_kfunc_arg_const_mem_size(meta->btf, &args[arg + 1]))) {
		if (!btf_type_is_void(ref_t) && !btf_type_is_scalar(ref_t) &&
		    !btf_type_is_scalar_struct(env, meta->btf, ref_t)) {
			verbose(env, "%s pointer type %s %s must point to void, scalar, or struct with scalar\n",
				reg_arg_name(env, argno), btf_type_str(ref_t), ref_tname);
			return -EINVAL;
		}
		arg_type = ARG_PTR_TO_MEM | kfunc_arg_mem_flag(meta->btf, &args[arg]);
	} else if (btf_type_is_struct(ref_t))
		/* A pointer to a struct without a size argument is classified as ARG_PTR_TO_BTF_ID */
		arg_type = ARG_PTR_TO_BTF_ID;
	else {
		/*
		 * Otherwise this is a fixed-size memory buffer supported by
		 * check_helper_mem_access(): a pointer to a scalar or a struct of
		 * scalars. The access size is derived from the pointed-to BTF type.
		 */
		if (!btf_type_is_scalar(ref_t) &&
		    !btf_type_is_scalar_struct(env, meta->btf, ref_t)) {
			verbose(env, "%s pointer type %s %s must point to scalar, or struct with scalar\n",
				reg_arg_name(env, argno), btf_type_str(ref_t), ref_tname);
			return -EINVAL;
		}
		resolve_ret = btf_resolve_size(meta->btf, ref_t, &type_size);
		if (IS_ERR(resolve_ret)) {
			verbose(env,
				"%s reference type('%s %s') size cannot be determined: %ld\n",
				reg_arg_name(env, argno), btf_type_str(ref_t),
				ref_tname, PTR_ERR(resolve_ret));
			return -EINVAL;
		}
		proto->arg_size[arg] = type_size;
		arg_type = ARG_PTR_TO_MEM | MEM_FIXED_SIZE |
			   kfunc_arg_mem_flag(meta->btf, &args[arg]);
	}

	if (is_kfunc_arg_uninit(meta->btf, &args[arg]))
		arg_type |= MEM_UNINIT;

	if (is_kfunc_arg_nullable(meta->btf, &args[arg]))
		arg_type |= PTR_MAYBE_NULL;

	/*
	 * Only the first argument of a KF_RELEASE kfunc releases anything, and
	 * bpf_fetch_kfunc_arg_meta() only ever records BPF_REG_1 for it.
	 */
	if (is_kfunc_release(meta) && arg == 0)
		arg_type |= OBJ_RELEASE;

	if (base_type(arg_type) == ARG_PTR_TO_BTF_ID) {
		if (is_kfunc_arg_map(meta->btf, &args[arg]))
			proto->arg_btf_id[arg] = reg2btf_ids[CONST_PTR_TO_MAP];
		else
			proto->arg_btf_id[arg] = ref_id_ptr;

		arg_type |= PTR_TRUSTED;

		/*
		 * A KF_RCU kfunc accepts an RCU-protected pointer where it would
		 * otherwise demand a referenced or trusted one. Other argument kinds
		 * have their own provenance requirements and must not inherit MEM_RCU.
		 */
		if (is_kfunc_rcu(meta))
			arg_type |= MEM_RCU;
	}

	return arg_type;
}

static int gen_kfunc_arg_proto(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
			       const struct btf_func_model *fm, struct bpf_func_proto *proto)
{
	const struct bpf_jit_arg_abi *abi;
	const struct btf *btf = meta->btf;
	const struct btf_param *args;
	const struct btf_type *t;
	u32 i, nargs, slots_used;
	int arg_type;

	args = (const struct btf_param *)(meta->func_proto + 1);
	nargs = btf_type_vlen(meta->func_proto);
	if (nargs > MAX_BPF_FUNC_ARGS) {
		verbose(env, "Function %s has %d > %d args\n", meta->func_name,
			nargs, MAX_BPF_FUNC_ARGS);
		return -EINVAL;
	}

	for (i = 0, slots_used = 0; i < nargs; i++) {
		u32 nslots = btf_func_model_arg_slots(fm, i);

		if (nslots > 1) {
			t = btf_type_skip_modifiers(btf, args[i].type, NULL);
			if (!btf_func_arg_align(btf, t)) {
				verbose(env,
					"Function %s arg#%d type %s nests structs more than "
					"%d levels deep\n",
					meta->func_name, i, btf_type_str(t),
					BTF_MEMBER_MAX_DEPTH);
				return -EINVAL;
			}
		}
		slots_used += nslots;
	}

	if (slots_used > MAX_BPF_FUNC_ARGS) {
		verbose(env, "Function %s needs %d > %d argument slots\n", meta->func_name,
			slots_used, MAX_BPF_FUNC_ARGS);
		return -EINVAL;
	}

	abi = bpf_jit_arg_abi();

	for (i = 0, slots_used = 0; i < nargs; i++) {
		u32 nslots = btf_func_model_arg_slots(fm, i);

		if (!abi && nslots > 1) {
			t = btf_type_skip_modifiers(btf, args[i].type, NULL);
			verbose(env,
				"Function %s arg#%d type %s cannot be passed at "
				"argument slot %d on this architecture\n",
				meta->func_name, i, btf_type_str(t), slots_used);
			return -EINVAL;
		}
		slots_used += nslots;

		arg_type = get_kfunc_arg_type(env, meta, args, i, nargs,
					      slots_used - nslots, proto);
		if (arg_type < 0)
			return arg_type;

		proto->arg_type[i] = arg_type;
	}

	if (slots_used > MAX_BPF_FUNC_REG_ARGS && !bpf_jit_supports_stack_args()) {
		verbose(env, "JIT does not support kfunc %s() with %d argument slots\n",
			meta->func_name, slots_used);
		return -ENOTSUPP;
	}

	return check_arg_prog_aux(env, proto) ? 0 : -EINVAL;
}

static int process_arg_ptr_to_btf_id(struct bpf_verifier_env *env, struct bpf_reg_state *reg,
				     argno_t argno, enum bpf_arg_type arg_type,
				     const struct btf *arg_btf, u32 arg_btf_id,
				     struct bpf_call_arg_meta *meta, int insn_idx)
{
	bool taking_projection, struct_same, strict_type_match = false;
	const struct btf_type *arg_t, *reg_t;
	const char *arg_tname, *reg_tname;
	const struct btf *reg_btf;
	u32 reg_btf_id;

	if (base_type(reg->type) == PTR_TO_BTF_ID) {
		reg_btf = reg->btf;
		reg_btf_id = reg->btf_id;
	} else {
		reg_btf = btf_vmlinux;
		reg_btf_id = *reg2btf_ids[base_type(reg->type)];
	}

	/*
	 * Enforce strict type matching for arguments that release a reference,
	 * or are no-cast aliases. We do _not_ enforce strict matching by default,
	 * as we want to enable BPF programs to pass types that are bitwise
	 * equivalent without forcing them to explicitly cast with something
	 * like bpf_cast_to_kern_ctx().
	 *
	 * For example, say we had a type like the following:
	 *
	 * struct bpf_cpumask {
	 *	cpumask_t cpumask;
	 *	refcount_t usage;
	 * };
	 *
	 * Note that as specified in <linux/cpumask.h>, cpumask_t is typedef'ed
	 * to a struct cpumask, so it would be safe to pass a struct
	 * bpf_cpumask * to a kfunc expecting a struct cpumask *.
	 *
	 * The philosophy here is similar to how we allow scalars of different
	 * types to be passed to kfuncs as long as the size is the same. The
	 * only difference here is that we're simply allowing
	 * btf_struct_ids_match() to walk the struct at the 0th offset, and
	 * resolve types.
	 */
	if ((arg_type_is_release(arg_type) && !is_helper_call(meta, BPF_FUNC_sk_release)) ||
	    (is_kfunc(meta) && btf_type_ids_nocast_alias(&env->log, reg_btf, reg_btf_id,
						    arg_btf, arg_btf_id)))
		strict_type_match = true;

	arg_t = btf_type_skip_modifiers(arg_btf, arg_btf_id, &arg_btf_id);
	arg_tname = btf_name_by_offset(arg_btf, arg_t->name_off);
	reg_t = btf_type_skip_modifiers(reg_btf, reg_btf_id, &reg_btf_id);
	reg_tname = btf_name_by_offset(reg_btf, reg_t->name_off);

	struct_same = btf_struct_ids_match(&env->log, reg_btf, reg_btf_id,
					  reg->var_off.value, arg_btf, arg_btf_id,
					  strict_type_match, !type_is_alloc(reg->type));

	/* If kfunc is accepting a projection type (ie. __sk_buff), it cannot
	 * actually use it -- it must cast to the underlying type. So we allow
	 * caller to pass in the underlying type. Only kernel BTF has that type:
	 * a type of the same name in the BTF of the program is program memory.
	 * And only a pointer to the start of the object points to that type.
	 */
	taking_projection = is_kfunc(meta) && btf_is_kernel(reg_btf) &&
			    !reg->var_off.value &&
			    btf_is_projection_of(arg_tname, reg_tname);
	if (!taking_projection && !struct_same) {
		verbose(env, "%s %s expected pointer to %s %s but %s has a pointer to %s %s\n",
			meta->func_name, reg_arg_name(env, argno),
			btf_type_str(arg_t), arg_tname,
			reg_arg_name(env, argno), btf_type_str(reg_t), reg_tname);
		return -EINVAL;
	}
	return 0;
}

static int process_irq_flag(struct bpf_verifier_env *env, struct bpf_reg_state *reg, argno_t argno,
			     struct bpf_call_arg_meta *meta)
{
	int err, spi, kfunc_class = IRQ_NATIVE_KFUNC;
	bool irq_save;

	if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_local_irq_save]) ||
	    is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_lock_irqsave])) {
		irq_save = true;
		if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_lock_irqsave]))
			kfunc_class = IRQ_LOCK_KFUNC;
	} else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_local_irq_restore]) ||
		   is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_unlock_irqrestore])) {
		irq_save = false;
		if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_unlock_irqrestore]))
			kfunc_class = IRQ_LOCK_KFUNC;
	} else {
		verifier_bug(env, "unknown irq flags kfunc");
		return -EFAULT;
	}

	if (irq_save) {
		if (!is_irq_flag_reg_valid_uninit(env, reg)) {
			verbose(env, "expected uninitialized irq flag as %s\n",
				reg_arg_name(env, argno));
			bpf_diag_res(env, env->insn_idx, "IRQ flag is already initialized",
				     "Saving IRQ state requires an uninitialized stack slot for "
				     "the IRQ flag, but this slot already contains tracked IRQ "
				     "flag state.",
				     "Use a fresh stack slot for this save operation, or restore "
				     "the existing IRQ flag before reusing the slot.");
			return -EINVAL;
		}

		err = check_mem_access(env, env->insn_idx, reg, argno, 0, BPF_DW,
				       BPF_WRITE, -1, false, false);
		if (err)
			return err;

		err = mark_stack_slot_irq_flag(env, meta, reg, env->insn_idx, kfunc_class);
		if (err)
			return err;
	} else {
		err = is_irq_flag_reg_valid_init(env, reg);
		if (err) {
			verbose(env, "expected an initialized irq flag as %s\n",
				reg_arg_name(env, argno));
			bpf_diag_res(env, env->insn_idx, "uninitialized IRQ flag restore",
				     "Restoring IRQ state requires a stack slot that was "
				     "initialized by a matching IRQ save operation on this path.",
				     "Pass the same stack slot that was previously initialized by "
				     "the matching IRQ save kfunc.");
			return err;
		}

		spi = irq_flag_get_spi(env, reg);
		if (spi < 0)
			return spi;

		mark_stack_slots_scratched(env, spi, 1);

		err = unmark_stack_slot_irq_flag(env, reg, kfunc_class);
		if (err)
			return err;

		if (!in_rcu_cs(env))
			invalidate_rcu_protected_refs(env);
	}
	return 0;
}

static int ref_set_non_owning(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct btf_record *rec = reg_btf_record(reg);

	if (!env->cur_state->active_locks) {
		verifier_bug(env, "%s w/o active lock", __func__);
		return -EFAULT;
	}

	if (type_flag(reg->type) & NON_OWN_REF) {
		verifier_bug(env, "NON_OWN_REF already set");
		return -EFAULT;
	}

	reg->type |= NON_OWN_REF;
	if (rec->refcount_off >= 0)
		reg->type |= MEM_RCU;

	return 0;
}

static void ref_convert_owning_non_owning(struct bpf_verifier_env *env, u32 id)
{
	struct bpf_func_state *unused;
	struct bpf_reg_state *reg;
	int err;

	err = release_reference_nomark(env, id);
	WARN_ON_ONCE(err);

	bpf_for_each_reg_in_vstate(env->cur_state, unused, reg, ({
		if (reg->id == id) {
			reg->id = 0;
			ref_set_non_owning(env, reg);
		}
	}));

	return;
}

/* Implementation details:
 *
 * Each register points to some region of memory, which we define as an
 * allocation. Each allocation may embed a bpf_spin_lock which protects any
 * special BPF objects (bpf_list_head, bpf_rb_root, etc.) part of the same
 * allocation. The lock and the data it protects are colocated in the same
 * memory region.
 *
 * Hence, everytime a register holds a pointer value pointing to such
 * allocation, the verifier preserves a unique reg->id for it.
 *
 * The verifier remembers the lock 'ptr' and the lock 'id' whenever
 * bpf_spin_lock is called.
 *
 * To enable this, lock state in the verifier captures two values:
 *	active_lock.ptr = Register's type specific pointer
 *	active_lock.id  = A unique ID for each register pointer value
 *
 * Currently, PTR_TO_MAP_VALUE and PTR_TO_BTF_ID | MEM_ALLOC are the two
 * supported register types.
 *
 * The active_lock.ptr in case of map values is the reg->map_ptr, and in case of
 * allocated objects is the reg->btf pointer.
 *
 * The active_lock.id is non-unique for maps supporting direct_value_addr, as we
 * can establish the provenance of the map value statically for each distinct
 * lookup into such maps. They always contain a single map value hence unique
 * IDs for each pseudo load pessimizes the algorithm and rejects valid programs.
 *
 * So, in case of global variables, they use array maps with max_entries = 1,
 * hence their active_lock.ptr becomes map_ptr and id = 0 (since they all point
 * into the same map value as max_entries is 1, as described above).
 *
 * In case of inner map lookups, the inner map pointer has same map_ptr as the
 * outer map pointer (in verifier context), but each lookup into an inner map
 * assigns a fresh reg->id to the lookup, so while lookups into distinct inner
 * maps from the same outer map share the same map_ptr as active_lock.ptr, they
 * will get different reg->id assigned to each lookup, hence different
 * active_lock.id.
 *
 * In case of allocated objects, active_lock.ptr is the reg->btf, and the
 * reg->id is a unique ID preserved after the NULL pointer check on the pointer
 * returned from bpf_obj_new. Each allocation receives a new reg->id.
 */
static int check_reg_allocation_locked(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	struct bpf_reference_state *s;
	void *ptr;
	u32 id;

	switch ((int)reg->type) {
	case PTR_TO_MAP_VALUE:
		ptr = reg->map_ptr;
		break;
	case PTR_TO_BTF_ID | MEM_ALLOC:
		ptr = reg->btf;
		break;
	default:
		verifier_bug(env, "unknown reg type for lock check");
		return -EFAULT;
	}
	id = reg->id;

	if (!env->cur_state->active_locks)
		return -EINVAL;
	s = find_lock_state(env->cur_state, REF_TYPE_LOCK_MASK, id, ptr);
	if (!s) {
		verbose(env, "held lock and object are not in the same allocation\n");
		return -EINVAL;
	}
	return 0;
}

static bool is_bpf_list_api_kfunc(u32 btf_id)
{
	return is_bpf_list_push_kfunc(btf_id) ||
	       btf_id == special_kfunc_list[KF_bpf_list_pop_front] ||
	       btf_id == special_kfunc_list[KF_bpf_list_pop_back] ||
	       btf_id == special_kfunc_list[KF_bpf_list_del] ||
	       btf_id == special_kfunc_list[KF_bpf_list_front] ||
	       btf_id == special_kfunc_list[KF_bpf_list_back] ||
	       btf_id == special_kfunc_list[KF_bpf_list_is_first] ||
	       btf_id == special_kfunc_list[KF_bpf_list_is_last] ||
	       btf_id == special_kfunc_list[KF_bpf_list_empty];
}

static bool is_bpf_rbtree_api_kfunc(u32 btf_id)
{
	return is_bpf_rbtree_add_kfunc(btf_id) ||
	       btf_id == special_kfunc_list[KF_bpf_rbtree_remove] ||
	       btf_id == special_kfunc_list[KF_bpf_rbtree_first] ||
	       btf_id == special_kfunc_list[KF_bpf_rbtree_root] ||
	       btf_id == special_kfunc_list[KF_bpf_rbtree_left] ||
	       btf_id == special_kfunc_list[KF_bpf_rbtree_right];
}

static int get_bpf_res_spin_lock_kfunc_flags(const struct bpf_call_arg_meta *meta)
{
	int flags = PROCESS_RES_LOCK;

	if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_lock]) ||
	    is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_lock_irqsave]))
		flags |= PROCESS_SPIN_LOCK;
	else if (!is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_unlock]) &&
		 !is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_unlock_irqrestore]))
		return 0;
	if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_lock_irqsave]) ||
	    is_kfunc_call(meta, special_kfunc_list[KF_bpf_res_spin_unlock_irqrestore]))
		flags |= PROCESS_LOCK_IRQ;
	return flags;
}

static bool kfunc_spin_allowed(struct bpf_verifier_env *env, s32 func_id, s16 offset)
{
	struct bpf_kfunc_meta kfunc;
	int err;

	err = fetch_kfunc_meta(env, func_id, offset, &kfunc);
	if (err || !kfunc.flags)
		return false;

	return *kfunc.flags & KF_SPINLOCK_SAFE;
}

static bool is_sync_callback_calling_kfunc(u32 btf_id)
{
	return is_bpf_rbtree_add_kfunc(btf_id);
}

static bool is_async_callback_calling_kfunc(u32 btf_id)
{
	return is_bpf_wq_set_callback_kfunc(btf_id) ||
	       is_task_work_add_kfunc(btf_id) ||
	       is_call_rcu_kfunc(btf_id);
}

bool bpf_is_throw_kfunc(struct bpf_insn *insn)
{
	return bpf_pseudo_kfunc_call(insn) && insn->off == 0 &&
	       insn->imm == special_kfunc_list[KF_bpf_throw];
}

static bool is_bpf_wq_set_callback_kfunc(u32 btf_id)
{
	return btf_id == special_kfunc_list[KF_bpf_wq_set_callback];
}

static bool is_callback_calling_kfunc(u32 btf_id)
{
	return is_sync_callback_calling_kfunc(btf_id) ||
	       is_async_callback_calling_kfunc(btf_id);
}

static bool is_rbtree_lock_required_kfunc(u32 btf_id)
{
	return is_bpf_rbtree_api_kfunc(btf_id);
}

static bool check_kfunc_is_graph_root_api(struct bpf_verifier_env *env,
					  enum btf_field_type head_field_type,
					  u32 kfunc_btf_id)
{
	bool ret;

	switch (head_field_type) {
	case BPF_LIST_HEAD:
		ret = is_bpf_list_api_kfunc(kfunc_btf_id);
		break;
	case BPF_RB_ROOT:
		ret = is_bpf_rbtree_api_kfunc(kfunc_btf_id);
		break;
	default:
		verbose(env, "verifier internal error: unexpected graph root argument type %s\n",
			btf_field_type_name(head_field_type));
		return false;
	}

	if (!ret)
		verbose(env, "verifier internal error: %s head arg for unknown kfunc\n",
			btf_field_type_name(head_field_type));
	return ret;
}

static bool check_kfunc_is_graph_node_api(struct bpf_verifier_env *env,
					  enum btf_field_type node_field_type,
					  u32 kfunc_btf_id)
{
	bool ret;

	switch (node_field_type) {
	case BPF_LIST_NODE:
		ret = is_bpf_list_push_kfunc(kfunc_btf_id) ||
		      kfunc_btf_id == special_kfunc_list[KF_bpf_list_del] ||
		      kfunc_btf_id == special_kfunc_list[KF_bpf_list_is_first] ||
		      kfunc_btf_id == special_kfunc_list[KF_bpf_list_is_last];
		break;
	case BPF_RB_NODE:
		ret = (is_bpf_rbtree_add_kfunc(kfunc_btf_id) ||
		       kfunc_btf_id == special_kfunc_list[KF_bpf_rbtree_remove] ||
		       kfunc_btf_id == special_kfunc_list[KF_bpf_rbtree_left] ||
		       kfunc_btf_id == special_kfunc_list[KF_bpf_rbtree_right]);
		break;
	default:
		verbose(env, "verifier internal error: unexpected graph node argument type %s\n",
			btf_field_type_name(node_field_type));
		return false;
	}

	if (!ret)
		verbose(env, "verifier internal error: %s node arg for unknown kfunc\n",
			btf_field_type_name(node_field_type));
	return ret;
}

static int
__process_kf_arg_ptr_to_graph_root(struct bpf_verifier_env *env,
				   struct bpf_reg_state *reg, argno_t argno,
				   struct bpf_call_arg_meta *meta,
				   enum btf_field_type head_field_type,
				   struct btf_field **head_field)
{
	const char *head_type_name;
	struct btf_field *field;
	struct btf_record *rec;
	u32 head_off;

	if (meta->btf != btf_vmlinux) {
		verifier_bug(env, "unexpected btf mismatch in kfunc call");
		return -EFAULT;
	}

	if (!check_kfunc_is_graph_root_api(env, head_field_type, meta->func_id))
		return -EFAULT;

	head_type_name = btf_field_type_name(head_field_type);
	if (!tnum_is_const(reg->var_off)) {
		verbose(env,
			"%s doesn't have constant offset. %s has to be at the constant offset\n",
			reg_arg_name(env, argno), head_type_name);
		return -EINVAL;
	}

	rec = reg_btf_record(reg);
	head_off = reg->var_off.value;
	field = btf_record_find(rec, head_off, head_field_type);
	if (!field) {
		verbose(env, "%s not found at offset=%u\n", head_type_name, head_off);
		return -EINVAL;
	}

	/* All functions require bpf_list_head to be protected using a bpf_spin_lock */
	if (check_reg_allocation_locked(env, reg)) {
		verbose(env, "bpf_spin_lock at off=%d must be held for %s\n",
			rec->spin_lock_off, head_type_name);
		return -EINVAL;
	}

	if (*head_field) {
		verifier_bug(env, "repeating %s arg", head_type_name);
		return -EFAULT;
	}
	*head_field = field;
	return 0;
}

static int process_kf_arg_ptr_to_list_head(struct bpf_verifier_env *env,
					   struct bpf_reg_state *reg, argno_t argno,
					   struct bpf_call_arg_meta *meta)
{
	return __process_kf_arg_ptr_to_graph_root(env, reg, argno, meta, BPF_LIST_HEAD,
							  &meta->arg_list_head.field);
}

static int process_kf_arg_ptr_to_rbtree_root(struct bpf_verifier_env *env,
					     struct bpf_reg_state *reg, argno_t argno,
					     struct bpf_call_arg_meta *meta)
{
	return __process_kf_arg_ptr_to_graph_root(env, reg, argno, meta, BPF_RB_ROOT,
							  &meta->arg_rbtree_root.field);
}

static int
__process_kf_arg_ptr_to_graph_node(struct bpf_verifier_env *env,
				   struct bpf_reg_state *reg, argno_t argno,
				   struct bpf_call_arg_meta *meta,
				   enum btf_field_type head_field_type,
				   enum btf_field_type node_field_type,
				   struct btf_field **node_field)
{
	const char *node_type_name;
	const struct btf_type *et, *t;
	struct btf_field *field;
	u32 node_off;

	if (meta->btf != btf_vmlinux) {
		verifier_bug(env, "unexpected btf mismatch in kfunc call");
		return -EFAULT;
	}

	if (!check_kfunc_is_graph_node_api(env, node_field_type, meta->func_id))
		return -EFAULT;

	node_type_name = btf_field_type_name(node_field_type);
	if (!tnum_is_const(reg->var_off)) {
		verbose(env,
			"%s doesn't have constant offset. %s has to be at the constant offset\n",
			reg_arg_name(env, argno), node_type_name);
		return -EINVAL;
	}

	node_off = reg->var_off.value;
	field = reg_find_field_offset(reg, node_off, node_field_type);
	if (!field) {
		verbose(env, "%s not found at offset=%u\n", node_type_name, node_off);
		return -EINVAL;
	}

	field = *node_field;

	et = btf_type_by_id(field->graph_root.btf, field->graph_root.value_btf_id);
	t = btf_type_by_id(reg->btf, reg->btf_id);
	if (!btf_struct_ids_match(&env->log, reg->btf, reg->btf_id, 0, field->graph_root.btf,
				  field->graph_root.value_btf_id, true,
				  !type_is_alloc(reg->type))) {
		verbose(env, "operation on %s expects arg#1 %s at offset=%d "
			"in struct %s, but arg is at offset=%d in struct %s\n",
			btf_field_type_name(head_field_type),
			btf_field_type_name(node_field_type),
			field->graph_root.node_offset,
			btf_name_by_offset(field->graph_root.btf, et->name_off),
			node_off, btf_name_by_offset(reg->btf, t->name_off));
		return -EINVAL;
	}
	meta->arg_btf = reg->btf;
	meta->arg_btf_id = reg->btf_id;

	if (node_off != field->graph_root.node_offset) {
		verbose(env, "arg#1 offset=%d, but expected %s at offset=%d in struct %s\n",
			node_off, btf_field_type_name(node_field_type),
			field->graph_root.node_offset,
			btf_name_by_offset(field->graph_root.btf, et->name_off));
		return -EINVAL;
	}

	return 0;
}

static int process_kf_arg_ptr_to_list_node(struct bpf_verifier_env *env,
					   struct bpf_reg_state *reg, argno_t argno,
					   struct bpf_call_arg_meta *meta)
{
	return __process_kf_arg_ptr_to_graph_node(env, reg, argno, meta,
						  BPF_LIST_HEAD, BPF_LIST_NODE,
						  &meta->arg_list_head.field);
}

static int process_kf_arg_ptr_to_rbtree_node(struct bpf_verifier_env *env,
					     struct bpf_reg_state *reg, argno_t argno,
					     struct bpf_call_arg_meta *meta)
{
	return __process_kf_arg_ptr_to_graph_node(env, reg, argno, meta,
						  BPF_RB_ROOT, BPF_RB_NODE,
						  &meta->arg_rbtree_root.field);
}

/*
 * css_task iter allowlist is needed to avoid dead locking on css_set_lock.
 * LSM hooks and iters (both sleepable and non-sleepable) are safe.
 * Any sleepable progs are also safe since bpf_check_attach_target() enforce
 * them can only be attached to some specific hook points.
 */
static bool check_css_task_iter_allowlist(struct bpf_verifier_env *env)
{
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);

	switch (prog_type) {
	case BPF_PROG_TYPE_LSM:
		return true;
	case BPF_PROG_TYPE_TRACING:
		if (env->prog->expected_attach_type == BPF_TRACE_ITER)
			return true;
		fallthrough;
	default:
		return in_sleepable(env);
	}
}

int bpf_fetch_kfunc_arg_meta(struct bpf_verifier_env *env,
			     s32 func_id,
			     s16 offset,
			     struct bpf_call_arg_meta *meta)
{
	struct bpf_kfunc_meta kfunc;
	int err;

	memset(meta, 0, sizeof(*meta));

	err = fetch_kfunc_meta(env, func_id, offset, &kfunc);
	if (err)
		return err;

	meta->btf = kfunc.btf;
	meta->func_id = kfunc.id;
	meta->func_proto = kfunc.proto;
	meta->func_name = kfunc.name;

	/* The analyses of the code are for all main progs. check_kfunc_call() asks for each. */
	if (!kfunc.flags ||
	    (env->main_cnt == 1 && !btf_kfunc_is_allowed(kfunc.btf, kfunc.id, env->prog)))
		return -EACCES;

	meta->kfunc_flags = *kfunc.flags;

	/* Only support release referenced argument passed by register */
	if (is_kfunc_release(meta))
		meta->release_regno = BPF_REG_1;

	return 0;
}

/*
 * Describe a helper's stack access through argument @arg (0-based, R1-R5).
 * must_write means the verifier destroys prior state throughout size bytes.
 * In other words, must_write follows the verifier's model of the
 * function's behaviour, which is safe to use when states are cleaned and compared.
 */
struct arg_access_info
bpf_helper_stack_access_bytes(struct bpf_verifier_env *env, struct bpf_insn *insn,
			      int arg, int insn_idx)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[insn_idx];
	struct arg_access_info info = {
		.size = U32_MAX,
		.may_read = true,
		.may_write = true,
	};
	const struct bpf_func_proto *fn;
	enum bpf_access_type access_type;
	enum bpf_arg_type at;
	bool exact_size = true;
	u64 size = U32_MAX;

	if (bpf_get_helper_proto(env, insn->imm, &fn) < 0)
		return info;

	at = fn->arg_type[arg];
	access_type = func_arg_access_type(at);

	switch (base_type(at)) {
	case ARG_PTR_TO_MAP_KEY:
	case ARG_PTR_TO_MAP_VALUE: {
		bool is_key = base_type(at) == ARG_PTR_TO_MAP_KEY;
		int i, map_reg;

		for (i = 0; i < arg; i++) {
			if (base_type(fn->arg_type[i]) == ARG_CONST_MAP_PTR)
				break;
		}
		if (i >= arg)
			goto scan_all_maps;

		map_reg = BPF_REG_1 + i;

		if (!(aux->const_reg_map_mask & BIT(map_reg)))
			goto scan_all_maps;

		i = aux->const_reg_vals[map_reg];
		if (i < env->used_map_cnt) {
			/* Bloom-filter peek reads the value buffer. */
			if (!is_key && insn->imm == BPF_FUNC_map_peek_elem &&
			    env->used_maps[i]->map_type == BPF_MAP_TYPE_BLOOM_FILTER)
				access_type = BPF_READ;
			size = is_key ? env->used_maps[i]->key_size
				      : env->used_maps[i]->value_size;
			goto out;
		}
scan_all_maps:
		/*
		 * Map pointer is not known at this call site (e.g. different
		 * maps on merged paths).  Conservatively return the largest
		 * key_size or value_size across all maps used by the program.
		 * This is only an upper bound, so it cannot establish a definite
		 * write. Map-dependent argument types can also turn an output
		 * into an input, so conservatively retain a read dependency.
		 */
		exact_size = false;
		access_type |= BPF_READ;
		size = is_key ? env->max_key_size : env->max_value_size;
		if (!size)
			return info;
		goto out;
	}
	case ARG_PTR_TO_MEM:
		if (at & MEM_FIXED_SIZE) {
			size = fn->arg_size[arg];
			goto out;
		}
		if (arg + 1 < ARRAY_SIZE(fn->arg_type) &&
		    arg_type_is_mem_size(fn->arg_type[arg + 1])) {
			int size_reg = BPF_REG_1 + arg + 1;

			if (aux->const_reg_mask & BIT(size_reg)) {
				size = aux->const_reg_vals[size_reg];
				goto out;
			}
		}
		/* Preserve access directions even when the extent is unknown. */
		goto out;
	case ARG_PTR_TO_DYNPTR:
		size = BPF_DYNPTR_SIZE;
		break;
	case ARG_PTR_TO_STACK:
		/*
		 * Only used by bpf_calls_callback() helpers. The helper itself
		 * doesn't access stack. The callback subprog does and it's
		 * analyzed separately.
		 */
		return (struct arg_access_info) {};
	case ARG_ANYTHING:
		/*
		 * A number that the program is free to choose. bpf_probe_read_kernel() and
		 * the like may read what it points to. check_func_arg() does not look at
		 * the number: do_check() keeps what it knows about the stack over the call.
		 */
		info.may_write = false;
		return info;
	default:
		return info;
	}
out:
	info.size = min_t(u64, size, U32_MAX);
	info.may_read = !!(access_type & BPF_READ);
	info.may_write = !!(access_type & BPF_WRITE);
	info.must_write = info.may_write && exact_size && info.size != U32_MAX;
	/* Generic unprivileged outputs retain prior initialization state. */
	if (!env->allow_uninit_stack && arg_type_is_raw_mem(at)) {
		info.may_read = true;
		info.must_write = false;
	}
	return info;
}

bool bpf_insn_is_iter_next(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_call_arg_meta meta;

	return bpf_pseudo_kfunc_call(insn) &&
	       !bpf_fetch_kfunc_arg_meta(env, insn->imm, insn->off, &meta) &&
	       bpf_is_iter_next_kfunc(&meta);
}

/*
 * Describe a kfunc's stack access through argument slot @arg (0-based).
 * As for helpers, must_write describes destruction of prior verifier state,
 * rather than a guarantee that the callee writes every byte at runtime.
 */
struct arg_access_info
bpf_kfunc_stack_access_bytes(struct bpf_verifier_env *env, struct bpf_insn *insn,
			     int arg, int insn_idx)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[insn_idx];
	struct arg_access_info info = {
		.size = U32_MAX,
		.may_read = true,
		.may_write = true,
	};
	struct bpf_call_arg_meta meta;
	const struct btf_param *args;
	const struct btf_type *t, *ref_t;
	const struct btf *btf;
	u32 i, slot, nargs, type_size;
	u64 size;

	if (bpf_fetch_kfunc_arg_meta(env, insn->imm, insn->off, &meta) < 0)
		return info;

	btf = meta.btf;
	args = btf_params(meta.func_proto);
	nargs = btf_type_vlen(meta.func_proto);

	/*
	 * @arg is an argument slot and a 16-byte parameter takes two of them,
	 * so walk the parameters to find the one that starts at this slot. A
	 * slot holding the upper eightbyte of such a parameter belongs to no
	 * pointer, and neither does a slot past the last parameter.
	 */
	for (i = 0, slot = 0; i < nargs && slot < arg; i++)
		slot += btf_arg_slots(btf_type_skip_modifiers(btf, args[i].type, NULL));
	if (i >= nargs || slot != arg)
		return (struct arg_access_info) {};

	t = btf_type_skip_modifiers(btf, args[i].type, NULL);
	if (!btf_type_is_ptr(t))
		return (struct arg_access_info) {};

	/* dynptr: fixed 16-byte on-stack representation */
	if (is_kfunc_arg_dynptr(btf, &args[i])) {
		size = BPF_DYNPTR_SIZE;
		goto out;
	}

	/* ptr + __sz/__szk pair: the size follows the pointer */
	if (i + 1 < nargs &&
	    (btf_param_match_suffix(btf, &args[i + 1], "__sz") ||
	     btf_param_match_suffix(btf, &args[i + 1], "__szk"))) {
		int size_reg = BPF_REG_1 + arg + 1;

		if (size_reg <= MAX_BPF_FUNC_REG_ARGS &&
		    (aux->const_reg_mask & BIT(size_reg))) {
			size = aux->const_reg_vals[size_reg];
			goto out;
		}
		/* Unknown size: the read may extend anywhere up to the frame top. */
		return info;
	}

	/* fixed-size pointed-to type: resolve via BTF */
	ref_t = btf_type_skip_modifiers(btf, t->type, NULL);
	if (!IS_ERR(btf_resolve_size(btf, ref_t, &type_size))) {
		size = type_size;
		goto out;
	}

	return info;
out:
	info.size = min_t(u64, size, U32_MAX);
	/* KF_ITER_NEW kfuncs initialize the iterator state at arg 0 */
	if (arg == 0 && meta.kfunc_flags & KF_ITER_NEW)
		info.may_read = false;
	if (is_kfunc_arg_uninit(btf, &args[i]) &&
	    (is_kfunc_arg_dynptr(btf, &args[i]) || env->allow_uninit_stack))
		info.may_read = false;
	info.must_write = !info.may_read && info.size != U32_MAX;
	return info;
}

/*
 * Called before dead code elimination, some subprograms may be genuinely unreachable.
 * Suppress diagnostics so callers can use a conservative result on error.
 * The main pass would report errors for reachable subprograms.
 */
static bool try_btf_prepare_func_args(struct bpf_verifier_env *env, int subprog)
{
	struct bpf_prog *prog = env->prog;
	u32 log_level = env->log.level;
	int err;

	if (!prog->aux->func_info || !prog->aux->func_info[subprog].type_id)
		return false;

	env->log.level = 0;
	err = btf_prepare_func_args(env, subprog);
	env->log.level = log_level;
	return !err;
}

/* Prepare argument metadata for liveness; R1-R5 of the main program are handled separately. */
static void prepare_subprog_args(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub;
	struct bpf_insn *insn;
	int i, j, cnt;

	for (i = 0; i < env->subprog_cnt; i++) {
		sub = &env->subprog_info[i];
		if (sub->main && !bpf_prog_has_args(env->prog))
			continue;
		if (!sub->main && !try_btf_prepare_func_args(env, i) && bpf_subprog_is_global(env, i))
			/* Keep all argument registers live if the prototype is unavailable. */
			sub->arg_slot_cnt = MAX_BPF_FUNC_REG_ARGS;
		if (!sub->main && bpf_subprog_is_global(env, i))
			continue;
		cnt = 0;
		for (j = sub->start; j < (sub + 1)->start; j++) {
			insn = &env->prog->insnsi[j];
			if (is_stack_arg_ldx(insn))
				cnt = max(cnt, insn->off / BPF_REG_SIZE);
		}
		sub->stack_args_from_code = true;
		sub->code_stack_args = min(cnt, MAX_STACK_ARG_SLOTS);
		/* incoming + max outgoing. Calls add the latter. */
		sub->stack_arg_cnt = sub->code_stack_args;
		if (env->prog->aux->func_info_aux)
			env->prog->aux->func_info_aux[i].stack_args = sub->code_stack_args;
	}
}

/*
 * Derive stack effects for a global subprog's argument slot @arg (0-based)
 * from its declared type, matching the main pass's argument checks.
 */
struct arg_access_info
bpf_global_subprog_stack_access_bytes(struct bpf_verifier_env *env, struct bpf_insn *insn,
				      int arg, int insn_idx)
{
	struct arg_access_info info = {
		.size = U32_MAX,
		.may_read = true,
		.may_write = true,
	};
	struct bpf_subprog_info *sub;
	int callee;

	callee = bpf_find_subprog(env, insn_idx + insn->imm + 1);
	if (callee < 0)
		return info;
	sub = subprog_info(env, callee);
	if (!try_btf_prepare_func_args(env, callee))
		return info;

	switch (base_type(sub->args[arg].arg_type)) {
	case ARG_UNUSED:	/* Not an argument slot. */
	case ARG_SCALAR:	/* A scalar, the callee can't dereference it. */
		return (struct arg_access_info) {};
	case ARG_PTR_TO_BTF_ID:
		/*
		 * Trusted arguments cannot be stack pointers.
		 * Untrusted arguments use ARG_IGNORE:
		 * probe reads need no caller stack state, writes are prohibited.
		 */
		return (struct arg_access_info) {};
	case ARG_PTR_TO_MEM:
		/* mem_size is zero for untrusted pointers of unknown size. */
		if (sub->args[arg].mem_size) {
			info.size = sub->args[arg].mem_size;
			info.must_write = true;
		}
		return info;
	case ARG_PTR_TO_DYNPTR:
		/* The callee may adjust the view, but cannot reinitialize the dynptr. */
		info.size = BPF_DYNPTR_SIZE;
		return info;
	default:
		return info;
	}
}

/* check special kfuncs and return:
 *  1  - not fall-through to 'else' branch, continue verification
 *  0  - fall-through to 'else' branch
 * < 0 - not fall-through to 'else' branch, return error
 */
static int check_special_kfunc(struct bpf_verifier_env *env, struct bpf_call_arg_meta *meta,
			       struct bpf_reg_state *regs, const struct btf_type *ptr_type,
			       struct btf *desc_btf)
{
	struct btf_struct_meta *struct_meta;
	const struct btf_type *ret_t;
	int err = 0;

	if (meta->btf != btf_vmlinux)
		return 0;

	if (is_bpf_obj_new_kfunc(meta->func_id) || is_bpf_percpu_obj_new_kfunc(meta->func_id)) {
		struct btf *ret_btf;
		u32 ret_btf_id;

		if (is_bpf_obj_new_kfunc(meta->func_id) && !bpf_global_ma_set)
			return -ENOMEM;

		if (((u64)(u32)meta->arg_constant.value) != meta->arg_constant.value) {
			verbose(env, "local type ID argument must be in range [0, U32_MAX]\n");
			return -EINVAL;
		}

		ret_btf = env->prog->aux->btf;
		ret_btf_id = meta->arg_constant.value;

		/* This may be NULL due to user not supplying a BTF */
		if (!ret_btf) {
			verbose(env, "bpf_obj_new/bpf_percpu_obj_new requires prog BTF\n");
			return -EINVAL;
		}

		ret_t = btf_type_by_id(ret_btf, ret_btf_id);
		if (!ret_t || !__btf_type_is_struct(ret_t)) {
			verbose(env, "bpf_obj_new/bpf_percpu_obj_new type ID argument must be of a struct\n");
			return -EINVAL;
		}

		if (is_bpf_percpu_obj_new_kfunc(meta->func_id)) {
			if (ret_t->size > BPF_GLOBAL_PERCPU_MA_MAX_SIZE) {
				verbose(env, "bpf_percpu_obj_new type size (%d) is greater than %d\n",
					ret_t->size, BPF_GLOBAL_PERCPU_MA_MAX_SIZE);
				return -EINVAL;
			}

			if (!bpf_global_percpu_ma_set) {
				mutex_lock(&bpf_percpu_ma_lock);
				if (!bpf_global_percpu_ma_set) {
					/* Charge memory allocated with bpf_global_percpu_ma to
					 * root memcg. The obj_cgroup for root memcg is NULL.
					 */
					err = bpf_mem_alloc_percpu_init(&bpf_global_percpu_ma, NULL);
					if (!err)
						bpf_global_percpu_ma_set = true;
				}
				mutex_unlock(&bpf_percpu_ma_lock);
				if (err)
					return err;
			}

			mutex_lock(&bpf_percpu_ma_lock);
			err = bpf_mem_alloc_percpu_unit_init(&bpf_global_percpu_ma, ret_t->size);
			mutex_unlock(&bpf_percpu_ma_lock);
			if (err)
				return err;
		}

		struct_meta = btf_find_struct_meta(ret_btf, ret_btf_id);
		if (is_bpf_percpu_obj_new_kfunc(meta->func_id)) {
			if (!btf_type_is_scalar_struct(env, ret_btf, ret_t)) {
				verbose(env, "bpf_percpu_obj_new type ID argument must be of a struct of scalars\n");
				return -EINVAL;
			}

			if (struct_meta) {
				verbose(env, "bpf_percpu_obj_new type ID argument must not contain special fields\n");
				return -EINVAL;
			}
		}

		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_BTF_ID | MEM_ALLOC;
		regs[BPF_REG_0].btf = ret_btf;
		regs[BPF_REG_0].btf_id = ret_btf_id;
		if (is_bpf_percpu_obj_new_kfunc(meta->func_id))
			regs[BPF_REG_0].type |= MEM_PERCPU;

		err = record_call_fixup(env, ret_t->size, struct_meta);
		if (err)
			return err;
	} else if (is_bpf_refcount_acquire_kfunc(meta->func_id)) {
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_BTF_ID | MEM_ALLOC;
		regs[BPF_REG_0].btf = meta->arg_btf;
		regs[BPF_REG_0].btf_id = meta->arg_btf_id;

		/* The call reads only the offset of the refcount. The other fields can differ. */
		struct_meta = btf_find_struct_meta(meta->arg_btf, meta->arg_btf_id);
		err = record_call_fixup(env, struct_meta->record->refcount_off,
					cur_aux(env)->kptr_struct_meta ?: struct_meta);
		if (err)
			return err;
	} else if (is_list_node_type(ptr_type)) {
		struct btf_field *field = meta->arg_list_head.field;

		mark_reg_graph_node(regs, BPF_REG_0, &field->graph_root);
	} else if (is_rbtree_node_type(ptr_type)) {
		struct btf_field *field = meta->arg_rbtree_root.field;

		mark_reg_graph_node(regs, BPF_REG_0, &field->graph_root);
	} else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_cast_to_kern_ctx])) {
		mark_reg_known_zero(env, regs, BPF_REG_0);
		regs[BPF_REG_0].type = PTR_TO_BTF_ID | PTR_TRUSTED;
		regs[BPF_REG_0].btf = desc_btf;
		regs[BPF_REG_0].btf_id = meta->ret_btf_id;
	} else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_rdonly_cast])) {
		ret_t = btf_type_by_id(desc_btf, meta->arg_constant.value);
		if (!ret_t) {
			verbose(env, "Unknown type ID %lld passed to kfunc bpf_rdonly_cast\n",
				meta->arg_constant.value);
			return -EINVAL;
		} else if (btf_type_is_struct(ret_t)) {
			mark_reg_known_zero(env, regs, BPF_REG_0);
			regs[BPF_REG_0].type = PTR_TO_BTF_ID | PTR_UNTRUSTED;
			regs[BPF_REG_0].btf = desc_btf;
			regs[BPF_REG_0].btf_id = meta->arg_constant.value;
		} else if (btf_type_is_void(ret_t)) {
			mark_reg_known_zero(env, regs, BPF_REG_0);
			regs[BPF_REG_0].type = PTR_TO_MEM | MEM_RDONLY | PTR_UNTRUSTED;
			regs[BPF_REG_0].mem_size = 0;
		} else {
			verbose(env,
				"kfunc bpf_rdonly_cast type ID argument must be of a struct or void\n");
			return -EINVAL;
		}
	} else if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_slice]) ||
		   is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_slice_rdwr])) {
		enum bpf_type_flag type_flag = get_dynptr_type_flag(meta->dynptr.type);

		mark_reg_known_zero(env, regs, BPF_REG_0);

		if (!meta->arg_constant.found) {
			verifier_bug(env, "bpf_dynptr_slice(_rdwr) no constant size");
			return -EFAULT;
		}

		regs[BPF_REG_0].mem_size = meta->arg_constant.value;

		/* PTR_MAYBE_NULL will be added when is_kfunc_ret_null is checked */
		regs[BPF_REG_0].type = PTR_TO_MEM | type_flag;

		if (is_kfunc_call(meta, special_kfunc_list[KF_bpf_dynptr_slice])) {
			regs[BPF_REG_0].type |= MEM_RDONLY;
		} else {
			/* this will set env->seen_direct_write to true */
			if (!may_access_direct_pkt_data(env, NULL, BPF_WRITE)) {
				verbose(env, "the prog does not allow writes to packet data\n");
				return -EINVAL;
			}
		}

		if (!meta->dynptr.id) {
			verifier_bug(env, "no dynptr id");
			return -EFAULT;
		}
		regs[BPF_REG_0].parent_id = meta->dynptr.id;
		regs[BPF_REG_0].buf = meta->slice_buf;
		if (meta->slice_buf.size)
			env->seen_stack_slice = true;
	} else {
		return 0;
	}

	return 1;
}

static int check_unwound_value(struct bpf_verifier_env *env, int regno, const char *reg_name);
static int push_unwind_edge(struct bpf_verifier_env *env, enum bpf_site_kind kind);

/*
 * Does freeing an object of this type run code that a program may not call under a lock? The
 * destructors of a list head and of an rb root take the bpf_spin_lock in the object, and the
 * destructor of a kptr releases another object. No other field runs code when it is freed.
 */
bool bpf_obj_free_runs_dtor(const struct btf *btf, u32 btf_id)
{
	const struct btf_struct_meta *meta = btf_find_struct_meta(btf, btf_id);

	return meta && btf_record_has_field(meta->record,
					    BPF_GRAPH_ROOT | BPF_KPTR_REF | BPF_KPTR_PERCPU);
}

static int check_kfunc_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
			    int *insn_idx_p)
{
	bool sleepable, rcu_lock, rcu_unlock, preempt_disable, preempt_enable, nmi_prog;
	struct bpf_reg_state *regs = cur_regs(env), unwound_r0;
	const char *func_name, *ptr_type_name;
	const struct btf_type *t, *ptr_type;
	struct bpf_call_arg_meta meta;
	struct bpf_insn_aux_data *insn_aux;
	struct btf_struct_meta *struct_meta;
	const char *operation;
	int err, insn_idx = *insn_idx_p;
	u32 i, proto_slots, ptr_type_id, ret_nregs = 1;
	struct bpf_kfunc_desc *desc;
	struct btf *desc_btf;
	int id;

	if (!insn->imm) {
		verbose(env, "invalid kernel function call not eliminated in verifier pass\n");
		return -EINVAL;
	}

	err = bpf_fetch_kfunc_arg_meta(env, insn->imm, insn->off, &meta);
	if (!err && env->main_cnt > 1 && !btf_kfunc_is_allowed(meta.btf, meta.func_id, env->prog))
		err = -EACCES;
	if (err == -EACCES && meta.func_name) {
		verbose(env, "calling kernel function %s is not allowed\n", meta.func_name);
		operation = bpf_diag_fmt(env, "kfunc %s", meta.func_name);
		bpf_diag_policy(
			env, insn_idx, operation, "this program cannot call the kfunc",
			"Use a kfunc allowed for this program type and attach point, or change the program context.");
	}
	if (err)
		return err;
	desc_btf = meta.btf;
	func_name = meta.func_name;
	insn_aux = &env->insn_aux_data[insn_idx];

	desc = find_kfunc_desc(env, insn->imm, insn->off);
	if (!desc) {
		verifier_bug(env, "kfunc descriptor not found for func_id %u", insn->imm);
		return -EFAULT;
	}
	meta.fn = &desc->proto;


	if (!insn->off &&
	    (insn->imm == special_kfunc_list[KF_bpf_res_spin_lock] ||
	     insn->imm == special_kfunc_list[KF_bpf_res_spin_lock_irqsave])) {
		struct bpf_verifier_state *branch;
		struct bpf_reg_state *regs;

		branch = push_stack(env, env->insn_idx + 1, env->insn_idx, false);
		if (IS_ERR(branch)) {
			verbose(env, "failed to push state for failed lock acquisition\n");
			return PTR_ERR(branch);
		}

		regs = branch->frame[branch->curframe]->regs;

		/* Clear r0-r5 registers in forked state */
		for (i = 0; i < CALLER_SAVED_REGS; i++)
			bpf_mark_reg_not_init(env, &regs[caller_saved[i]]);

		/* The kfunc returns int, the upper half of r0 is not known */
		mark_reg_unknown(env, regs, BPF_REG_0);
		reg_set_srange32(&regs[BPF_REG_0], -MAX_ERRNO, -1);
		reg_bounds_sync(&regs[BPF_REG_0]);
	} else if (!insn->off && insn->imm == special_kfunc_list[KF___bpf_trap]) {
		verbose(env, "unexpected __bpf_trap() due to uninitialized variable?\n");
		return -EFAULT;
	}

	if (is_kfunc_destructive(&meta) && !capable(CAP_SYS_BOOT)) {
		verbose(env, "destructive kfunc calls require CAP_SYS_BOOT capability\n");
		operation = bpf_diag_fmt(env, "destructive kfunc %s", meta.func_name);
		bpf_diag_policy(
			env, insn_idx, operation, "destructive kfuncs require CAP_SYS_BOOT",
			"Load the program with CAP_SYS_BOOT, or avoid destructive kfuncs.");
		return -EACCES;
	}

	if (is_kfunc_perfmon(&meta) && !env->allow_ptr_leaks) {
		verbose(env, "%s is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
			func_name);
		operation = bpf_diag_fmt(env, "kfunc %s", func_name);
		bpf_diag_policy(env, insn_idx, operation, "the kfunc requires CAP_PERFMON",
				"Load the program with CAP_PERFMON, or avoid the kfunc.");
		return -EPERM;
	}

	sleepable = bpf_is_kfunc_sleepable(&meta);
	if (sleepable && !in_sleepable_context(env)) {
		const char *suggestion;

		if (in_sleepable(env)) {
			verbose(env, "kernel func %s is sleepable within %s\n",
				func_name, non_sleepable_context_description(env));
			suggestion = "Move the kfunc call outside the critical section, or use a non-sleepable kfunc.";
		} else {
			verbose(env, "program must be sleepable to call sleepable kfunc %s\n",
				func_name);
			suggestion = "Mark the program sleepable if the program type allows it, or use a non-sleepable kfunc.";
		}
		operation = bpf_diag_fmt(env, "sleepable kfunc %s", func_name);
		bpf_diag_ctx_forbidden(env, insn_idx, operation, suggestion);
		return -EACCES;
	}

	/* Track non-sleepable context for kfuncs, same as for helpers. */
	if (!in_sleepable_context(env))
		insn_aux->non_sleepable = true;

	/* Check the arguments */
	err = check_func_args(env, &meta, insn_idx);
	if (err < 0)
		return err;

	err = mark_raw_stack(env, &meta, insn_idx);
	if (err)
		return err;

	nmi_prog = bpf_prog_may_run_in_nmi(env);
	if ((is_bpf_obj_drop_kfunc(meta.func_id) ||
	     is_bpf_percpu_obj_drop_kfunc(meta.func_id)) && nmi_prog) {
		struct_meta = btf_find_struct_meta(meta.arg_btf, meta.arg_btf_id);
		if (struct_meta && btf_record_has_nmi_unsafe_fields(struct_meta->record)) {
			verbose(env, "%s cannot be used in tracing programs on types with NMI unsafe fields\n",
				func_name);
			return -EINVAL;
		}
	}

	/*
	 * bpf_percpu_obj_new() refuses a type that has special fields, so no such object exists.
	 * A program can still take the pointer out of a __percpu_kptr field, where it is NULL.
	 */
	if (is_bpf_percpu_obj_drop_kfunc(meta.func_id) &&
	    btf_find_struct_meta(meta.arg_btf, meta.arg_btf_id)) {
		verbose(env, "bpf_percpu_obj_drop type must not contain special fields\n");
		return -EINVAL;
	}

	if (is_bpf_rbtree_add_kfunc(meta.func_id)) {
		/*
		 * When the comparator unwinds, the kfunc drops the node at its unwind label. That
		 * runs the destructors of its fields, so the rule of bpf_obj_drop() above applies.
		 * Reject a comparator that unwinds, and mark any other so that it is not cancelled.
		 */
		if (nmi_prog) {
			struct_meta = btf_find_struct_meta(meta.arg_btf, meta.arg_btf_id);
			if (struct_meta && btf_record_has_nmi_unsafe_fields(struct_meta->record)) {
				if (bpf_subprog_unwinds(&env->subprog_info[meta.subprogno])) {
					verbose(env,
						"%s with a comparator that unwinds cannot be used in tracing programs on types with NMI unsafe fields\n",
						func_name);
					return -EINVAL;
				}
				err = subprog_cannot_unwind(env, meta.subprogno);
				if (err)
					return err;
			}
		}
		/*
		 * The drop runs under the lock of the tree, where a program can call nothing that
		 * releases an object, so no destructor of a field may run. A list head's would take
		 * the lock in the node, and bpf_spin_locks of a cpu share one word for irq flags.
		 */
		if (bpf_obj_free_runs_dtor(meta.arg_btf, meta.arg_btf_id)) {
			if (bpf_subprog_unwinds(&env->subprog_info[meta.subprogno])) {
				verbose(env,
					"%s with a comparator that unwinds cannot be used on types with a list head, an rb root or a referenced kptr\n",
					func_name);
				return -EINVAL;
			}
			err = subprog_cannot_unwind(env, meta.subprogno);
			if (err)
				return err;
		}
		err = insn_has_cb_pad(insn) ? check_cb_pad(env, desc->addr, func_name) : 0;
		err = err ?: push_callback_call(env, insn, insn_idx, meta.subprogno,
						set_rbtree_add_callback_state);
		if (err) {
			verbose(env, "kfunc %s#%d failed callback verification\n",
				func_name, meta.func_id);
			return err;
		}
	}

	if (is_bpf_wq_set_callback_kfunc(meta.func_id)) {
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_timer_callback_state);
		if (err) {
			verbose(env, "kfunc %s#%d failed callback verification\n",
				func_name, meta.func_id);
			return err;
		}
	}

	if (is_task_work_add_kfunc(meta.func_id)) {
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_task_work_schedule_callback_state);
		if (err) {
			verbose(env, "kfunc %s#%d failed callback verification\n",
				func_name, meta.func_id);
			return err;
		}
	}

	if (is_call_rcu_kfunc(meta.func_id)) {
		err = push_callback_call(env, insn, insn_idx, meta.subprogno,
					 set_rcu_callback_state);
		if (err) {
			verbose(env, "kfunc %s#%d failed callback verification\n",
				func_name, meta.func_id);
			return err;
		}
	}

	rcu_lock = is_kfunc_bpf_rcu_read_lock(&meta);
	rcu_unlock = is_kfunc_bpf_rcu_read_unlock(&meta);

	preempt_disable = is_kfunc_bpf_preempt_disable(&meta);
	preempt_enable = is_kfunc_bpf_preempt_enable(&meta);

	if (rcu_lock) {
		bpf_pad_note_section(env, BPF_PAD_RCU, true);
		env->cur_state->active_rcu_locks++;
		bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_RCU, true,
					env->cur_state->active_rcu_locks);
	} else if (rcu_unlock) {
		if (env->cur_state->active_rcu_locks == 0) {
			verbose(env, "unmatched rcu read unlock (kernel function %s)\n", func_name);
			bpf_diag_ctx_underflow(
				env, insn_idx, func_name, BPF_DIAG_CONTEXT_RCU,
				"Remove the extra bpf_rcu_read_unlock() call, or ensure this path first enters an RCU read lock region.");
			return -EINVAL;
		}
		bpf_pad_note_section(env, BPF_PAD_RCU, false);
		env->cur_state->active_rcu_locks--;
		release_context_state(env->cur_state);
		bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_RCU, false,
					env->cur_state->active_rcu_locks);
		if (!in_rcu_cs(env))
			invalidate_rcu_protected_refs(env);
	} else if (preempt_disable) {
		bpf_pad_note_section(env, BPF_PAD_PREEMPT, true);
		env->cur_state->active_preempt_locks++;
		bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_PREEMPT, true,
					env->cur_state->active_preempt_locks);
	} else if (preempt_enable) {
		if (env->cur_state->active_preempt_locks == 0) {
			verbose(env, "unmatched attempt to enable preemption (kernel function %s)\n", func_name);
			bpf_diag_ctx_underflow(
				env, insn_idx, func_name, BPF_DIAG_CONTEXT_PREEMPT,
				"Remove the extra bpf_preempt_enable() call, or ensure this path first disables preemption.");
			return -EINVAL;
		}
		bpf_pad_note_section(env, BPF_PAD_PREEMPT, false);
		env->cur_state->active_preempt_locks--;
		release_context_state(env->cur_state);
		bpf_diag_record_context(env, insn_idx, BPF_DIAG_CONTEXT_PREEMPT, false,
					env->cur_state->active_preempt_locks);
		if (!in_rcu_cs(env))
			invalidate_rcu_protected_refs(env);
	}

	if (in_rbtree_lock_required_cb(env) && (rcu_lock || rcu_unlock)) {
		verbose(env, "Calling bpf_rcu_read_{lock,unlock} in unnecessary rbtree callback\n");
		return -EACCES;
	}

	if (is_kfunc_rcu_protected(&meta) && !in_rcu_cs(env)) {
		verbose(env, "kernel func %s requires RCU critical section protection\n", func_name);
		bpf_diag_ctx_required(
			env, insn_idx, func_name, BPF_DIAG_CONTEXT_RCU,
			"Call this kfunc between bpf_rcu_read_lock() and bpf_rcu_read_unlock(), keeping all exit paths balanced.");
		return -EACCES;
	}

	/* In case of release function, we get register number of refcounted
	 * PTR_TO_BTF_ID in bpf_kfunc_arg_meta, do the release now.
	 */
	if (meta.release_regno) {
		err = release_reg(env, &regs[meta.release_regno], false, !!meta.dynptr.id);
		if (err)
			return err;
	}

	if (is_bpf_list_push_kfunc(meta.func_id) || is_bpf_rbtree_add_kfunc(meta.func_id)) {
		id = regs[BPF_REG_2].id;
		struct_meta = btf_find_struct_meta(meta.arg_btf, meta.arg_btf_id);
		err = record_call_fixup(env, regs[BPF_REG_2].var_off.value, struct_meta);
		if (err)
			return err;
		/*
		 * If the comparator unwound, the node is not in the tree and the kfunc has dropped
		 * it. The comparator got the node as a non-owning reference and may have unwound
		 * with it in R0, so all non-owning references are invalidated.
		 */
		if (env->cur_state->unwound) {
			invalidate_non_owning_refs(env);
			err = release_reference(env, id);
			if (err)
				return err;
		} else {
			ref_convert_owning_non_owning(env, id);
		}
	}

	if ((is_kfunc_call(&meta, special_kfunc_list[KF_bpf_dynptr_slice]) ||
	     is_kfunc_call(&meta, special_kfunc_list[KF_bpf_dynptr_slice_rdwr])) &&
	    dynptr_slice_may_be_buffer(meta.dynptr.type)) {
		struct bpf_reg_state *buf = &regs[BPF_REG_3];

		if (buf->type == PTR_TO_STACK) {
			meta.slice_buf.frameno = buf->frameno;
			meta.slice_buf.off = reg_smin(buf);
			meta.slice_buf.size = reg_smax(buf) - reg_smin(buf) +
					      meta.arg_constant.value;
		} else if (base_type(buf->type) == PTR_TO_MEM) {
			/* a slice is the buffer of the next one */
			meta.slice_buf = buf->buf;
		}
	}

	/* bpf_throw() is never called. The frame is cancelled here, see unwind_frame(). */
	if (meta.func_id == special_kfunc_list[KF_bpf_throw]) {
		err = check_unwound_value(env, BPF_REG_1, "R1");
		err = err ?: push_unwind_edge(env, BPF_SITE_THROW);
		return err ?: PROCESS_BPF_EXIT;
	}

	bpf_diag_record_caller_saved(env, regs);
	/* The callback unwound: keep its R0, see check_helper_call(). */
	if (env->cur_state->unwound) {
		unwound_r0 = regs[BPF_REG_0];
		ret_nregs = 0;
	} else {
		bpf_diag_mod_begin(env, &regs[BPF_REG_0], NULL, BPF_DIAG_MOD_WRITE);
	}
	for (i = 0; i < CALLER_SAVED_REGS; i++) {
		u32 regno = caller_saved[i];

		bpf_mark_reg_not_init(env, &regs[regno]);
	}
	invalidate_outgoing_stack_args(env, cur_func(env));
	if (env->cur_state->unwound) {
		regs[BPF_REG_0] = unwound_r0;
		goto unwound;
	}

	/* Check return type */
	t = btf_type_skip_modifiers(desc_btf, meta.func_proto->type, NULL);

	if (is_kfunc_acquire(&meta) && !btf_type_is_struct_ptr(meta.btf, t)) {
		if (meta.btf != btf_vmlinux ||
		    (!is_bpf_obj_new_kfunc(meta.func_id) &&
		     !is_bpf_percpu_obj_new_kfunc(meta.func_id) &&
		     !is_bpf_refcount_acquire_kfunc(meta.func_id))) {
			verbose(env, "acquire kernel function does not return PTR_TO_BTF_ID\n");
			return -EINVAL;
		}
	}

	if (btf_type_is_scalar(t)) {
		ret_nregs = mark_kfunc_ret_regs(env, regs, t->size);
		if (meta.btf == btf_vmlinux && (meta.func_id == special_kfunc_list[KF_bpf_res_spin_lock] ||
		    meta.func_id == special_kfunc_list[KF_bpf_res_spin_lock_irqsave]))
			__mark_reg_const_zero(&regs[BPF_REG_0]);
	} else if (btf_type_is_struct(t)) {
		struct btf_member_path path = {};
		const char *member_note = "";

		/*
		 * The returned struct comes back as raw register bits modeled
		 * as an unknown scalar, so a pointer member would be laundered
		 * into a scalar and escape provenance and reference tracking.
		 * Only scalars and arena pointers are allowed; see
		 * btf_validate_return_type() in btf.c for why an arena pointer
		 * is safe here.
		 */
		if (!btf_struct_member_walk(env, desc_btf, t,
					    BTF_MEMBER_SCALAR | BTF_MEMBER_ARENA_PTR, 0, &path)) {
			verbose(env,
				"kernel function %s returns %s %s that is not composed of scalars or arena pointers\n",
				func_name, btf_type_str(t),
				btf_name_by_offset(desc_btf, t->name_off));
			if (path.too_deep) {
				member_note = bpf_diag_fmt(
					env, " It nests structs more than %d levels deep.",
					BTF_MEMBER_MAX_DEPTH);
			} else if (path.depth) {
				char bad_name[BTF_MEMBER_PATH_LEN];

				btf_member_path_str(desc_btf, &path, bad_name, sizeof(bad_name));
				if (!path.bad_type) {
					verbose(env, "member '%s' is a zero-length array\n",
						bad_name);
					member_note = bpf_diag_fmt(
						env, " Its member '%s' is a zero-length array.",
						bad_name);
				} else {
					verbose(env, "member '%s' has type %s\n", bad_name,
						btf_type_str(path.bad_type));
					member_note = bpf_diag_fmt(
						env,
						" Its member '%s' is %s, not a scalar or an arena pointer.",
						bad_name, btf_type_str(path.bad_type));
				}
			}
			bpf_diag_program_structure(
				env, insn_idx, "unsupported kernel function return type",
				"Call a kernel function that returns only scalars or arena pointers by value.",
				"%s() returns %s %s by value.%s "
				"Only kfuncs returning scalar values or arena pointers, or "
				"structures composed of scalar values or arena pointers are "
				"supported.",
				func_name, btf_type_str(t),
				btf_name_by_offset(desc_btf, t->name_off), member_note);
			return -EINVAL;
		}
		ret_nregs = mark_kfunc_ret_regs(env, regs, t->size);
	} else if (btf_type_is_ptr(t)) {
		ptr_type = btf_type_skip_modifiers(desc_btf, t->type, &ptr_type_id);
		err = check_special_kfunc(env, &meta, regs, ptr_type, desc_btf);
		if (err) {
			if (err < 0)
				return err;
		} else if (btf_type_is_void(ptr_type)) {
			/* kfunc returning 'void *' is equivalent to returning scalar */
			if (!env->allow_ptr_leaks) {
				verbose(env,
					"%s is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
					func_name);
				return -EPERM;
			}
			mark_reg_unknown(env, regs, BPF_REG_0);
		} else if (!__btf_type_is_struct(ptr_type)) {
			if (!meta.ret_mem.found) {
				__u32 sz;

				if (!IS_ERR(btf_resolve_size(desc_btf, ptr_type, &sz))) {
					meta.ret_mem.found = true;
					meta.ret_mem.size = sz;
					meta.r0_rdonly = true;
				}

				if (meta.func_id == special_kfunc_list[KF_bpf_session_cookie])
					meta.r0_rdonly = false;
			}
			if (!meta.ret_mem.found) {
				ptr_type_name = btf_name_by_offset(desc_btf,
								   ptr_type->name_off);
				verbose(env,
					"kernel function %s returns pointer type %s %s is not supported\n",
					func_name,
					btf_type_str(ptr_type),
					ptr_type_name);
				return -EINVAL;
			}

			mark_reg_known_zero(env, regs, BPF_REG_0);
			regs[BPF_REG_0].type = PTR_TO_MEM;
			regs[BPF_REG_0].mem_size = meta.ret_mem.size;

			if (meta.r0_rdonly)
				regs[BPF_REG_0].type |= MEM_RDONLY;

			/* Ensures we don't access the memory after a release_reference() */
			if (meta.ref_obj.id) {
				err = validate_ref_obj(env, &meta.ref_obj);
				if (err)
					return err;
				regs[BPF_REG_0].parent_id = meta.ref_obj.id;
			}

			if (is_kfunc_rcu_protected(&meta))
				regs[BPF_REG_0].type |= MEM_RCU;
		} else {
			enum bpf_reg_type type = PTR_TO_BTF_ID;

			if (meta.func_id == special_kfunc_list[KF_bpf_get_kmem_cache])
				type |= PTR_UNTRUSTED;
			else if (is_kfunc_rcu_protected(&meta) ||
				 (bpf_is_iter_next_kfunc(&meta) &&
				  (get_iter_from_state(env->cur_state, &meta)
					   ->type & MEM_RCU))) {
				/*
				 * If the iterator's constructor (the _new
				 * function e.g., bpf_iter_task_new) has been
				 * annotated with BPF kfunc flag
				 * KF_RCU_PROTECTED and was called within a RCU
				 * read-side critical section, also propagate
				 * the MEM_RCU flag to the pointer returned from
				 * the iterator's next function (e.g.,
				 * bpf_iter_task_next).
				 */
				type |= MEM_RCU;
			} else {
				/*
				 * Any PTR_TO_BTF_ID that is returned from a BPF
				 * kfunc should by default be treated as
				 * implicitly trusted.
				 */
				type |= PTR_TRUSTED;
			}

			mark_reg_known_zero(env, regs, BPF_REG_0);
			regs[BPF_REG_0].btf = desc_btf;
			regs[BPF_REG_0].type = type;
			regs[BPF_REG_0].btf_id = ptr_type_id;
			if (iter_next_borrows_struct(&meta) && !(type & MEM_RCU))
				regs[BPF_REG_0].parent_id = meta.ref_obj.id;
		}

		if (is_kfunc_ret_null(&meta)) {
			regs[BPF_REG_0].type |= PTR_MAYBE_NULL;
			/* For mark_ptr_or_null_reg, see 93c230e3f5bd6 */
			regs[BPF_REG_0].id = bpf_new_id(env);
		}
		if (is_kfunc_acquire(&meta)) {
			id = acquire_reference(env, insn_idx, 0);
			if (id < 0)
				return id;
			regs[BPF_REG_0].id = id;
			bpf_pad_note_acquire(env, &regs[BPF_REG_0]);
		} else if (is_rbtree_node_type(ptr_type) || is_list_node_type(ptr_type)) {
			ref_set_non_owning(env, &regs[BPF_REG_0]);
		}

		if (reg_may_point_to_spin_lock(&regs[BPF_REG_0]) && !regs[BPF_REG_0].id)
			regs[BPF_REG_0].id = bpf_new_id(env);
	} else if (btf_type_is_void(t)) {
		if (meta.btf == btf_vmlinux) {
			if (is_bpf_obj_drop_kfunc(meta.func_id) ||
			    is_bpf_percpu_obj_drop_kfunc(meta.func_id)) {
				struct_meta = btf_find_struct_meta(meta.arg_btf, meta.arg_btf_id);
				err = record_call_fixup(env, 0, struct_meta);
				if (err)
					return err;
			}
		}
	}

unwound:
	if (is_kfunc_dynptr_write(&meta) ?
	    dynptr_write_changes_pkt_data(meta.dynptr_write_type) :
	    bpf_is_kfunc_pkt_changing(&meta))
		clear_all_pkt_pointers(env);

	/*
	 * These kfuncs write to the head of the skb in place if what they write
	 * to is linear. Like a direct write that takes bpf_unclone_prologue().
	 */
	if (is_kfunc_dynptr_write(&meta) &&
	    dynptr_write_changes_pkt_data(meta.dynptr_write_type))
		may_access_direct_pkt_data(env, NULL, BPF_WRITE);

	proto_slots = kfunc_abi_slots(&desc->func_model);
	if (proto_slots > MAX_BPF_FUNC_REG_ARGS) {
		struct bpf_func_state *caller = cur_func(env);
		struct bpf_subprog_info *caller_info = &env->subprog_info[caller->subprogno];
		u16 out_stack_arg_cnt = proto_slots - MAX_BPF_FUNC_REG_ARGS;
		u16 stack_arg_cnt = bpf_in_stack_arg_cnt(caller_info) + out_stack_arg_cnt;

		if (stack_arg_cnt > caller_info->stack_arg_cnt)
			caller_info->stack_arg_cnt = stack_arg_cnt;
	}

	/*
	 * Record R0 before process_iter_next_call() snapshots the alternate
	 * iterator path's diagnostic position.
	 */
	if (ret_nregs == 1)
		bpf_diag_mod_end(env);

	if (bpf_is_iter_next_kfunc(&meta)) {
		err = process_iter_next_call(env, insn_idx, &meta);
		if (err)
			return err;
	}

	if (meta.func_id == special_kfunc_list[KF_bpf_session_cookie])
		env->prog->call_session_cookie = true;

	return 0;
}

static bool check_reg_sane_offset_scalar(struct bpf_verifier_env *env,
					 const struct bpf_reg_state *reg,
					 enum bpf_reg_type type)
{
	bool known = tnum_is_const(reg->var_off);
	s64 val = reg->var_off.value;
	s64 smin = reg_smin(reg);

	if (known && val <= -BPF_MAX_VAR_OFF) {
		verbose(env, "math between %s pointer and %lld is not allowed\n",
			reg_type_str(env, type), val);
		return false;
	}

	if (smin == S64_MIN) {
		verbose(env, "math between %s pointer and register with unbounded min value is not allowed\n",
			reg_type_str(env, type));
		return false;
	}

	if (smin <= -BPF_MAX_VAR_OFF) {
		verbose(env, "value %lld makes %s pointer be out of bounds\n",
			smin, reg_type_str(env, type));
		return false;
	}

	return true;
}

/*
 * A far pointer is no error: a state with near offsets gets here, so this one does too.
 * An access through it is unproven or gets a fault handler, see check_load_mem().
 * But a constant offset has to fit in an int.
 */
void bpf_blur_far_offset(struct bpf_verifier_env *env, struct bpf_reg_state *reg)
{
	s64 smin = reg_smin(reg), smax = reg_smax(reg);

	/* an id and a range need an offset that does not wrap around */
	if (reg_is_pkt_pointer(reg) && offset_is_far(reg)) {
		reg->id = bpf_new_id(env);
		reg->range = 0;
	}
	if (reg->type == SCALAR_VALUE || (smin < BPF_MAX_VAR_OFF && smax > -BPF_MAX_VAR_OFF))
		return;
	scalar_set_unknown(scalar_of(reg));
	reg->r64 = cnum64_from_srange(min(smin, BPF_MAX_VAR_OFF - 1),
				      max(smax, 1 - BPF_MAX_VAR_OFF));
	reg_bounds_sync(reg);
}

#define NO_MASK_FITS	1

static int retrieve_ptr_limit(const struct bpf_verifier_env *env,
			      const struct bpf_reg_state *ptr_reg,
			      u32 *alu_limit, bool mask_to_left)
{
	u32 max = 0, ptr_limit = 0;

	switch (ptr_reg->type) {
	case PTR_TO_STACK:
		/* Offset 0 is out-of-bounds, but acceptable start for the
		 * left direction, see BPF_REG_FP. Also, unknown scalar
		 * offset where we would need to deal with min/max bounds is
		 * currently prohibited for unprivileged.
		 */
		max = env->stack_limit + mask_to_left;
		ptr_limit = -ptr_reg->var_off.value;
		break;
	case PTR_TO_MAP_VALUE:
		max = ptr_reg->map_ptr->value_size;
		ptr_limit = mask_to_left ? reg_smin(ptr_reg) : reg_umax(ptr_reg);
		break;
	default:
		return NO_MASK_FITS;
	}

	if (ptr_limit >= max)
		return NO_MASK_FITS;
	*alu_limit = ptr_limit;
	return 0;
}

static bool can_skip_alu_sanitation(const struct bpf_verifier_env *env,
				    const struct bpf_insn *insn)
{
	return env->bypass_spec_v1 || env->path_sensitive ||
		BPF_SRC(insn->code) == BPF_K ||
		cur_aux(env)->nospec;
}

static int update_alu_sanitation_state(struct bpf_insn_aux_data *aux,
				       u32 alu_state, u32 alu_limit)
{
	/* If we arrived here from different branches with different
	 * state or limits to sanitize, then this won't work.
	 */
	if (aux->alu_state &&
	    (aux->alu_state != alu_state ||
	     aux->alu_limit != alu_limit))
		return NO_MASK_FITS;

	/* Corresponding fixup done in do_misc_fixups(). */
	aux->alu_state = alu_state;
	aux->alu_limit = alu_limit;
	return 0;
}

static int sanitize_val_alu(struct bpf_verifier_env *env,
			    struct bpf_insn *insn)
{
	struct bpf_insn_aux_data *aux = cur_aux(env);

	if (can_skip_alu_sanitation(env, insn))
		return 0;

	return update_alu_sanitation_state(aux, BPF_ALU_NON_POINTER, 0);
}

static bool sanitize_needed(u8 opcode)
{
	return opcode == BPF_ADD || opcode == BPF_SUB;
}

struct bpf_sanitize_info {
	struct bpf_insn_aux_data aux;
	bool mask_to_left;
	u64 max_off;
};

static int sanitize_speculative_path(struct bpf_verifier_env *env,
				     const struct bpf_insn *insn,
				     u32 next_idx, u32 curr_idx)
{
	struct bpf_verifier_state *branch;
	struct bpf_reg_state *regs;

	branch = push_stack(env, next_idx, curr_idx, true);
	if (!IS_ERR(branch) && insn) {
		regs = branch->frame[branch->curframe]->regs;
		if (BPF_SRC(insn->code) == BPF_K) {
			mark_reg_unknown(env, regs, insn->dst_reg);
		} else if (BPF_SRC(insn->code) == BPF_X) {
			mark_reg_unknown(env, regs, insn->dst_reg);
			mark_reg_unknown(env, regs, insn->src_reg);
		}
	}
	return PTR_ERR_OR_ZERO(branch);
}

static int sanitize_ptr_alu(struct bpf_verifier_env *env,
			    struct bpf_insn *insn,
			    const struct bpf_reg_state *ptr_reg,
			    const struct bpf_reg_state *off_reg,
			    struct bpf_reg_state *dst_reg,
			    struct bpf_sanitize_info *info,
			    const bool commit_window)
{
	struct bpf_insn_aux_data *aux = commit_window ? cur_aux(env) : &info->aux;
	bool off_is_imm = cnum64_is_const(off_reg->r64);
	bool off_is_neg = reg_smin(off_reg) < 0;
	bool ptr_is_dst_reg = ptr_reg == dst_reg;
	u8 opcode = BPF_OP(insn->code);
	u32 alu_state, alu_limit;
	struct bpf_reg_state tmp;
	int err;

	if (can_skip_alu_sanitation(env, insn))
		return 0;

	if (!commit_window) {
		if (!off_is_imm &&
		    (reg_smin(off_reg) < 0) != (reg_smax(off_reg) < 0))
			return NO_MASK_FITS;

		info->max_off = off_is_neg ? -(u64)reg_smin(off_reg) : reg_umax(off_reg);
		info->mask_to_left = (opcode == BPF_ADD &&  off_is_neg) ||
				     (opcode == BPF_SUB && !off_is_neg);
	}

	err = retrieve_ptr_limit(env, ptr_reg, &alu_limit, info->mask_to_left);
	if (err)
		return err;

	if (commit_window) {
		/* In commit phase we narrow the masking window based on
		 * the observed pointer move after the simulated operation.
		 */
		alu_state = info->aux.alu_state;
		alu_limit = abs(info->aux.alu_limit - alu_limit);
		/*
		 * The mask passes what was checked: it cuts no real offset and adds no other one.
		 * It passes all smaller offsets too. The slots of the stack are not alike.
		 * A stack pointer plus a range gets here if the step makes the sum a constant.
		 */
		if (alu_limit != info->max_off ||
		    (ptr_reg->type == PTR_TO_STACK && !(alu_state & BPF_ALU_IMMEDIATE)))
			return NO_MASK_FITS;
	} else {
		alu_state  = off_is_neg ? BPF_ALU_NEG_VALUE : 0;
		alu_state |= off_is_imm ? BPF_ALU_IMMEDIATE : 0;
		alu_state |= ptr_is_dst_reg ?
			     BPF_ALU_SANITIZE_SRC : BPF_ALU_SANITIZE_DST;
	}

	err = update_alu_sanitation_state(aux, alu_state, alu_limit);
	if (err)
		return err;
	/* If we're in commit phase, we're done here given we already
	 * pushed the truncated dst_reg into the speculative verification
	 * stack.
	 *
	 * Also, when register is a known constant, we rewrite register-based
	 * operation to immediate-based, and thus do not need masking (and as
	 * a consequence, do not need to simulate the zero-truncation either).
	 */
	if (commit_window || off_is_imm)
		return 0;

	/* Simulate and find potential out-of-bounds access under
	 * speculative execution from truncation as a result of
	 * masking when off was not within expected range. If off
	 * sits in dst, then we temporarily need to move ptr there
	 * to simulate dst (== 0) +/-= ptr. Needed, for example,
	 * for cases where we use K-based arithmetic in one direction
	 * and truncated reg-based in the other in order to explore
	 * bad access.
	 */
	if (!ptr_is_dst_reg) {
		tmp = *dst_reg;
		*dst_reg = *ptr_reg;
	}
	err = sanitize_speculative_path(env, NULL, env->insn_idx + 1, env->insn_idx);
	if (err < 0)
		return err;
	if (!ptr_is_dst_reg)
		*dst_reg = tmp;
	return 0;
}

static void sanitize_mark_insn_seen(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *vstate = env->cur_state;

	/* If we simulate paths under speculation, we don't update the
	 * insn as 'seen' such that when we verify unreachable paths in
	 * the non-speculative domain, sanitize_dead_code() can still
	 * rewrite/sanitize them.
	 */
	if (!vstate->speculative)
		env->insn_aux_data[env->insn_idx].seen = env->check_cnt;
}

/*
 * The insn at @idx gets a barrier, and no mask. A fall-through, a jump, a call or a return to
 * @idx runs the barrier first. So it ends a speculative state that comes that way. The other
 * edges have their own barrier, and a speculative state does not take them:
 *
 *	exit of a callback --> call of the helper	barrier at the exit
 *	return --> dead code				see bpf_opt_hard_wire_dead_code_branches()
 */
static void need_nospec(struct bpf_verifier_env *env, u32 idx)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[idx];

	note_pessimized_insn(env, idx);
	aux->nospec = true;
	aux->alu_state = 0;
}

static int sanitize_err(struct bpf_verifier_env *env, int err)
{
	if (err != NO_MASK_FITS)
		return err;
	if (env->cur_state->speculative)
		return -EACCES;
	need_nospec(env, env->insn_idx);
	return 0;
}

/* check that stack access falls within stack limits and that 'reg' doesn't
 * have a variable offset.
 *
 * Variable offset is prohibited for unprivileged mode for simplicity since it
 * requires corresponding support in Spectre masking for stack ALU.  See also
 * retrieve_ptr_limit().
 */
static int check_stack_access_for_ptr_arithmetic(
				struct bpf_verifier_env *env,
				int regno,
				const struct bpf_reg_state *reg,
				int off)
{
	if (!tnum_is_const(reg->var_off)) {
		char tn_buf[48];

		tnum_strn(tn_buf, sizeof(tn_buf), reg->var_off);
		verbose(env, "R%d variable stack access prohibited for !root, var_off=%s off=%d\n",
			regno, tn_buf, off);
		return -EACCES;
	}

	if (off >= 0 || off < -(int)env->stack_limit) {
		verbose(env, "R%d stack pointer arithmetic goes out of range, "
			"prohibited for !root; off=%d\n", regno, off);
		return -EACCES;
	}

	return 0;
}

static int sanitize_check_bounds(struct bpf_verifier_env *env,
				 const struct bpf_insn *insn,
				 struct bpf_reg_state *dst_reg)
{
	u32 dst = insn->dst_reg;

	/* For unprivileged we require that resulting offset must be in bounds
	 * in order to be able to sanitize access later on.
	 */
	if (env->bypass_spec_v1)
		return 0;

	switch (dst_reg->type) {
	case PTR_TO_STACK:
		if (check_stack_access_for_ptr_arithmetic(env, dst, dst_reg,
							  dst_reg->var_off.value))
			return -EACCES;
		break;
	case PTR_TO_MAP_VALUE:
		if (check_map_access(env, dst_reg, argno_from_reg(dst), 0, 1, false, ACCESS_HELPER)) {
			verbose(env, "R%d pointer arithmetic of map value goes out of range, "
				"prohibited for !root\n", dst);
			return -EACCES;
		}
		break;
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}

static void scalar_step_mul(struct scalar *dst, const struct scalar *src)
{
	if (tnum_is_const(src->var_off))
		scalar_step_scale(dst, src->var_off.value);
	else
		scalar_step_reset(dst);
}

static void scalar_step_lsh(struct scalar *dst, const struct scalar *src)
{
	u64 amount = src->var_off.value;

	if (tnum_is_const(src->var_off) && amount < 64)
		scalar_step_scale(dst, 1ULL << amount);
	else
		scalar_step_reset(dst);
}

/* Handles arithmetic on a pointer and a scalar: computes new min/max and var_off.
 * Caller should also handle BPF_MOV case separately.
 * If we return -EACCES, caller may want to try again treating pointer as a
 * scalar.  So we only emit a diagnostic if !env->allow_ptr_leaks.
 */
static int adjust_ptr_min_max_vals(struct bpf_verifier_env *env, struct bpf_insn *insn,
				   u32 ptr_regno, const struct bpf_reg_state *ptr_reg,
				   const struct bpf_reg_state *off_reg)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *regs = state->regs, *dst_reg;
	bool known = tnum_is_const(off_reg->var_off);
	s64 smin_val = reg_smin(off_reg), smax_val = reg_smax(off_reg);
	u64 umin_val = reg_umin(off_reg), umax_val = reg_umax(off_reg);
	struct bpf_sanitize_info info = {};
	u8 opcode = BPF_OP(insn->code);
	u32 dst = insn->dst_reg;
	const char *reason;
	int ret, bounds_ret, min_len;
	bool to_scalar;
	s64 smax;

	dst_reg = &regs[dst];
	/*
	 * Only 64-bit += and -= keep a pointer. Any other op makes a number of it,
	 * which is fine when the program may see values of pointers anyway.
	 */
	to_scalar = opcode != BPF_ADD && opcode != BPF_SUB && env->allow_ptr_leaks;

	if ((known && (smin_val != smax_val || umin_val != umax_val)) ||
	    smin_val > smax_val || umin_val > umax_val) {
		/* Taint dst register if offset had invalid bounds derived from
		 * e.g. dead branches.
		 */
		bpf_mark_reg_unknown(dst_reg);
		return 0;
	}

	if (BPF_CLASS(insn->code) != BPF_ALU64 && !to_scalar) {
		/* 32-bit ALU ops on pointers produce (meaningless) scalars */
		if (env->allow_ptr_leaks) {
			bpf_mark_reg_unknown(dst_reg);
			return 0;
		}

		verbose(env,
			"R%d 32-bit pointer arithmetic prohibited\n",
			dst);
		reason = bpf_diag_fmt(
			env, "R%d holds %s. 32-bit ALU operations on pointers discard pointer tracking, so the verifier cannot keep the result as a safe pointer.",
			ptr_regno, bpf_diag_reg_type_plain(env, ptr_reg->type));
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "32-bit pointer arithmetic", reason,
			"Use a 64-bit ALU instruction with an allowed, bounded scalar offset.");
		return -EACCES;
	}

	if (ptr_reg->type & PTR_MAYBE_NULL) {
		verbose(env, "R%d pointer arithmetic on %s prohibited, null-check it first\n",
			dst, reg_type_str(env, ptr_reg->type));
		reason = bpf_diag_fmt(
			env, "R%d may be NULL (%s). Pointer arithmetic is allowed only after the program proves the pointer is non-NULL on this path.",
			ptr_regno, reg_type_str(env, ptr_reg->type));
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "pointer arithmetic before NULL check", reason,
			"Make sure that a NULL check precedes any arithmetic performed on the pointer.");
		return -EACCES;
	}

	switch (base_type(ptr_reg->type)) {
	case PTR_TO_CTX:
	case PTR_TO_MAP_VALUE:
	case PTR_TO_MAP_KEY:
	case PTR_TO_STACK:
	case PTR_TO_PACKET_META:
	case PTR_TO_PACKET:
	case PTR_TO_TP_BUFFER:
	case PTR_TO_BTF_ID:
	case PTR_TO_MEM:
	case PTR_TO_BUF:
	case PTR_TO_FUNC:
	case CONST_PTR_TO_DYNPTR:
		break;
	case PTR_TO_FLOW_KEYS:
		if (known)
			break;
		fallthrough;
	case CONST_PTR_TO_MAP:
		/* smin_val represents the known value */
		if (known && smin_val == 0 && opcode == BPF_ADD)
			break;
		fallthrough;
	default:
		verbose(env, "R%d pointer arithmetic on %s prohibited\n",
			dst, reg_type_str(env, ptr_reg->type));
		reason = bpf_diag_fmt(
			env, "R%d holds %s. This pointer kind does not allow offset arithmetic.",
			ptr_regno, bpf_diag_reg_type_plain(env, ptr_reg->type));
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "pointer arithmetic is not allowed", reason,
			"Do not change this pointer's offset; use it only in operations accepted for its kind.");
		return -EACCES;
	}

	if (to_scalar) {
		bpf_mark_reg_unknown(dst_reg);
		return 0;
	}

	/* For 'scalar += pointer', dst_reg inherits the complete pointer
	 * register state. Individual fields may be adjusted later by pointer
	 * arithmetic. Callers guarantee that below does not overwrite off_reg.
	 */
	if (dst_reg != ptr_reg)
		*dst_reg = *ptr_reg;
	/* a far pointer that comes back leaves its copies */
	bpf_blur_far_offset(env, dst_reg);

	/*
	 * Accesses to untrusted PTR_TO_MEM are done through probe
	 * instructions, hence no need to track offsets.
	 */
	if (base_type(ptr_reg->type) == PTR_TO_MEM && (ptr_reg->type & PTR_UNTRUSTED))
		return 0;

	if (!check_reg_sane_offset_scalar(env, off_reg, ptr_reg->type)) {
		reason = bpf_diag_fmt(
			env, "The scalar offset used with R%d can be -%u or less.",
			ptr_regno, BPF_MAX_VAR_OFF);
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "pointer offset is not safe", reason,
			"Clamp or bounds-check the scalar offset before applying it to the pointer.");
		return -EINVAL;
	}

	if (sanitize_needed(opcode)) {
		ret = sanitize_err(env, sanitize_ptr_alu(env, insn, ptr_reg, off_reg, dst_reg,
							 &info, false));
		if (ret)
			return ret;
	}

	/*
	 * Pointer types do not carry 32-bit bounds at the moment. Blank r32
	 * only after sanitize_ptr_alu() may have snapshotted dst_reg into a
	 * speculative path: otherwise reg_bounds_sanity_check() might hit some
	 * constraints violations.
	 */
	__mark_scalar32_unbounded(scalar_of(dst_reg));
	min_len = pkt_min_len(ptr_reg);

	switch (opcode) {
	case BPF_ADD:
		/*
		 * dst_reg gets the pointer type and since some positive
		 * integer value was added to the pointer, give it a new 'id'
		 * if it's a PTR_TO_PACKET.
		 * this creates a new 'base' pointer, off_reg (variable) gets
		 * added into the variable offset, and we copy the fixed offset
		 * from ptr_reg.
		 */
		scalar_add(scalar_of(dst_reg), scalar_of(dst_reg), scalar_of(off_reg));
		dst_reg->raw = ptr_reg->raw;
		if (reg_is_pkt_pointer(ptr_reg)) {
			if (!known)
				dst_reg->id = bpf_new_id(env);
			/*
			 * The range is what umax of the pointer may get to, see
			 * check_packet_access(). umax of the addend was added to it
			 * and the pointer moved by that much at most, so the range
			 * holds. Clear it if the addend may be negative: umax says
			 * nothing then. Clear it if umax got to it: it permits no
			 * byte at or after the pointer, and it would only keep equal
			 * states apart in regsafe(). Also clear AT_PKT_END /
			 * BEYOND_PKT_END from prior comparison as any pointer
			 * arithmetic invalidates them.
			 */
			if (dst_reg->range < 0 ||
			    (!known && (smin_val < 0 || reg_umax(dst_reg) >= dst_reg->range)))
				dst_reg->range = 0;
		}
		break;
	case BPF_SUB:
		if (dst_reg != ptr_reg) {
			/* scalar -= pointer.  Creates an unknown scalar */
			verbose(env, "R%d tried to subtract pointer from scalar\n",
				dst);
			reason = bpf_diag_fmt(
				env, "This operation subtracts pointer register R%d from scalar register R%d. "
				"The verifier only tracks pointer-minus-scalar arithmetic for allowed pointer types.",
				ptr_regno, dst);
			bpf_diag_register_type(
				env, env->insn_idx, ptr_regno, "pointer subtracted from scalar", reason,
				"Keep the pointer as the base; only add or subtract bounded scalars when permitted.");
			return -EACCES;
		}
		/* We don't allow subtraction from FP, because (according to
		 * test_verifier.c test "invalid fp arithmetic", JITs might not
		 * be able to deal with it.
		 */
		if (ptr_reg->type == PTR_TO_STACK) {
			verbose(env, "R%d subtraction from stack pointer prohibited\n",
				dst);
			reason = bpf_diag_fmt(
				env, "R%d is a stack pointer. The verifier does not allow BPF_SUB to move stack pointers.",
				ptr_regno);
			bpf_diag_register_type(
				env, env->insn_idx, ptr_regno, "subtraction from stack pointer", reason,
				"Use addition from R10 to form stack addresses within the tracked stack frame.");
			return -EACCES;
		}
		dst_reg->r64 = cnum64_sub(ptr_reg->r64, off_reg->r64);
		dst_reg->var_off = tnum_sub(ptr_reg->var_off, off_reg->var_off);
		dst_reg->raw = ptr_reg->raw;
		if (reg_is_pkt_pointer(ptr_reg)) {
			if (!known)
				dst_reg->id = bpf_new_id(env);
			/*
			 * Clear range if the subtrahend may be negative since
			 * pkt pointer could move past its bounds. A positive
			 * subtrahend moves it backwards keeping positive range
			 * intact. Also clear AT_PKT_END / BEYOND_PKT_END from
			 * prior comparison as arithmetic invalidates them.
			 */
			if ((!known && smin_val < 0) || dst_reg->range < 0)
				dst_reg->range = 0;
		}
		scalar_step_reset(scalar_of(dst_reg));
		break;
	case BPF_AND:
	case BPF_OR:
	case BPF_XOR:
		/* bitwise ops on pointers are troublesome, prohibit. */
		verbose(env, "R%d bitwise operator %s on pointer prohibited\n",
			dst, bpf_alu_string[opcode >> 4]);
		reason = bpf_diag_fmt(
			env, "R%d holds %s. Bitwise operator %s would destroy the pointer value the verifier is tracking.",
			ptr_regno, bpf_diag_reg_type_plain(env, ptr_reg->type),
			bpf_alu_string[opcode >> 4]);
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "bitwise operation on pointer", reason,
			"Do bitwise operations on scalar values, not on pointer-valued registers.");
		return -EACCES;
	default:
		/* other operators (e.g. MUL,LSH) produce non-pointer results */
		verbose(env, "R%d pointer arithmetic with %s operator prohibited\n",
			dst, bpf_alu_string[opcode >> 4]);
		reason = bpf_diag_fmt(
			env, "R%d holds %s. Operator %s is not one of the limited pointer arithmetic operations the verifier can track.",
			ptr_regno, bpf_diag_reg_type_plain(env, ptr_reg->type),
			bpf_alu_string[opcode >> 4]);
		bpf_diag_register_type(
			env, env->insn_idx, ptr_regno, "invalid pointer arithmetic operator", reason,
			"Use only verifier-supported addition or subtraction with a bounded scalar offset, or perform this operation on a scalar value.");
		return -EACCES;
	}

	/*
	 * A packet pointer that keeps its id or range is checked against a
	 * range set from the checked pointer's umax, so var_off must not tighten
	 * its umax. r32 must still match var_off for reg_bounds_sanity_check().
	 * A sum with a new id is different: progs rely on what var_off and the
	 * step tell about it (alignment, umin). No other pointer has its id, so
	 * it is enough that its range loses what its umax loses.
	 */
	smax = reg_smax(dst_reg);
	if (reg_is_pkt_pointer(dst_reg) &&
	    (known || (opcode == BPF_SUB && dst_reg->range > 0)))
		__update_scalar32_bounds(scalar_of(dst_reg));
	else
		reg_bounds_sync(dst_reg);
	if (reg_is_pkt_pointer(dst_reg))
		dst_reg->pkt_min_len = min_len;
	bpf_trim_pkt_range(dst_reg, smax);
	bpf_blur_far_offset(env, dst_reg);
	bounds_ret = sanitize_check_bounds(env, insn, dst_reg);
	if (bounds_ret == -EACCES)
		return bounds_ret;
	if (sanitize_needed(opcode)) {
		ret = sanitize_ptr_alu(env, insn, dst_reg, off_reg, dst_reg,
				       &info, true);
		if (verifier_bug_if(!can_skip_alu_sanitation(env, insn)
				    && bounds_ret
				    && !ret,
				    env, "Pointer type unsupported by sanitize_check_bounds() not rejected by retrieve_ptr_limit() as required")) {
			return -EFAULT;
		}
		return sanitize_err(env, ret);
	}

	return 0;
}

static void scalar32_min_max_sub(struct scalar *dst, const struct scalar *src)
{
	dst->r32 = cnum32_sub(dst->r32, src->r32);
}

static void scalar_min_max_sub(struct scalar *dst, const struct scalar *src)
{
	dst->r64 = cnum64_sub(dst->r64, src->r64);
}

static void scalar32_min_max_mul(struct scalar *dst, const struct scalar *src)
{
	s32 smin = cnum32_smin(dst->r32);
	s32 smax = cnum32_smax(dst->r32);
	u32 umin = cnum32_umin(dst->r32);
	u32 umax = cnum32_umax(dst->r32);
	s32 tmp_prod[4];

	if (check_mul_overflow(umax, cnum32_umax(src->r32), &umax) ||
	    check_mul_overflow(umin, cnum32_umin(src->r32), &umin)) {
		/* Overflow possible, we know nothing */
		umin = 0;
		umax = U32_MAX;
	}
	if (check_mul_overflow(smin, cnum32_smin(src->r32), &tmp_prod[0]) ||
	    check_mul_overflow(smin, cnum32_smax(src->r32), &tmp_prod[1]) ||
	    check_mul_overflow(smax, cnum32_smin(src->r32), &tmp_prod[2]) ||
	    check_mul_overflow(smax, cnum32_smax(src->r32), &tmp_prod[3])) {
		/* Overflow possible, we know nothing */
		smin = S32_MIN;
		smax = S32_MAX;
	} else {
		smin = min_array(tmp_prod, 4);
		smax = max_array(tmp_prod, 4);
	}

	dst->r32 = cnum32_intersect(cnum32_from_urange(umin, umax),
				    cnum32_from_srange(smin, smax));
}

static void scalar_min_max_mul(struct scalar *dst, const struct scalar *src)
{
	s64 smin = cnum64_smin(dst->r64);
	s64 smax = cnum64_smax(dst->r64);
	u64 umin = cnum64_umin(dst->r64);
	u64 umax = cnum64_umax(dst->r64);
	s64 tmp_prod[4];

	if (check_mul_overflow(umax, cnum64_umax(src->r64), &umax) ||
	    check_mul_overflow(umin, cnum64_umin(src->r64), &umin)) {
		/* Overflow possible, we know nothing */
		umin = 0;
		umax = U64_MAX;
	}
	if (check_mul_overflow(smin, cnum64_smin(src->r64), &tmp_prod[0]) ||
	    check_mul_overflow(smin, cnum64_smax(src->r64), &tmp_prod[1]) ||
	    check_mul_overflow(smax, cnum64_smin(src->r64), &tmp_prod[2]) ||
	    check_mul_overflow(smax, cnum64_smax(src->r64), &tmp_prod[3])) {
		/* Overflow possible, we know nothing */
		smin = S64_MIN;
		smax = S64_MAX;
	} else {
		smin = min_array(tmp_prod, 4);
		smax = max_array(tmp_prod, 4);
	}

	dst->r64 = cnum64_intersect(cnum64_from_urange(umin, umax),
				    cnum64_from_srange(smin, smax));
}

static void scalar_min_max_uhmul(struct scalar *dst, const struct scalar *src)
{
	u64 a = scalar_const_value(dst, false);
	u64 b = scalar_const_value(src, false);

	scalar_set_const(dst, bpf_uhmul64(a, b));
}

static void scalar_min_max_shmul(struct scalar *dst, const struct scalar *src)
{
	s64 a = scalar_const_value(dst, false);
	s64 b = scalar_const_value(src, false);

	scalar_set_const(dst, bpf_shmul64(a, b));
}

static void scalar32_min_max_udiv(struct scalar *dst, const struct scalar *src)
{
	u32 src_min = cnum32_umin(src->r32), src_max = cnum32_umax(src->r32); /* src_max isn't 0 */

	/* The largest divisor gives the smallest result, but for x / 0 = 0 */
	dst->r32 = cnum32_from_urange(src_min ? cnum32_umin(dst->r32) / src_max : 0,
				      cnum32_umax(dst->r32) / (src_min ?: 1));

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar64_and_tnum(dst);
}

static void scalar_min_max_udiv(struct scalar *dst, const struct scalar *src)
{
	u64 src_min = cnum64_umin(src->r64), src_max = cnum64_umax(src->r64); /* src_max isn't 0 */

	/* The largest divisor gives the smallest result, but for x / 0 = 0 */
	dst->r64 = cnum64_from_urange(src_min ? div64_u64(cnum64_umin(dst->r64), src_max) : 0,
				      div64_u64(cnum64_umax(dst->r64), src_min ?: 1));

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar32_and_tnum(dst);
}

static void scalar32_min_max_sdiv(struct scalar *dst, const struct scalar *src)
{
	s32 smin = cnum32_smin(dst->r32);
	s32 smax = cnum32_smax(dst->r32);
	s32 src_val = cnum32_smin(src->r32); /* non-zero, const divisor */
	s32 res1, res2;

	/* BPF div specification: S32_MIN / -1 = S32_MIN */
	if (smin == S32_MIN && src_val == -1) {
		/*
		 * If the dividend range contains more than just S32_MIN,
		 * we cannot precisely track the result, so it becomes unbounded.
		 * e.g., [S32_MIN, S32_MIN+10]/(-1),
		 *     = {S32_MIN} U [-(S32_MIN+10), -(S32_MIN+1)]
		 *     = {S32_MIN} U [S32_MAX-9, S32_MAX] = [S32_MIN, S32_MAX]
		 * Otherwise (if dividend is exactly S32_MIN), result remains S32_MIN.
		 */
		if (smax != S32_MIN) {
			smin = S32_MIN;
			smax = S32_MAX;
		}
		goto reset;
	}

	res1 = smin / src_val;
	res2 = smax / src_val;
	smin = min(res1, res2);
	smax = max(res1, res2);

reset:
	dst->r32 = cnum32_from_srange(smin, smax);
	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar64_and_tnum(dst);
}

static void scalar_min_max_sdiv(struct scalar *dst, const struct scalar *src)
{
	s64 smin = cnum64_smin(dst->r64);
	s64 smax = cnum64_smax(dst->r64);
	s64 src_val = cnum64_smin(src->r64); /* non-zero, const divisor */
	s64 res1, res2;

	/* BPF div specification: S64_MIN / -1 = S64_MIN */
	if (smin == S64_MIN && src_val == -1) {
		/*
		 * If the dividend range contains more than just S64_MIN,
		 * we cannot precisely track the result, so it becomes unbounded.
		 * e.g., [S64_MIN, S64_MIN+10]/(-1),
		 *     = {S64_MIN} U [-(S64_MIN+10), -(S64_MIN+1)]
		 *     = {S64_MIN} U [S64_MAX-9, S64_MAX] = [S64_MIN, S64_MAX]
		 * Otherwise (if dividend is exactly S64_MIN), result remains S64_MIN.
		 */
		if (smax != S64_MIN) {
			smin = S64_MIN;
			smax = S64_MAX;
		}
		goto reset;
	}

	res1 = div64_s64(smin, src_val);
	res2 = div64_s64(smax, src_val);
	smin = min(res1, res2);
	smax = max(res1, res2);

reset:
	dst->r64 = cnum64_from_srange(smin, smax);
	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar32_and_tnum(dst);
}

static void scalar32_min_max_umod(struct scalar *dst, const struct scalar *src)
{
	u32 src_min = cnum32_umin(src->r32), src_max = cnum32_umax(src->r32); /* src_max isn't 0 */

	/*
	 * If dst_umax < src_min, the result remains unchanged.
	 * e.g., [2, 5] % [10, 20] = [2, 5].
	 */
	if (cnum32_umax(dst->r32) < src_min)
		return;

	/* The result is below the divisor and not above x, and x % 0 = x */
	dst->r32 = cnum32_from_urange(0, min(cnum32_umax(dst->r32),
					     src_min ? src_max - 1 : U32_MAX));

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar64_and_tnum(dst);
}

static void scalar_min_max_umod(struct scalar *dst, const struct scalar *src)
{
	u64 src_min = cnum64_umin(src->r64), src_max = cnum64_umax(src->r64); /* src_max isn't 0 */

	/*
	 * If dst_umax < src_min, the result remains unchanged.
	 * e.g., [2, 5] % [10, 20] = [2, 5].
	 */
	if (cnum64_umax(dst->r64) < src_min)
		return;

	/* The result is below the divisor and not above x, and x % 0 = x */
	dst->r64 = cnum64_from_urange(0, min(cnum64_umax(dst->r64),
					     src_min ? src_max - 1 : U64_MAX));

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar32_and_tnum(dst);
}

static void scalar32_min_max_smod(struct scalar *dst, const struct scalar *src)
{
	s32 src_val = cnum32_smin(src->r32); /* non-zero, const divisor */

	/*
	 * Safe absolute value calculation:
	 * If src_val == S32_MIN (-2147483648), src_abs becomes 2147483648.
	 * Here use unsigned integer to avoid overflow.
	 */
	u32 src_abs = (src_val > 0) ? (u32)src_val : -(u32)src_val;

	/*
	 * Calculate the maximum possible absolute value of the result.
	 * Even if src_abs is 2147483648 (S32_MIN), subtracting 1 gives
	 * 2147483647 (S32_MAX), which fits perfectly in s32.
	 */
	s32 res_max_abs = src_abs - 1;

	/*
	 * If the dividend is already within the result range,
	 * the result remains unchanged. e.g., [-2, 5] % 10 = [-2, 5].
	 */
	if (cnum32_smin(dst->r32) >= -res_max_abs && cnum32_smax(dst->r32) <= res_max_abs)
		return;

	/* General case: result has the same sign as the dividend. */
	if (cnum32_smin(dst->r32) >= 0) {
		dst->r32 = cnum32_from_srange(0, min(cnum32_smax(dst->r32), res_max_abs));
	} else if (cnum32_smax(dst->r32) <= 0) {
		dst->r32 = cnum32_from_srange(max(cnum32_smin(dst->r32), -res_max_abs), 0);
	} else {
		dst->r32 = cnum32_from_srange(-res_max_abs, res_max_abs);
	}

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar64_and_tnum(dst);
}

static void scalar_min_max_smod(struct scalar *dst, const struct scalar *src)
{
	s64 src_val = cnum64_smin(src->r64); /* non-zero, const divisor */

	/*
	 * Safe absolute value calculation:
	 * If src_val == S64_MIN (-2^63), src_abs becomes 2^63.
	 * Here use unsigned integer to avoid overflow.
	 */
	u64 src_abs = (src_val > 0) ? (u64)src_val : -(u64)src_val;

	/*
	 * Calculate the maximum possible absolute value of the result.
	 * Even if src_abs is 2^63 (S64_MIN), subtracting 1 gives
	 * 2^63 - 1 (S64_MAX), which fits perfectly in s64.
	 */
	s64 res_max_abs = src_abs - 1;

	/*
	 * If the dividend is already within the result range,
	 * the result remains unchanged. e.g., [-2, 5] % 10 = [-2, 5].
	 */
	if (cnum64_smin(dst->r64) >= -res_max_abs && cnum64_smax(dst->r64) <= res_max_abs)
		return;

	/* General case: result has the same sign as the dividend. */
	if (cnum64_smin(dst->r64) >= 0) {
		dst->r64 = cnum64_from_srange(0, min(cnum64_smax(dst->r64), res_max_abs));
	} else if (cnum64_smax(dst->r64) <= 0) {
		dst->r64 = cnum64_from_srange(max(cnum64_smin(dst->r64), -res_max_abs), 0);
	} else {
		dst->r64 = cnum64_from_srange(-res_max_abs, res_max_abs);
	}

	/* Reset other ranges/tnum to unbounded/unknown. */
	reset_scalar32_and_tnum(dst);
}

static void scalar32_min_max_and(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_subreg_is_const(src->var_off);
	bool dst_known = tnum_subreg_is_const(dst->var_off);
	struct tnum var32_off = tnum_subreg(dst->var_off);
	u32 umax_val = cnum32_umax(src->r32);

	if (src_known && dst_known) {
		__mark_scalar32_known(dst, var32_off.value);
		return;
	}

	/* We get our minimum from the var_off, since that's inherently
	 * bitwise.  Our maximum is the minimum of the operands' maxima.
	 */
	dst->r32 = cnum32_from_urange(var32_off.value,
				      min(cnum32_umax(dst->r32), umax_val));
}

static void scalar_min_max_and(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_is_const(src->var_off);
	bool dst_known = tnum_is_const(dst->var_off);
	u64 umax_val = cnum64_umax(src->r64);

	if (src_known && dst_known) {
		scalar_set_const(dst, dst->var_off.value);
		return;
	}

	/* We get our minimum from the var_off, since that's inherently
	 * bitwise.  Our maximum is the minimum of the operands' maxima.
	 */
	dst->r64 = cnum64_from_urange(dst->var_off.value,
				      min(cnum64_umax(dst->r64), umax_val));

	/* We may learn something more from the var_off */
	__update_scalar_bounds(dst);
}

static void scalar32_min_max_or(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_subreg_is_const(src->var_off);
	bool dst_known = tnum_subreg_is_const(dst->var_off);
	struct tnum var32_off = tnum_subreg(dst->var_off);
	u32 umin_val = cnum32_umin(src->r32);

	if (src_known && dst_known) {
		__mark_scalar32_known(dst, var32_off.value);
		return;
	}

	/* We get our maximum from the var_off, and our minimum is the
	 * maximum of the operands' minima
	 */
	dst->r32 = cnum32_from_urange(max(cnum32_umin(dst->r32), umin_val),
				      var32_off.value | var32_off.mask);
}

static void scalar_min_max_or(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_is_const(src->var_off);
	bool dst_known = tnum_is_const(dst->var_off);
	u64 umin_val = cnum64_umin(src->r64);

	if (src_known && dst_known) {
		scalar_set_const(dst, dst->var_off.value);
		return;
	}

	/* We get our maximum from the var_off, and our minimum is the
	 * maximum of the operands' minima
	 */
	dst->r64 = cnum64_from_urange(max(cnum64_umin(dst->r64), umin_val),
				      dst->var_off.value | dst->var_off.mask);

	/* We may learn something more from the var_off */
	__update_scalar_bounds(dst);
}

static void scalar32_min_max_xor(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_subreg_is_const(src->var_off);
	bool dst_known = tnum_subreg_is_const(dst->var_off);
	struct tnum var32_off = tnum_subreg(dst->var_off);

	if (src_known && dst_known) {
		__mark_scalar32_known(dst, var32_off.value);
		return;
	}

	/* We get both minimum and maximum from the var32_off. */
	dst->r32 = cnum32_from_urange(var32_off.value, var32_off.value | var32_off.mask);
}

static void scalar_min_max_xor(struct scalar *dst, const struct scalar *src)
{
	bool src_known = tnum_is_const(src->var_off);
	bool dst_known = tnum_is_const(dst->var_off);

	if (src_known && dst_known) {
		/* dst->var_off.value has been updated earlier */
		scalar_set_const(dst, dst->var_off.value);
		return;
	}

	/* We get both minimum and maximum from the var_off. */
	dst->r64 = cnum64_from_urange(dst->var_off.value,
				      dst->var_off.value | dst->var_off.mask);
}

static void __scalar32_min_max_lsh(struct scalar *dst, u64 umin_val, u64 umax_val)
{
	/* If we might shift our top bit out, then we know nothing */
	if (umax_val > 31 || cnum32_umax(dst->r32) > 1ULL << (31 - umax_val))
		dst->r32 = cnum32_from_urange(0, U32_MAX);
	else
		/* We lose all sign bit information (except what we can pick
		 * up from var_off)
		 */
		dst->r32 = cnum32_from_urange(cnum32_umin(dst->r32) << umin_val,
					      cnum32_umax(dst->r32) << umax_val);
}

static void scalar32_min_max_lsh(struct scalar *dst, const struct scalar *src)
{
	u32 umax_val = cnum32_umax(src->r32);
	u32 umin_val = cnum32_umin(src->r32);
	/* u32 alu operation will zext upper bits */
	struct tnum subreg = tnum_subreg(dst->var_off);

	__scalar32_min_max_lsh(dst, umin_val, umax_val);
	dst->var_off = tnum_subreg(tnum_lshift(subreg, umin_val));
	/* Not required but being careful mark reg64 bounds as unknown so
	 * that we are forced to pick them up from tnum and zext later and
	 * if some path skips this step we are still safe.
	 */
	__mark_scalar64_unbounded(dst);
	__update_scalar32_bounds(dst);
}

static void __scalar64_min_max_lsh(struct scalar *dst, u64 umin_val, u64 umax_val)
{
	struct cnum64 u, s;

	/* Special case <<32 because it is a common compiler pattern to sign
	 * extend subreg by doing <<32 s>>32. smin/smax assignments are correct
	 * because s32 bounds don't flip sign when shifting to the left by
	 * 32bits.
	 */
	if (umin_val == 32 && umax_val == 32)
		s = cnum64_from_srange((s64)cnum32_smin(dst->r32) << 32,
				       (s64)cnum32_smax(dst->r32) << 32);
	else
		s = CNUM64_UNBOUNDED;

	/* If we might shift our top bit out, then we know nothing */
	if (cnum64_umax(dst->r64) > 1ULL << (63 - umax_val))
		u = CNUM64_UNBOUNDED;
	else
		u = cnum64_from_urange(cnum64_umin(dst->r64) << umin_val,
				       cnum64_umax(dst->r64) << umax_val);

	dst->r64 = cnum64_intersect(u, s);
}

static void scalar_min_max_lsh(struct scalar *dst, const struct scalar *src)
{
	u64 umax_val = cnum64_umax(src->r64);
	u64 umin_val = cnum64_umin(src->r64);

	/* scalar64 calc uses 32bit unshifted bounds so must be called first */
	__scalar64_min_max_lsh(dst, umin_val, umax_val);
	__scalar32_min_max_lsh(dst, umin_val, umax_val);

	dst->var_off = tnum_lshift(dst->var_off, umin_val);
	/* We may learn something more from the var_off */
	__update_scalar_bounds(dst);
}

static void scalar32_min_max_rsh(struct scalar *dst, const struct scalar *src)
{
	struct tnum subreg = tnum_subreg(dst->var_off);
	u32 umax_val = cnum32_umax(src->r32);
	u32 umin_val = cnum32_umin(src->r32);

	/* BPF_RSH is an unsigned shift.  If the value in dst might
	 * be negative, then either:
	 * 1) src might be zero, so the sign bit of the result is
	 *    unknown, so we lose our signed bounds
	 * 2) it's known negative, thus the unsigned bounds capture the
	 *    signed bounds
	 * 3) the signed bounds cross zero, so they tell us nothing
	 *    about the result
	 * If the value in dst is known nonnegative, then again the
	 * unsigned bounds capture the signed bounds.
	 * Thus, in all cases it suffices to blow away our signed bounds
	 * and rely on inferring new ones from the unsigned bounds and
	 * var_off of the result.
	 */

	dst->var_off = tnum_rshift(subreg, umin_val);
	dst->r32 = cnum32_from_urange(cnum32_umin(dst->r32) >> umax_val,
				      cnum32_umax(dst->r32) >> umin_val);

	__mark_scalar64_unbounded(dst);
	__update_scalar32_bounds(dst);
}

static void scalar_min_max_rsh(struct scalar *dst, const struct scalar *src)
{
	u64 umax_val = cnum64_umax(src->r64);
	u64 umin_val = cnum64_umin(src->r64);

	/* BPF_RSH is an unsigned shift.  If the value in dst might
	 * be negative, then either:
	 * 1) src might be zero, so the sign bit of the result is
	 *    unknown, so we lose our signed bounds
	 * 2) it's known negative, thus the unsigned bounds capture the
	 *    signed bounds
	 * 3) the signed bounds cross zero, so they tell us nothing
	 *    about the result
	 * If the value in dst is known nonnegative, then again the
	 * unsigned bounds capture the signed bounds.
	 * Thus, in all cases it suffices to blow away our signed bounds
	 * and rely on inferring new ones from the unsigned bounds and
	 * var_off of the result.
	 */
	dst->var_off = tnum_rshift(dst->var_off, umin_val);
	dst->r64 = cnum64_from_urange(cnum64_umin(dst->r64) >> umax_val,
				      cnum64_umax(dst->r64) >> umin_val);

	/* Its not easy to operate on alu32 bounds here because it depends
	 * on bits being shifted in. Take easy way out and mark unbounded
	 * so we can recalculate later from tnum.
	 */
	__mark_scalar32_unbounded(dst);
	__update_scalar_bounds(dst);
}

static void scalar32_min_max_arsh(struct scalar *dst, const struct scalar *src)
{
	u32 umin_val = cnum32_umin(src->r32), umax_val = cnum32_umax(src->r32);
	struct cnum32 known = cnum32_from_tnum(dst->var_off);
	s32 smin = max(cnum32_smin(dst->r32), cnum32_smin(known));
	s32 smax = min(cnum32_smax(dst->r32), cnum32_smax(known));

	/*
	 * A larger count brings the result closer to 0, or to -1.
	 * Blow away the dst umin_value/umax_value and rely on
	 * dst var_off to refine the result.
	 */
	dst->r32 = cnum32_from_srange(smin >> (smin < 0 ? umin_val : umax_val),
				      smax >> (smax < 0 ? umax_val : umin_val));

	dst->var_off = tnum_arshift(tnum_subreg(dst->var_off), umin_val, 32);

	__mark_scalar64_unbounded(dst);
	__update_scalar32_bounds(dst);
}

static void scalar_min_max_arsh(struct scalar *dst, const struct scalar *src)
{
	u64 umin_val = cnum64_umin(src->r64), umax_val = cnum64_umax(src->r64);
	struct cnum64 known = cnum64_from_tnum(dst->var_off);
	/* a range that crosses S64_MAX has no signed bounds, the known bits have: 0..0xf0 << 56 */
	s64 smin = max(cnum64_smin(dst->r64), cnum64_smin(known));
	s64 smax = min(cnum64_smax(dst->r64), cnum64_smax(known));

	/* A larger count brings the result closer to 0, or to -1 */
	dst->r64 = cnum64_from_srange(smin >> (smin < 0 ? umin_val : umax_val),
				      smax >> (smax < 0 ? umax_val : umin_val));

	dst->var_off = tnum_arshift(dst->var_off, umin_val, 64);

	/* Its not easy to operate on alu32 bounds here because it depends
	 * on bits being shifted in from upper 32-bits. Take easy way out
	 * and mark unbounded so we can recalculate later from tnum.
	 */
	__mark_scalar32_unbounded(dst);
	__update_scalar_bounds(dst);
}

static void scalar_byte_swap(struct scalar *dst, const struct bpf_insn *insn)
{
	/*
	 * Byte swap operation - update var_off using tnum_bswap.
	 * Three cases:
	 * 1. bswap(16|32|64): opcode=0xd7 (BPF_END | BPF_ALU64 | BPF_TO_LE)
	 *    unconditional swap
	 * 2. to_le(16|32|64): opcode=0xd4 (BPF_END | BPF_ALU | BPF_TO_LE)
	 *    swap on big-endian, truncation or no-op on little-endian
	 * 3. to_be(16|32|64): opcode=0xdc (BPF_END | BPF_ALU | BPF_TO_BE)
	 *    swap on little-endian, truncation or no-op on big-endian
	 */

	bool alu64 = BPF_CLASS(insn->code) == BPF_ALU64;
	bool to_le = BPF_SRC(insn->code) == BPF_TO_LE;
	bool is_big_endian;
#ifdef CONFIG_CPU_BIG_ENDIAN
	is_big_endian = true;
#else
	is_big_endian = false;
#endif
	/* Apply bswap if alu64 or switch between big-endian and little-endian machines */
	bool need_bswap = alu64 || (to_le == is_big_endian);

	if (need_bswap) {
		if (insn->imm == 16)
			dst->var_off = tnum_bswap16(dst->var_off);
		else if (insn->imm == 32)
			dst->var_off = tnum_bswap32(dst->var_off);
		else if (insn->imm == 64)
			dst->var_off = tnum_bswap64(dst->var_off);
		/*
		 * Byteswap scrambles the range, so we must reset bounds.
		 * Bounds will be re-derived from the new tnum later.
		 */
		__mark_scalar_unbounded(dst);
		scalar_step_reset(dst);
	}
	/* For bswap16/32, truncate dst register to match the swapped size */
	if (insn->imm == 16 || insn->imm == 32)
		coerce_scalar_to_size(dst, insn->imm / 8);
}

static bool is_safe_to_compute_dst_reg_range(const struct bpf_insn *insn,
					     const struct scalar *src)
{
	bool src_is_const = false;
	u64 insn_bitness = (BPF_CLASS(insn->code) == BPF_ALU64) ? 64 : 32;

	if (insn_bitness == 32) {
		if (tnum_subreg_is_const(src->var_off)
		    && cnum32_smin(src->r32) == cnum32_smax(src->r32)
		    && cnum32_umin(src->r32) == cnum32_umax(src->r32))
			src_is_const = true;
	} else {
		if (tnum_is_const(src->var_off)
		    && cnum64_smin(src->r64) == cnum64_smax(src->r64)
		    && cnum64_umin(src->r64) == cnum64_umax(src->r64))
			src_is_const = true;
	}

	switch (BPF_OP(insn->code)) {
	case BPF_MOV:
	case BPF_ADD:
	case BPF_SUB:
	case BPF_NEG:
	case BPF_AND:
	case BPF_XOR:
	case BPF_OR:
	case BPF_MUL:
	case BPF_END:
		return true;

	/* The range of a signed division or modulo is computed for a constant divisor only */
	case BPF_DIV:
	case BPF_MOD:
		return src_is_const || !insn->off;

	/*
	 * Shifts greater than 31 or 63 are undefined. This includes shifts by
	 * a negative number.
	 */
	case BPF_LSH:
	case BPF_RSH:
	case BPF_ARSH:
		return cnum64_umax(src->r64) < insn_bitness;
	default:
		return false;
	}
}

static int adjust_scalar_min_max_vals(struct bpf_verifier_env *env, struct bpf_insn *insn,
				      struct bpf_reg_state *dst_reg, struct scalar src_val);

static int maybe_fork_scalars(struct bpf_verifier_env *env, struct bpf_insn *insn,
			      struct bpf_reg_state *dst_reg, const struct scalar *src)
{
	struct bpf_verifier_state *branch;
	struct bpf_reg_state *reg;
	bool alu32;

	if (reg_smin(dst_reg) == -1 && reg_smax(dst_reg) == 0)
		alu32 = false;
	else if (reg_s32_min(dst_reg) == -1 && reg_s32_max(dst_reg) == 0)
		alu32 = true;
	else
		return 0;

	/* with a step only a later insn can find that a part has no value */
	scalar_step_reset(scalar_of(dst_reg));
	branch = push_stack(env, env->insn_idx + 1, env->insn_idx, false);
	if (IS_ERR(branch))
		return PTR_ERR(branch);

	reg = &branch->frame[branch->curframe]->regs[insn->dst_reg];
	if (alu32) {
		__mark_scalar32_known(scalar_of(reg), 0);
		__mark_scalar32_known(scalar_of(dst_reg), -1ull);
	} else {
		__mark_reg_known(reg, 0);
		__mark_reg_known(dst_reg, -1ull);
	}
	bpf_equations_fork(env, branch, scalar_of(reg));
	bpf_equations_fork(env, env->cur_state, scalar_of(dst_reg));
	/*
	 * The insn is done with in the branch too, and what gets to the next insn is a state
	 * like any other. At this insn the branch is a part of the state that is looked at:
	 * it must not be compared with it.
	 */
	return adjust_scalar_min_max_vals(env, insn, reg, *src);
}

/*
 * dst = dst <op> src: the transfer function of the ALU insn @insn.
 * @src can't be @dst. BPF_NEG and BPF_END ignore its value: any valid scalar will do.
 *
 * WARNING: This function does calculations on 64-bit values, but the actual
 * execution may occur on 32-bit values. Therefore, things like bitshifts
 * need extra checks in the 32-bit case.
 */
void scalar_alu(struct scalar *dst, const struct scalar *src, const struct bpf_insn *insn)
{
	u8 opcode = BPF_OP(insn->code);
	s16 off = insn->off;
	bool alu32 = (BPF_CLASS(insn->code) != BPF_ALU64);
	struct scalar tmp;
	u64 cleared;

	if (!is_safe_to_compute_dst_reg_range(insn, src)) {
		scalar_set_unknown(dst);
		goto out;
	}

	/* The count of a shift is a range: a bit of dst can end up in more than one place */
	if ((opcode == BPF_LSH || opcode == BPF_RSH || opcode == BPF_ARSH) &&
	    cnum64_umin(src->r64) != cnum64_umax(src->r64))
		dst->var_off = tnum_unknown;

	/* Calculate sign/unsigned bounds and tnum for alu32 and alu64 bit ops.
	 * There are two classes of instructions: The first class we track both
	 * alu32 and alu64 sign/unsigned bounds independently this provides the
	 * greatest amount of precision when alu operations are mixed with jmp32
	 * operations. These operations are BPF_ADD, BPF_SUB, BPF_MUL, BPF_ADD,
	 * and BPF_OR. This is possible because these ops have fairly easy to
	 * understand and calculate behavior in both 32-bit and 64-bit alu ops.
	 * See alu32 verifier tests for examples. The second class of
	 * operations, BPF_LSH, BPF_RSH, and BPF_ARSH, however are not so easy
	 * with regards to tracking sign/unsigned bounds because the bits may
	 * cross subreg boundaries in the alu64 case. When this happens we mark
	 * the reg unbounded in the subreg bound space and use the resulting
	 * tnum to calculate an approximation of the sign/unsigned bounds.
	 */
	switch (opcode) {
	case BPF_MOV:
		*dst = *src;
		if (off && alu32)
			coerce_subreg_to_size_sx(dst, off >> 3);
		else if (off)
			coerce_scalar_to_size_sx(dst, off >> 3);
		break;
	case BPF_ADD:
		scalar_add(dst, dst, src);
		break;
	case BPF_SUB:
		scalar32_min_max_sub(dst, src);
		scalar_min_max_sub(dst, src);
		dst->var_off = tnum_sub(dst->var_off, src->var_off);
		scalar_step_reset(dst);
		break;
	case BPF_NEG:
		tmp = *dst;
		scalar_set_const(dst, 0);
		scalar32_min_max_sub(dst, &tmp);
		scalar_min_max_sub(dst, &tmp);
		dst->var_off = tnum_neg(tmp.var_off);
		scalar_step_reset(dst);
		break;
	case BPF_MUL:
		/*
		 * Range analysis for UHMUL/SHMUL is not implemented yet.
		 * Compute an exact result only when both operands are constants.
		 * Ordinary low-half MUL continues to use the analysis below.
		 */
		if (bpf_insn_is_hmul(insn) &&
		    (!scalar_is_const(dst, false) ||
		     !scalar_is_const(src, false))) {
			scalar_set_unknown(dst);
			break;
		}
		if (!alu32 && insn->off == BPF_UHMUL) {
			scalar_min_max_uhmul(dst, src);
			break;
		}
		if (!alu32 && insn->off == BPF_SHMUL) {
			scalar_min_max_shmul(dst, src);
			break;
		}
		scalar_step_mul(dst, src);
		dst->var_off = tnum_mul(dst->var_off, src->var_off);
		scalar32_min_max_mul(dst, src);
		scalar_min_max_mul(dst, src);
		break;
	case BPF_DIV:
		/* BPF div specification: x / 0 = 0 */
		if ((alu32 && cnum32_umax(src->r32) == 0) ||
		    (!alu32 && cnum64_umax(src->r64) == 0)) {
			scalar_set_const(dst, 0);
			break;
		}
		if (alu32)
			if (off == 1)
				scalar32_min_max_sdiv(dst, src);
			else
				scalar32_min_max_udiv(dst, src);
		else
			if (off == 1)
				scalar_min_max_sdiv(dst, src);
			else
				scalar_min_max_udiv(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_MOD:
		/* BPF mod specification: x % 0 = x */
		if ((alu32 && cnum32_umax(src->r32) == 0) ||
		    (!alu32 && cnum64_umax(src->r64) == 0))
			break;
		if (alu32)
			if (off == 1)
				scalar32_min_max_smod(dst, src);
			else
				scalar32_min_max_umod(dst, src);
		else
			if (off == 1)
				scalar_min_max_smod(dst, src);
			else
				scalar_min_max_umod(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_AND:
		cleared = (dst->var_off.value | dst->var_off.mask) & ~src->var_off.value;
		tmp = *dst;
		dst->var_off = tnum_and(dst->var_off, src->var_off);
		scalar32_min_max_and(dst, src);
		scalar_min_max_and(dst, src);
		scalar_step_reset(dst);
		/*
		 * If no bit is cleared, the old ranges hold too.
		 * A part from maybe_fork_scalars() can have no value.
		 */
		if (!(u32)cleared && !scalar_is_empty(&tmp))
			scalar_intersect(dst, &tmp, cleared ? 32 : 64);
		break;
	case BPF_OR:
		dst->var_off = tnum_or(dst->var_off, src->var_off);
		scalar32_min_max_or(dst, src);
		scalar_min_max_or(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_XOR:
		dst->var_off = tnum_xor(dst->var_off, src->var_off);
		scalar32_min_max_xor(dst, src);
		scalar_min_max_xor(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_LSH:
		scalar_step_lsh(dst, src);
		if (alu32)
			scalar32_min_max_lsh(dst, src);
		else
			scalar_min_max_lsh(dst, src);
		break;
	case BPF_RSH:
		if (alu32)
			scalar32_min_max_rsh(dst, src);
		else
			scalar_min_max_rsh(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_ARSH:
		if (alu32)
			scalar32_min_max_arsh(dst, src);
		else
			scalar_min_max_arsh(dst, src);
		scalar_step_reset(dst);
		break;
	case BPF_END:
		scalar_byte_swap(dst, insn);
		scalar_step_reset(dst);
		break;
	default:
		break;
	}

out:
	/*
	 * ALU32 ops are zero extended into 64bit register.
	 *
	 * BPF_END is already handled inside the helper (truncation),
	 * so skip zext here to avoid unexpected zero extension.
	 * e.g., le64: opcode=(BPF_END|BPF_ALU|BPF_TO_LE), imm=0x40
	 * This is a 64bit byte swap operation with alu32==true,
	 * but we should not zero extend the result.
	 */
	if (alu32 && opcode != BPF_END)
		scalar_zext32(dst);
	scalar_bounds_sync(dst);
}

static int adjust_scalar_min_max_vals(struct bpf_verifier_env *env, struct bpf_insn *insn,
				      struct bpf_reg_state *dst_reg, struct scalar src_val)
{
	u8 opcode = BPF_OP(insn->code);
	int ret;

	if (sanitize_needed(opcode)) {
		ret = sanitize_err(env, sanitize_val_alu(env, insn));
		if (ret)
			return ret;
	}

	if ((opcode == BPF_AND || opcode == BPF_OR) && tnum_is_const(src_val.var_off)) {
		ret = maybe_fork_scalars(env, insn, dst_reg, &src_val);
		if (ret)
			return ret;
	}

	scalar_alu(scalar_of(dst_reg), &src_val, insn);
	return 0;
}

/* Handles ALU ops other than BPF_END, BPF_NEG and BPF_MOV: computes new min/max
 * and var_off.
 */
static int adjust_reg_min_max_vals(struct bpf_verifier_env *env,
				   struct bpf_insn *insn)
{
	struct bpf_verifier_state *vstate = env->cur_state;
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *regs = state->regs, *dst_reg, *src_reg;
	struct bpf_reg_state *ptr_reg = NULL, off_reg = {0};
	struct bpf_insn_aux_data *aux = cur_aux(env);
	u8 opcode = BPF_OP(insn->code);

	dst_reg = &regs[insn->dst_reg];
	if (BPF_SRC(insn->code) == BPF_X)
		src_reg = &regs[insn->src_reg];
	else
		src_reg = NULL;

	/* Case where at least one operand is an arena. */
	if (dst_reg->type == PTR_TO_ARENA || (src_reg && src_reg->type == PTR_TO_ARENA)) {

		if (bpf_insn_is_hmul(insn)) {
			verbose(env, "UHMUL/SHMUL with arena pointers are not supported\n");
			return -EOPNOTSUPP;
		}

		if (dst_reg->type != PTR_TO_ARENA)
			*dst_reg = *src_reg;

		if (BPF_CLASS(insn->code) == BPF_ALU64) {
			/*
			 * Only arena pointers set needs_zext, but doing so
			 * modifies the instruction at fixup time to an ALU32
			 * and makes it unsuitable for 64-bit scalar args. We
			 * prevent zext from being set if the instruction has
			 * been previously called with non-arena registers.
			 */
			if (aux->prevent_zext)
				return fixups_differ(env, "same insn cannot be used with and without arena pointer");

			/*
			 * 32-bit operations zero upper bits automatically.
			 * 64-bit operations need to be converted to 32.
			 */
			aux->needs_zext = true;
			aux->zext_dst = true;
		}

		/* Any arithmetic operations are allowed on arena pointers */
		return 0;
	}

	/* Prevent the instruction from being used with arena pointers (see above). */
	if (env->prog->aux->arena && BPF_CLASS(insn->code) == BPF_ALU64) {
		if (aux->needs_zext)
			return fixups_differ(env, "same insn cannot be used with and without arena pointer");

		aux->prevent_zext = true;
	}

	if (dst_reg->type != SCALAR_VALUE)
		ptr_reg = dst_reg;

	if (BPF_SRC(insn->code) == BPF_X) {
		if (src_reg->type != SCALAR_VALUE) {
			if (dst_reg->type != SCALAR_VALUE) {
				/*
				 * Combining two pointers by any ALU op yields
				 * an arbitrary scalar.
				 */
				if (env->allow_ptr_leaks) {
					mark_reg_unknown(env, regs, insn->dst_reg);
					return 0;
				}
				verbose(env, "R%d pointer %s pointer prohibited\n",
					insn->dst_reg,
					bpf_alu_string[opcode >> 4]);
				return -EACCES;
			} else {
				/* scalar += pointer
				 * This is legal, but we have to reverse our
				 * src/dest handling in computing the range
				 */
				off_reg = *dst_reg;
				return adjust_ptr_min_max_vals(env, insn, insn->src_reg, src_reg,
							       &off_reg);
			}
		} else if (ptr_reg) {
			/* pointer += scalar */
			return adjust_ptr_min_max_vals(env, insn, insn->dst_reg, dst_reg, src_reg);
		}
	} else {
		/* Pretend the src is a reg with a known value, since we only
		 * need to be able to read from this state.
		 */
		off_reg.type = SCALAR_VALUE;
		__mark_reg_known(&off_reg, insn->imm);
		src_reg = &off_reg;
		if (ptr_reg) /* pointer += K */
			return adjust_ptr_min_max_vals(env, insn, insn->dst_reg, ptr_reg, src_reg);
	}

	/* Got here implies adding two SCALAR_VALUEs */
	if (WARN_ON_ONCE(ptr_reg)) {
		print_verifier_state(env, vstate, vstate->curframe, true);
		verbose(env, "verifier internal error: unexpected ptr_reg\n");
		return -EFAULT;
	}
	if (WARN_ON(!src_reg)) {
		print_verifier_state(env, vstate, vstate->curframe, true);
		verbose(env, "verifier internal error: no src_reg\n");
		return -EFAULT;
	}
	return adjust_scalar_min_max_vals(env, insn, dst_reg, *scalar_of(src_reg));
}

/*
 * Many checks done by this function are quite conservative.
 * This is because main verification pass does not maintain
 * enough information to track object identities for some
 * of the interesting types, e.g. PTR_TO_MEM.
 */
bool bpf_same_memory_origin(const struct bpf_reg_state *reg_a,
			    const struct bpf_reg_state *reg_b)
{
	if (reg_a == reg_b)
		return true;
	/* Require matching flags and base types. */
	if (reg_a->type != reg_b->type)
		return false;
	/* NULL can't be compared to some base+offset pointer. */
	if (type_may_be_null(reg_a->type))
		return false;

	switch (base_type(reg_a->type)) {
	case PTR_TO_STACK:
		return reg_a->frameno == reg_b->frameno;
	case PTR_TO_MAP_VALUE:
		if (reg_a->map_ptr != reg_b->map_ptr || reg_a->map_uid != reg_b->map_uid)
			return false;
		if (reg_a->id && reg_a->id == reg_b->id)
			return true;
		if (bpf_map_has_one_value(reg_a->map_ptr))
			return true;
		/*
		 * The rules above can be simplified / relaxed if:
		 * - fresh IDs would always be assigned for map-value lookups;
		 * - direct map value loads would always have and ID of zero.
		 */
		return false;
	case PTR_TO_MEM:
	case PTR_TO_BUF:
		return reg_a->id && reg_a->id == reg_b->id;

	default:
		return false;
	}
}

/*
 * 'range - smax' bytes from a packet pointer are in the packet. reg_bounds_sync() can make smax
 * smaller than @smax: with a step of 8, or with 3 zero bits in var_off, 58 becomes 56. Make the
 * range smaller by the same number, so that the number of bytes does not grow. umax is not
 * sufficient: it is U64_MAX when the offset can be negative. A jump can take smax from S64_MAX
 * to -3: the difference does not fit in s64. If smax is larger than @smax the range is lost.
 * If smax is below pkt_min_len, the range is at least pkt_min_len.
 */
void bpf_trim_pkt_range(struct bpf_reg_state *reg, s64 smax)
{
	u64 lost = (u64)smax - reg_smax(reg);

	if (!type_is_pkt_pointer(reg->type) || reg->range < 0)
		return;
	reg->range = lost < reg->range ? reg->range - lost : 0;
	if (reg->pkt_min_len > reg_smax(reg))
		reg->range = max(reg->range, reg->pkt_min_len);
}

/*
 * @s is what @old became after a trip around a cycle, @old included. The end
 * of the range that moved will move again. Move it to a threshold where it
 * can stop. @min_threshold, @max_threshold: the caller guesses that it stops there.
 * Take the nearest threshold. Each value between the range and the threshold is made up,
 * and the program is checked with it. With each threshold the range only gets larger.
 */
void scalar_widen(struct scalar *s, const struct scalar *old, s64 min_threshold, s64 max_threshold)
{
	bool moved = s->r64.base != old->r64.base || s->r64.size != old->r64.size ||
		     s->r32.base != old->r32.base || s->r32.size != old->r32.size;
	s64 min = cnum64_smin(s->r64), max = cnum64_smax(s->r64), threshold;

	/* Only the step got weaker. It comes to rest without help, see below. */
	if (!moved && s->var_off.value == old->var_off.value &&
	    s->var_off.mask == old->var_off.mask)
		return;

	if (max > cnum64_smax(old->r64)) {
		threshold = max <= 0 ? 0 :
			    max <= S32_MAX ? S32_MAX :
			    max <= U32_MAX ? U32_MAX : S64_MAX;
		max = min(threshold, max_threshold);
	}
	if (min < cnum64_smin(old->r64)) {
		threshold = min >= 0 ? 0 :
			    min >= S32_MIN ? S32_MIN : S64_MIN;
		min = max(threshold, min_threshold);
	}
	if (min == S64_MIN && max == S64_MAX) {
		scalar_set_unknown(s);
		return;
	}
	/*
	 * A fixed threshold is a guess. A number of 32 bits that gets past S32_MAX stops at
	 * U32_MAX. No threshold stops what gets past S32_MAX, U32_MAX or S32_MIN and out of
	 * 32 bits:
	 *	sum += a[i]; if (sum == 77) ...
	 * It wraps in the next trip, and the other bound is gone as well.
	 */
	if ((max == S64_MAX &&
	     (cnum64_smax(old->r64) == S32_MAX || cnum64_smax(old->r64) == U32_MAX)) ||
	    (min == S64_MIN && cnum64_smin(old->r64) == S32_MIN)) {
		scalar_set_unknown(s);
		return;
	}
	/* every part has to include what it did before, hence no scalar_bounds_sync() */
	s->r64 = cnum64_union(s->r64, cnum64_from_srange(min, max));
	if (min >= 0 && max <= U32_MAX) {
		s->r32 = cnum32_union(s->r32, cnum32_from_urange(min, max));
		s->var_off = tnum_union(s->var_off, tnum_range(min, max));
	} else if (min >= S32_MIN && max <= S32_MAX) {
		s->r32 = cnum32_union(s->r32, cnum32_from_srange(min, max));
		s->var_off = tnum_unknown;
	} else {
		s->r32 = CNUM32_UNBOUNDED;
		s->var_off = min >= 0 ? tnum_union(s->var_off, tnum_range(min, max))
					: tnum_unknown;
	}
	/*
	 * No range moved: the known bits or the step got weaker. The step comes to rest without
	 * help: it gives way to one of its divisors only.
	 *	off = n * 4; do { sum += *(u32 *)(a + off); off -= 4; } while (off != -4);
	 * counts on "a multiple of 4".
	 */
	if (moved)
		scalar_step_reset(s);
}

void scalar_union(struct scalar *acc, const struct scalar *src)
{
	bool acc_const = cnum64_is_const(acc->r64), src_const = cnum64_is_const(src->r64);
	/* A constant is its own base. Its step is 0: every number divides 0. */
	s64 a = acc_const ? cnum64_smin(acc->r64) : acc->base;
	s64 b = src_const ? cnum64_smin(src->r64) : src->base;
	u16 step = gcd(acc_const ? 0 : acc->step, src_const ? 0 : src->step);
	s64 diff;

	acc->r64 = cnum64_union(acc->r64, src->r64);
	acc->r32 = cnum32_union(acc->r32, src->r32);
	acc->var_off = tnum_union(acc->var_off, src->var_off);

	/* a + s * k and b + t * k are both of the form a + gcd(s, t, a - b) * k */
	if (check_sub_overflow(a, b, &diff) || (!step && (diff > U16_MAX || diff < -U16_MAX)))
		step = 1;
	else
		step = (step ? gcd(step, imod(diff, step)) : abs(diff)) ?: 1;
	acc->step = step;
	acc->base = imod(a, step);
	/*
	 * No reg_bounds_sync(): every part of the result has to include that
	 * part of both inputs, and an input is not always in sync.
	 */
}

/*
 * There are no address spaces in Rust. The compiler doesn't cast a pointer that
 * comes from the kernel. But it can't always tell, and then it casts the pointer
 * to as(0) before the access, like an address in arena.
 * A pointer that the verifier knows is in as(0) already, so the cast is a move.
 * arg_track_xfer() does the same for pointers to stack.
 */
static bool is_cast_mov(const struct bpf_insn *insn, const struct bpf_reg_state *src_reg)
{
	/* cast from as(1) to as(0) */
	if (insn->imm != 1)
		return false;

	switch (base_type(src_reg->type)) {
	case SCALAR_VALUE:
	case PTR_TO_ARENA:
		return false;
	default:
		return true;
	}
}

static int check_addr_space_cast(struct bpf_verifier_env *env, struct bpf_insn *insn,
				 struct bpf_reg_state *dst_reg, struct bpf_reg_state *src_reg)
{
	struct bpf_insn_aux_data *aux = cur_aux(env);

	if (is_cast_mov(insn, src_reg)) {
		aux->cast_mov = true;
		*dst_reg = *src_reg;
	} else {
		aux->cast_arena = true;
		mark_reg_unknown(env, cur_regs(env), insn->dst_reg);
		if (insn->imm == 1) /* cast from as(1) to as(0) */
			dst_reg->type = PTR_TO_ARENA;
	}

	/* it's either wX = wY or rX = rY, see bpf_lower_cast_mov() */
	if (aux->cast_mov && aux->cast_arena)
		return fixups_differ(env, "same addr_space_cast insn cannot be used with a number and with a pointer");
	return 0;
}

/* check validity of 32-bit and 64-bit arithmetic operations */
static int check_alu_op(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_reg_state *regs = cur_regs(env);
	u8 opcode = BPF_OP(insn->code);
	int err;

	bpf_diag_mod_begin(env, &regs[insn->dst_reg], NULL, BPF_DIAG_MOD_WRITE);

	if (opcode == BPF_END || opcode == BPF_NEG) {
		/* check src operand */
		err = check_reg_arg(env, insn->dst_reg, SRC_OP);
		if (err)
			return err;

		if (is_pointer_value(env, insn->dst_reg)) {
			verbose(env, "R%d pointer arithmetic prohibited\n",
				insn->dst_reg);
			return -EACCES;
		}

		/* check dest operand */
		if (regs[insn->dst_reg].type == SCALAR_VALUE) {
			err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
			err = err ?: adjust_scalar_min_max_vals(env, insn,
							 &regs[insn->dst_reg],
							 *scalar_of(&regs[insn->dst_reg]));
		} else {
			err = check_reg_arg(env, insn->dst_reg, DST_OP);
		}
		if (err)
			return err;

	} else if (opcode == BPF_MOV) {

		if (BPF_SRC(insn->code) == BPF_X) {
			if (insn->off == BPF_ADDR_SPACE_CAST) {
				if (!env->prog->aux->arena) {
					verbose(env, "addr_space_cast insn can only be used in a program that has an associated arena\n");
					return -EINVAL;
				}
			}

			/* check src operand */
			err = check_reg_arg(env, insn->src_reg, SRC_OP);
			if (err)
				return err;
		}

		/* check dest operand, mark as required later */
		err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
		if (err)
			return err;

		if (BPF_SRC(insn->code) == BPF_X) {
			struct bpf_reg_state *src_reg = regs + insn->src_reg;
			struct bpf_reg_state *dst_reg = regs + insn->dst_reg;

			if (BPF_CLASS(insn->code) == BPF_ALU64) {
				if (insn->imm) {
					/* off == BPF_ADDR_SPACE_CAST */
					err = check_addr_space_cast(env, insn, dst_reg, src_reg);
					if (err)
						return err;
				} else if (insn->off == 0) {
					/* case: R1 = R2
					 * copy register state to dest reg
					 */
					*dst_reg = *src_reg;
				} else {
					/* case: R1 = (s8, s16 s32)R2 */
					if (is_pointer_value(env, insn->src_reg)) {
						verbose(env,
							"R%d sign-extension part of pointer\n",
							insn->src_reg);
						return -EACCES;
					} else if (src_reg->type == SCALAR_VALUE) {
						*dst_reg = *src_reg;
						coerce_scalar_to_size_sx(scalar_of(dst_reg),
									 insn->off >> 3);
					} else {
						mark_reg_unknown(env, regs, insn->dst_reg);
					}
				}
			} else {
				/* R1 = (u32) R2 */
				if (is_pointer_value(env, insn->src_reg)) {
					verbose(env,
						"R%d partial copy of pointer\n",
						insn->src_reg);
					return -EACCES;
				} else if (src_reg->type == SCALAR_VALUE) {
					*dst_reg = *src_reg;
					/* case: W1 = (s8, s16)W2 */
					if (insn->off)
						coerce_subreg_to_size_sx(scalar_of(dst_reg),
									 insn->off >> 3);
				} else {
					mark_reg_unknown(env, regs,
							 insn->dst_reg);
				}
				scalar_zext32(scalar_of(dst_reg));
				reg_bounds_sync(dst_reg);
			}
		} else {
			/* case: R = imm
			 * remember the value we stored into this reg
			 */
			/* clear any state __mark_reg_known doesn't set */
			mark_reg_unknown(env, regs, insn->dst_reg);
			regs[insn->dst_reg].type = SCALAR_VALUE;
			if (BPF_CLASS(insn->code) == BPF_ALU64) {
				__mark_reg_known(regs + insn->dst_reg,
						 insn->imm);
			} else {
				__mark_reg_known(regs + insn->dst_reg,
						 (u32)insn->imm);
			}
		}

	} else {	/* all other ALU ops: and, sub, xor, add, ... */

		if (BPF_SRC(insn->code) == BPF_X) {
			/* check src1 operand */
			err = check_reg_arg(env, insn->src_reg, SRC_OP);
			if (err)
				return err;
		}

		/* check src2 operand */
		err = check_reg_arg(env, insn->dst_reg, SRC_OP);
		if (err)
			return err;

		if ((opcode == BPF_MOD || opcode == BPF_DIV) &&
		    BPF_SRC(insn->code) == BPF_K && insn->imm == 0) {
			verbose(env, "div by zero\n");
			return -EINVAL;
		}

		if ((opcode == BPF_LSH || opcode == BPF_RSH ||
		     opcode == BPF_ARSH) && BPF_SRC(insn->code) == BPF_K) {
			int size = BPF_CLASS(insn->code) == BPF_ALU64 ? 64 : 32;

			if (insn->imm < 0 || insn->imm >= size) {
				verbose(env, "invalid shift %d\n", insn->imm);
				return -EINVAL;
			}
		}

		/* check dest operand */
		err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
		err = err ?: adjust_reg_min_max_vals(env, insn);
		if (err)
			return err;
	}

	err = reg_bounds_sanity_check(env, &regs[insn->dst_reg], "alu");
	if (err)
		return err;

	bpf_diag_mod_end(env);
	return 0;
}

static void find_good_pkt_pointers(struct bpf_verifier_state *vstate,
				   struct bpf_reg_state *dst_reg,
				   enum bpf_reg_type type,
				   bool range_right_open)
{
	struct bpf_func_state *state;
	struct bpf_reg_state *reg;
	int new_range;

	if (reg_umax(dst_reg) == 0 && range_right_open)
		/* This doesn't give us any range */
		return;

	if (reg_umax(dst_reg) > MAX_PACKET_OFF)
		/* Risk of overflow.  For instance, ptr + (1<<63) may be less
		 * than pkt_end, but that's because it's also less than pkt.
		 */
		return;

	new_range = reg_umax(dst_reg);
	if (range_right_open)
		new_range++;

	/* Examples for register markings:
	 *
	 * pkt_data in dst register:
	 *
	 *   r2 = r3;
	 *   r2 += 8;
	 *   if (r2 > pkt_end) goto <handle exception>
	 *   <access okay>
	 *
	 *   r2 = r3;
	 *   r2 += 8;
	 *   if (r2 < pkt_end) goto <access okay>
	 *   <handle exception>
	 *
	 *   Where:
	 *     r2 == dst_reg, pkt_end == src_reg
	 *     r2=pkt(id=n,off=8,r=0)
	 *     r3=pkt(id=n,off=0,r=0)
	 *
	 * pkt_data in src register:
	 *
	 *   r2 = r3;
	 *   r2 += 8;
	 *   if (pkt_end >= r2) goto <access okay>
	 *   <handle exception>
	 *
	 *   r2 = r3;
	 *   r2 += 8;
	 *   if (pkt_end <= r2) goto <handle exception>
	 *   <access okay>
	 *
	 *   Where:
	 *     pkt_end == dst_reg, r2 == src_reg
	 *     r2=pkt(id=n,off=8,r=0)
	 *     r3=pkt(id=n,off=0,r=0)
	 *
	 * Find register r3 and mark its range as r3=pkt(id=n,off=0,r=8)
	 * or r3=pkt(id=n,off=0,r=8-1), so that range of bytes [r3, r3 + 8)
	 * and [r3, r3 + 8-1) respectively is safe to access depending on
	 * the check.
	 */

	/* If our ids match, then we must have the same max_value.  And we
	 * don't care about the other reg's fixed offset, since if it's too big
	 * the range won't allow anything.
	 * reg_umax(dst_reg) is known < MAX_PACKET_OFF, therefore it fits in a u16.
	 */
	bpf_for_each_reg_in_vstate(vstate, state, reg, ({
		if (reg->type == type && reg->id == dst_reg->id)
			/* keep the maximum range already checked */
			reg->range = max(reg->range, new_range);
	}));
}

/*
 * Learn more information about live branches by simulating refinement on both branches.
 * scalars_refine_cond_op() is sound, so producing ill-formed register bounds for the branch means
 * that branch is dead.
 */
static int simulate_both_branches_taken(struct bpf_verifier_env *env, u8 opcode, bool is_jmp32)
{
	/* Fallthrough (FALSE) branch */
	scalars_refine_cond_op(scalar_of(&env->false_reg1), scalar_of(&env->false_reg2),
			       bpf_rev_opcode(opcode), is_jmp32);
	reg_bounds_sync(&env->false_reg1);
	reg_bounds_sync(&env->false_reg2);
	/* Jump (TRUE) branch. If FALSE is dead refine_live_branch() takes these registers. */
	scalars_refine_cond_op(scalar_of(&env->true_reg1), scalar_of(&env->true_reg2), opcode,
			       is_jmp32);
	reg_bounds_sync(&env->true_reg1);
	reg_bounds_sync(&env->true_reg2);
	/*
	 * If there is a range bounds violation in *any* of the abstract values in either
	 * reg_states in the FALSE branch (i.e. reg1, reg2), the FALSE branch must be dead. Only
	 * TRUE branch will be taken.
	 */
	if (reg_is_empty(&env->false_reg1) || reg_is_empty(&env->false_reg2))
		return 1;

	/*
	 * If there is a range bounds violation in *any* of the abstract values in either
	 * reg_states in the TRUE branch (i.e. true_reg1, true_reg2), the TRUE branch must be dead.
	 * Only FALSE branch will be taken.
	 */
	if (reg_is_empty(&env->true_reg1) || reg_is_empty(&env->true_reg2))
		return 0;

	/* Both branches are possible, we can't determine which one will be taken. */
	return -1;
}

/*
 * <reg1> <op> <reg2>, currently assuming reg2 is a constant
 */
static int is_scalar_branch_taken(struct bpf_verifier_env *env, struct bpf_reg_state *reg1,
				  struct bpf_reg_state *reg2, u8 opcode, bool is_jmp32)
{
	struct tnum t1 = is_jmp32 ? tnum_subreg(reg1->var_off) : reg1->var_off;
	struct tnum t2 = is_jmp32 ? tnum_subreg(reg2->var_off) : reg2->var_off;
	u64 umin1 = is_jmp32 ? (u64)reg_u32_min(reg1) : reg_umin(reg1);
	u64 umax1 = is_jmp32 ? (u64)reg_u32_max(reg1) : reg_umax(reg1);
	s64 smin1 = is_jmp32 ? (s64)reg_s32_min(reg1) : reg_smin(reg1);
	s64 smax1 = is_jmp32 ? (s64)reg_s32_max(reg1) : reg_smax(reg1);
	u64 umin2 = is_jmp32 ? (u64)reg_u32_min(reg2) : reg_umin(reg2);
	u64 umax2 = is_jmp32 ? (u64)reg_u32_max(reg2) : reg_umax(reg2);
	s64 smin2 = is_jmp32 ? (s64)reg_s32_min(reg2) : reg_smin(reg2);
	s64 smax2 = is_jmp32 ? (s64)reg_s32_max(reg2) : reg_smax(reg2);

	if (reg1 == reg2) {
		switch (opcode) {
		case BPF_JGE:
		case BPF_JLE:
		case BPF_JSGE:
		case BPF_JSLE:
		case BPF_JEQ:
			return 1;
		case BPF_JGT:
		case BPF_JLT:
		case BPF_JSGT:
		case BPF_JSLT:
		case BPF_JNE:
			return 0;
		case BPF_JSET:
			if (tnum_is_const(t1))
				return t1.value != 0;
			else
				return (smin1 <= 0 && smax1 >= 0) ? -1 : 1;
		default:
			return -1;
		}
	}

	switch (opcode) {
	case BPF_JEQ:
		/* constants, umin/umax and smin/smax checks would be
		 * redundant in this case because they all should match
		 */
		if (tnum_is_const(t1) && tnum_is_const(t2))
			return t1.value == t2.value;
		if (!tnum_overlap(t1, t2))
			return 0;
		/* non-overlapping ranges */
		if (umin1 > umax2 || umax1 < umin2)
			return 0;
		if (smin1 > smax2 || smax1 < smin2)
			return 0;
		if (!is_jmp32) {
			/* if 64-bit ranges are inconclusive, see if we can
			 * utilize 32-bit subrange knowledge to eliminate
			 * branches that can't be taken a priori
			 */
			if (reg_u32_min(reg1) > reg_u32_max(reg2) ||
			    reg_u32_max(reg1) < reg_u32_min(reg2))
				return 0;
			if (reg_s32_min(reg1) > reg_s32_max(reg2) ||
			    reg_s32_max(reg1) < reg_s32_min(reg2))
				return 0;
		}
		break;
	case BPF_JNE:
		/* constants, umin/umax and smin/smax checks would be
		 * redundant in this case because they all should match
		 */
		if (tnum_is_const(t1) && tnum_is_const(t2))
			return t1.value != t2.value;
		if (!tnum_overlap(t1, t2))
			return 1;
		/* non-overlapping ranges */
		if (umin1 > umax2 || umax1 < umin2)
			return 1;
		if (smin1 > smax2 || smax1 < smin2)
			return 1;
		if (!is_jmp32) {
			/* if 64-bit ranges are inconclusive, see if we can
			 * utilize 32-bit subrange knowledge to eliminate
			 * branches that can't be taken a priori
			 */
			if (reg_u32_min(reg1) > reg_u32_max(reg2) ||
			    reg_u32_max(reg1) < reg_u32_min(reg2))
				return 1;
			if (reg_s32_min(reg1) > reg_s32_max(reg2) ||
			    reg_s32_max(reg1) < reg_s32_min(reg2))
				return 1;
		}
		break;
	case BPF_JSET:
		if (!is_reg_const(reg2, is_jmp32)) {
			swap(reg1, reg2);
			swap(t1, t2);
		}
		if (!is_reg_const(reg2, is_jmp32))
			return -1;
		if ((~t1.mask & t1.value) & t2.value)
			return 1;
		if (!((t1.mask | t1.value) & t2.value))
			return 0;
		break;
	case BPF_JGT:
		if (umin1 > umax2)
			return 1;
		else if (umax1 <= umin2)
			return 0;
		break;
	case BPF_JSGT:
		if (smin1 > smax2)
			return 1;
		else if (smax1 <= smin2)
			return 0;
		break;
	case BPF_JLT:
		if (umax1 < umin2)
			return 1;
		else if (umin1 >= umax2)
			return 0;
		break;
	case BPF_JSLT:
		if (smax1 < smin2)
			return 1;
		else if (smin1 >= smax2)
			return 0;
		break;
	case BPF_JGE:
		if (umin1 >= umax2)
			return 1;
		else if (umax1 < umin2)
			return 0;
		break;
	case BPF_JSGE:
		if (smin1 >= smax2)
			return 1;
		else if (smax1 < smin2)
			return 0;
		break;
	case BPF_JLE:
		if (umax1 <= umin2)
			return 1;
		else if (umin1 > umax2)
			return 0;
		break;
	case BPF_JSLE:
		if (smax1 <= smin2)
			return 1;
		else if (smin1 > smax2)
			return 0;
		break;
	}

	return simulate_both_branches_taken(env, opcode, is_jmp32);
}

int bpf_flip_opcode(u32 opcode)
{
	/* How can we transform "a <op> b" into "b <op> a"? */
	static const u8 opcode_flip[16] = {
		/* these stay the same */
		[BPF_JEQ  >> 4] = BPF_JEQ,
		[BPF_JNE  >> 4] = BPF_JNE,
		[BPF_JSET >> 4] = BPF_JSET,
		/* these swap "lesser" and "greater" (L and G in the opcodes) */
		[BPF_JGE  >> 4] = BPF_JLE,
		[BPF_JGT  >> 4] = BPF_JLT,
		[BPF_JLE  >> 4] = BPF_JGE,
		[BPF_JLT  >> 4] = BPF_JGT,
		[BPF_JSGE >> 4] = BPF_JSLE,
		[BPF_JSGT >> 4] = BPF_JSLT,
		[BPF_JSLE >> 4] = BPF_JSGE,
		[BPF_JSLT >> 4] = BPF_JSGT
	};
	return opcode_flip[opcode >> 4];
}

static int is_pkt_ptr_branch_taken(struct bpf_reg_state *dst_reg,
				   struct bpf_reg_state *src_reg,
				   u8 opcode)
{
	struct bpf_reg_state *pkt;

	if (src_reg->type == PTR_TO_PACKET_END) {
		pkt = dst_reg;
	} else if (dst_reg->type == PTR_TO_PACKET_END) {
		pkt = src_reg;
		opcode = bpf_flip_opcode(opcode);
	} else {
		return -1;
	}

	if (pkt->range >= 0)
		return -1;

	switch (opcode) {
	case BPF_JLE:
		/* pkt <= pkt_end */
		fallthrough;
	case BPF_JGT:
		/* pkt > pkt_end */
		if (pkt->range == BEYOND_PKT_END)
			/* pkt has at last one extra byte beyond pkt_end */
			return opcode == BPF_JGT;
		break;
	case BPF_JLT:
		/* pkt < pkt_end */
		fallthrough;
	case BPF_JGE:
		/* pkt >= pkt_end */
		if (pkt->range == BEYOND_PKT_END || pkt->range == AT_PKT_END)
			return opcode == BPF_JGE;
		break;
	}
	return -1;
}

/* compute branch direction of the expression "if (<reg1> opcode <reg2>) goto target;"
 * and return:
 *  1 - branch will be taken and "goto target" will be executed
 *  0 - branch will not be taken and fall-through to next insn
 * -1 - unknown. Example: "if (reg1 < 5)" is unknown when register value
 *      range [0,10]
 */
static int is_branch_taken(struct bpf_verifier_env *env, struct bpf_reg_state *reg1,
			   struct bpf_reg_state *reg2, u8 opcode, bool is_jmp32)
{
	if (reg_is_pkt_pointer_any(reg1) && reg_is_pkt_pointer_any(reg2) && !is_jmp32)
		return is_pkt_ptr_branch_taken(reg1, reg2, opcode);

	/* Two pointers to one object have the order of their offsets */
	if (reg1->type != SCALAR_VALUE && !is_jmp32 && opcode != BPF_JSET && env->bypass_spec_v1 &&
	    !(reg1->type & PTR_UNTRUSTED) && bpf_same_memory_origin(reg1, reg2)) {
		/* an object can be at a low address, but not in the first page */
		struct cnum64 lim = cnum64_from_srange(opcode == BPF_JEQ || opcode == BPF_JNE ?
						       -BPF_MAX_VAR_OFF : -SZ_4K, BPF_MAX_VAR_OFF);

		if (!cnum64_is_subset(lim, reg1->r64) || !cnum64_is_subset(lim, reg2->r64))
			return -1;
		return is_scalar_branch_taken(env, reg1, reg2, bpf_signed_opcode(opcode), false);
	}

	if (__is_pointer_value(false, reg1) || __is_pointer_value(false, reg2)) {
		u64 val;

		/*
		 * The low 32 bits of a valid pointer may well be zero, hence
		 * nothing below applies to a 32-bit comparison.
		 */
		if (is_jmp32)
			return -1;

		/* arrange that reg2 is a scalar, and reg1 is a pointer */
		if (!is_reg_const(reg2, is_jmp32)) {
			opcode = bpf_flip_opcode(opcode);
			swap(reg1, reg2);
		}
		/* and ensure that reg2 is a constant */
		if (!is_reg_const(reg2, is_jmp32))
			return -1;

		if (!reg_not_null(env, reg1))
			return -1;

		/* If pointer is valid tests against zero will fail so we can
		 * use this to direct branch taken.
		 */
		val = scalar_const_value(scalar_of(reg2), is_jmp32);
		if (val != 0)
			return -1;

		switch (opcode) {
		case BPF_JEQ:
			return 0;
		case BPF_JNE:
			return 1;
		default:
			return -1;
		}
	}

	/* now deal with two scalars, but not necessarily constants */
	return is_scalar_branch_taken(env, reg1, reg2, opcode, is_jmp32);
}

/* Opcode that corresponds to a *false* branch condition.
 * E.g., if r1 < r2, then reverse (false) condition is r1 >= r2
 */
u8 bpf_rev_opcode(u8 opcode)
{
	switch (opcode) {
	case BPF_JEQ:		return BPF_JNE;
	case BPF_JNE:		return BPF_JEQ;
	/* JSET doesn't have it's reverse opcode in BPF, so add
	 * BPF_X flag to denote the reverse of that operation
	 */
	case BPF_JSET:		return BPF_JSET | BPF_X;
	case BPF_JSET | BPF_X:	return BPF_JSET;
	case BPF_JGE:		return BPF_JLT;
	case BPF_JGT:		return BPF_JLE;
	case BPF_JLE:		return BPF_JGT;
	case BPF_JLT:		return BPF_JGE;
	case BPF_JSGE:		return BPF_JSLT;
	case BPF_JSGT:		return BPF_JSLE;
	case BPF_JSLE:		return BPF_JSGT;
	case BPF_JSLT:		return BPF_JSGE;
	default:		return 0;
	}
}

/* Refine range knowledge for <a> <op> <b> conditional operation. */
void scalars_refine_cond_op(struct scalar *a, struct scalar *b, u8 opcode, bool is_jmp32)
{
	struct tnum t;
	u64 val;

	/* In case of GE/GT/SGE/JST, reuse LE/LT/SLE/SLT logic from below */
	switch (opcode) {
	case BPF_JGE:
	case BPF_JGT:
	case BPF_JSGE:
	case BPF_JSGT:
		opcode = bpf_flip_opcode(opcode);
		swap(a, b);
		break;
	default:
		break;
	}

	switch (opcode) {
	case BPF_JEQ:
		if (is_jmp32) {
			a->r32 = cnum32_intersect(a->r32, b->r32);
			b->r32 = a->r32;

			t = tnum_intersect(tnum_subreg(a->var_off), tnum_subreg(b->var_off));
			a->var_off = tnum_with_subreg(a->var_off, t);
			b->var_off = tnum_with_subreg(b->var_off, t);
		} else {
			a->r64 = cnum64_intersect(a->r64, b->r64);
			b->r64 = a->r64;

			a->var_off = tnum_intersect(a->var_off, b->var_off);
			b->var_off = a->var_off;
		}
		break;
	case BPF_JNE:
		if (!scalar_is_const(b, is_jmp32))
			swap(a, b);
		if (!scalar_is_const(b, is_jmp32))
			break;

		/* try to recompute the bound of a if b is a const and
		 * is exactly the edge of a.
		 */
		val = scalar_const_value(b, is_jmp32);
		if (is_jmp32) {
			/* Complement of the range [val, val] as cnum32. */
			cnum32_intersect_with(&a->r32, (struct cnum32){ val + 1, U32_MAX - 1 });
		} else {
			/* Complement of the range [val, val] as cnum64. */
			cnum64_intersect_with(&a->r64, (struct cnum64){ val + 1, U64_MAX - 1 });
		}
		break;
	case BPF_JSET:
		if (!scalar_is_const(b, is_jmp32))
			swap(a, b);
		if (!scalar_is_const(b, is_jmp32))
			break;
		val = scalar_const_value(b, is_jmp32);
		/* BPF_JSET (i.e., TRUE branch, *not* BPF_JSET | BPF_X)
		 * requires single bit to learn something useful. E.g., if we
		 * know that `r1 & 0x3` is true, then which bits (0, 1, or both)
		 * are actually set? We can learn something definite only if
		 * it's a single-bit value to begin with.
		 *
		 * BPF_JSET | BPF_X (i.e., negation of BPF_JSET) doesn't have
		 * this restriction. I.e., !(r1 & 0x3) means neither bit 0 nor
		 * bit 1 is set, which we can readily use in adjustments.
		 */
		if (hweight64(val) != 1)
			break;
		if (is_jmp32) {
			t = tnum_or(tnum_subreg(a->var_off), tnum_const(val));
			a->var_off = tnum_with_subreg(a->var_off, t);
		} else {
			a->var_off = tnum_or(a->var_off, tnum_const(val));
		}
		break;
	case BPF_JSET | BPF_X: /* reverse of BPF_JSET, see bpf_rev_opcode() */
		if (!scalar_is_const(b, is_jmp32))
			swap(a, b);
		if (!scalar_is_const(b, is_jmp32))
			break;
		val = scalar_const_value(b, is_jmp32);
		/* Forget the ranges before narrowing tnums, to avoid invariant
		 * violations if we're on a dead branch.
		 */
		__mark_scalar_unbounded(a);
		scalar_step_reset(a);
		if (is_jmp32) {
			t = tnum_and(tnum_subreg(a->var_off), tnum_const(~val));
			a->var_off = tnum_with_subreg(a->var_off, t);
		} else {
			a->var_off = tnum_and(a->var_off, tnum_const(~val));
		}
		break;
	case BPF_JLE:
		if (is_jmp32) {
			cnum32_intersect_with_urange(&a->r32, 0, cnum32_umax(b->r32));
			cnum32_intersect_with_urange(&b->r32, cnum32_umin(a->r32), U32_MAX);
		} else {
			cnum64_intersect_with_urange(&a->r64, 0, cnum64_umax(b->r64));
			cnum64_intersect_with_urange(&b->r64, cnum64_umin(a->r64), U64_MAX);
		}
		break;
	case BPF_JLT:
		if (is_jmp32) {
			cnum32_intersect_with_urange(&a->r32, 0, cnum32_umax(b->r32) - 1);
			cnum32_intersect_with_urange(&b->r32, cnum32_umin(a->r32) + 1, U32_MAX);
		} else {
			cnum64_intersect_with_urange(&a->r64, 0, cnum64_umax(b->r64) - 1);
			cnum64_intersect_with_urange(&b->r64, cnum64_umin(a->r64) + 1, U64_MAX);
		}
		break;
	case BPF_JSLE:
		if (is_jmp32) {
			cnum32_intersect_with_srange(&a->r32, S32_MIN, cnum32_smax(b->r32));
			cnum32_intersect_with_srange(&b->r32, cnum32_smin(a->r32), S32_MAX);
		} else {
			cnum64_intersect_with_srange(&a->r64, S64_MIN, cnum64_smax(b->r64));
			cnum64_intersect_with_srange(&b->r64, cnum64_smin(a->r64), S64_MAX);
		}
		break;
	case BPF_JSLT:
		if (is_jmp32) {
			cnum32_intersect_with_srange(&a->r32, S32_MIN, cnum32_smax(b->r32) - 1);
			cnum32_intersect_with_srange(&b->r32, cnum32_smin(a->r32) + 1, S32_MAX);
		} else {
			cnum64_intersect_with_srange(&a->r64, S64_MIN, cnum64_smax(b->r64) - 1);
			cnum64_intersect_with_srange(&b->r64, cnum64_smin(a->r64) + 1, S64_MAX);
		}
		break;
	default:
		return;
	}
}

/* Check for invariant violations on the registers for both branches of a condition */
static int regs_bounds_sanity_check_branches(struct bpf_verifier_env *env)
{
	int err;

	err = reg_bounds_sanity_check(env, &env->true_reg1, "true_reg1");
	err = err ?: reg_bounds_sanity_check(env, &env->true_reg2, "true_reg2");
	err = err ?: reg_bounds_sanity_check(env, &env->false_reg1, "false_reg1");
	err = err ?: reg_bounds_sanity_check(env, &env->false_reg2, "false_reg2");
	return err;
}

static void mark_ptr_or_null_reg(struct bpf_func_state *state,
				 struct bpf_reg_state *reg, u32 id,
				 bool is_null)
{
	if (type_may_be_null(reg->type) && reg->id == id &&
	    (is_rcu_reg(reg) || !WARN_ON_ONCE(!reg->id))) {
		/* Old offset should have been known-zero, because we don't
		 * allow pointer arithmetic on pointers that might be NULL.
		 * If we see this happening, don't convert the register.
		 *
		 * But in some cases, some helpers that return local kptrs
		 * advance offset for the returned pointer. In those cases,
		 * it is fine to expect to see reg->var_off.
		 */
		if (!(type_is_ptr_alloc_obj(reg->type) || type_is_non_owning_ref(reg->type)) &&
		    WARN_ON_ONCE(!tnum_equals_const(reg->var_off, 0)))
			return;
		if (is_null) {
			/* We don't need id from this point
			 * onwards anymore, thus we should better reset it,
			 * so that states have chances to be equal.
			 */
			__mark_reg_known_zero(reg);
			reg->type = SCALAR_VALUE;

			return;
		}

		mark_ptr_not_null_reg(reg);

		/*
		 * reg->id is preserved for object relationship tracking
		 * and spin_lock lock state tracking
		 */
	}
}

/*
 * Returns the entry of the reference @id if the caller of frame 0 holds it.
 *
 * A function that is verified separately has the references of its caller in refs[], but not the
 * caller's registers. When it finds such a pointer to be NULL, the reference stays, marked
 * found_null. If the function returns, the call is verified once more in the frames of the caller,
 * see bpf_flow_return(). If it is cancelled or unwinds, the caller holds the reference without the
 * mark, and the landing pad after the call has to test the pointer for NULL.
 */
static struct bpf_reference_state *ref_of_caller(struct bpf_verifier_state *st, u32 id)
{
	u32 i;

	for (i = 0; i < st->frame[0]->entry_refs; i++)
		if (st->refs[i].type == REF_TYPE_PTR && st->refs[i].id == id)
			return &st->refs[i];
	return NULL;
}

/* The logic is similar to find_good_pkt_pointers(), both could eventually
 * be folded together at some point.
 */
static void mark_ptr_or_null_regs(struct bpf_verifier_state *vstate, u32 regno,
				  bool is_null)
{
	struct bpf_func_state *state = vstate->frame[vstate->curframe];
	struct bpf_reg_state *regs = state->regs, *reg;
	struct bpf_reference_state *ref;
	u32 id = regs[regno].id;

	if (is_null && find_reference_state(vstate, id)) {
		ref = ref_of_caller(vstate, id);
		if (ref)
			ref->found_null = true;
		else
			/* regs[regno] is in the " == NULL" branch.
			 * No one could have freed the reference state before
			 * doing the NULL check.
			 */
			WARN_ON_ONCE(__release_reference_nomark(vstate, id));
	}

	bpf_for_each_reg_in_vstate(vstate, state, reg, ({
		mark_ptr_or_null_reg(state, reg, id, is_null);
	}));
}

static bool try_match_pkt_pointers(const struct bpf_insn *insn,
				   struct bpf_reg_state *dst_reg,
				   struct bpf_reg_state *src_reg,
				   struct bpf_verifier_state *this_branch,
				   struct bpf_verifier_state *other_branch)
{
	if (BPF_SRC(insn->code) != BPF_X)
		return false;

	/* Pointers are always 64-bit. */
	if (BPF_CLASS(insn->code) == BPF_JMP32)
		return false;

	switch (BPF_OP(insn->code)) {
	case BPF_JGT:
		if ((dst_reg->type == PTR_TO_PACKET &&
		     src_reg->type == PTR_TO_PACKET_END) ||
		    (dst_reg->type == PTR_TO_PACKET_META &&
		     reg_is_init_pkt_pointer(src_reg, PTR_TO_PACKET))) {
			/* pkt_data' > pkt_end, pkt_meta' > pkt_data */
			find_good_pkt_pointers(this_branch, dst_reg,
					       dst_reg->type, false);
			mark_pkt_end(other_branch, insn->dst_reg, true);
		} else if ((dst_reg->type == PTR_TO_PACKET_END &&
			    src_reg->type == PTR_TO_PACKET) ||
			   (reg_is_init_pkt_pointer(dst_reg, PTR_TO_PACKET) &&
			    src_reg->type == PTR_TO_PACKET_META)) {
			/* pkt_end > pkt_data', pkt_data > pkt_meta' */
			find_good_pkt_pointers(other_branch, src_reg,
					       src_reg->type, true);
			mark_pkt_end(this_branch, insn->src_reg, false);
		} else {
			return false;
		}
		break;
	case BPF_JLT:
		if ((dst_reg->type == PTR_TO_PACKET &&
		     src_reg->type == PTR_TO_PACKET_END) ||
		    (dst_reg->type == PTR_TO_PACKET_META &&
		     reg_is_init_pkt_pointer(src_reg, PTR_TO_PACKET))) {
			/* pkt_data' < pkt_end, pkt_meta' < pkt_data */
			find_good_pkt_pointers(other_branch, dst_reg,
					       dst_reg->type, true);
			mark_pkt_end(this_branch, insn->dst_reg, false);
		} else if ((dst_reg->type == PTR_TO_PACKET_END &&
			    src_reg->type == PTR_TO_PACKET) ||
			   (reg_is_init_pkt_pointer(dst_reg, PTR_TO_PACKET) &&
			    src_reg->type == PTR_TO_PACKET_META)) {
			/* pkt_end < pkt_data', pkt_data > pkt_meta' */
			find_good_pkt_pointers(this_branch, src_reg,
					       src_reg->type, false);
			mark_pkt_end(other_branch, insn->src_reg, true);
		} else {
			return false;
		}
		break;
	case BPF_JGE:
		if ((dst_reg->type == PTR_TO_PACKET &&
		     src_reg->type == PTR_TO_PACKET_END) ||
		    (dst_reg->type == PTR_TO_PACKET_META &&
		     reg_is_init_pkt_pointer(src_reg, PTR_TO_PACKET))) {
			/* pkt_data' >= pkt_end, pkt_meta' >= pkt_data */
			find_good_pkt_pointers(this_branch, dst_reg,
					       dst_reg->type, true);
			mark_pkt_end(other_branch, insn->dst_reg, false);
		} else if ((dst_reg->type == PTR_TO_PACKET_END &&
			    src_reg->type == PTR_TO_PACKET) ||
			   (reg_is_init_pkt_pointer(dst_reg, PTR_TO_PACKET) &&
			    src_reg->type == PTR_TO_PACKET_META)) {
			/* pkt_end >= pkt_data', pkt_data >= pkt_meta' */
			find_good_pkt_pointers(other_branch, src_reg,
					       src_reg->type, false);
			mark_pkt_end(this_branch, insn->src_reg, true);
		} else {
			return false;
		}
		break;
	case BPF_JLE:
		if ((dst_reg->type == PTR_TO_PACKET &&
		     src_reg->type == PTR_TO_PACKET_END) ||
		    (dst_reg->type == PTR_TO_PACKET_META &&
		     reg_is_init_pkt_pointer(src_reg, PTR_TO_PACKET))) {
			/* pkt_data' <= pkt_end, pkt_meta' <= pkt_data */
			find_good_pkt_pointers(other_branch, dst_reg,
					       dst_reg->type, false);
			mark_pkt_end(this_branch, insn->dst_reg, true);
		} else if ((dst_reg->type == PTR_TO_PACKET_END &&
			    src_reg->type == PTR_TO_PACKET) ||
			   (reg_is_init_pkt_pointer(dst_reg, PTR_TO_PACKET) &&
			    src_reg->type == PTR_TO_PACKET_META)) {
			/* pkt_end <= pkt_data', pkt_data <= pkt_meta' */
			find_good_pkt_pointers(this_branch, src_reg,
					       src_reg->type, true);
			mark_pkt_end(other_branch, insn->src_reg, false);
		} else {
			return false;
		}
		break;
	default:
		return false;
	}

	return true;
}

/* a == b (mod 2^N) implies a == b if both fit in uN or both fit in sN. N is @bits. */
bool scalars_fit_in_bits(const struct scalar *a, const struct scalar *b, u32 bits)
{
	u64 umax = GENMASK_ULL(bits - 1, 0);
	s64 smax = umax >> 1;

	return (cnum64_umax(a->r64) <= umax && cnum64_umax(b->r64) <= umax) ||
	       (cnum64_smin(a->r64) >= -smax - 1 && cnum64_smax(a->r64) <= smax &&
		cnum64_smin(b->r64) >= -smax - 1 && cnum64_smax(b->r64) <= smax);
}

/*
 * The values of @dst and @src are equal in their low @bits bits: @dst becomes the intersection.
 * Fewer than 32 bits say nothing about a range. Returns false if the intersection is empty.
 * Then no execution gets here with these values, and @dst does not change.
 */
bool scalar_intersect(struct scalar *dst, const struct scalar *src, u32 bits)
{
	struct tnum a = dst->var_off, b = src->var_off;
	struct scalar s = *dst;

	if (scalars_fit_in_bits(dst, src, bits))
		bits = 64;
	if (bits < 64)
		b = tnum_or(tnum_cast(b, bits / BITS_PER_BYTE), tnum_lshift(tnum_unknown, bits));
	/* tnum_intersect() of two tnums that don't overlap is not empty */
	if (!tnum_overlap(a, b))
		return false;
	s.var_off = tnum_intersect(a, b);
	/*
	 * Equal in 64 bits is equal in the low 32 bits too. 'if w1 s> 200' on a zero extended int
	 * refines nothing but the 32-bit range.
	 */
	if (bits >= 32)
		s.r32 = cnum32_intersect(dst->r32, src->r32);
	if (bits == 64) {
		s.r64 = cnum64_intersect(dst->r64, src->r64);
		if (src->step % dst->step == 0) {
			if (src->base % dst->step != dst->base)
				return false;
			s.step = src->step;
			s.base = src->base;
		}
		s.r64 = cnum64_intersect_linear(s.r64, s.base, s.step);
	}
	scalar_bounds_sync(&s);
	if (scalar_is_empty(&s) || const_tnum_range_mismatch(&s) ||
	    const_tnum_range_mismatch_32(&s))
		return false;
	*dst = s;
	return true;
}

/*
 * One branch of the jump @insn is dead, the current state takes the other one. @reg1 and @reg2 are
 * the operands as that branch refines them. They hold every value that takes it, whether the other
 * branch is dead or not.
 */
static int refine_live_branch(struct bpf_verifier_env *env, struct bpf_insn *insn,
			      struct bpf_reg_state *reg1, struct bpf_reg_state *reg2)
{
	struct bpf_reg_state *regs = cur_regs(env);
	bool empty;
	int err;

	/* is_branch_taken() knew the branch before it refined anything */
	if (reg_value_equal(reg1, &regs[insn->dst_reg]) &&
	    (BPF_SRC(insn->code) == BPF_K || reg_value_equal(reg2, &regs[insn->src_reg])))
		return 0;
	/*
	 * The fall-through branch of JSET forgets the ranges. Or this branch is dead too: the path
	 * is infeasible. The registers are left as they are.
	 */
	empty = reg_is_empty(reg1) || reg_is_empty(reg2);
	env->cur_state->infeasible |= empty;
	if (BPF_OP(insn->code) == BPF_JSET || empty)
		return 0;
	err = reg_bounds_sanity_check(env, reg1, "live_reg1");
	err = err ?: reg_bounds_sanity_check(env, reg2, "live_reg2");
	if (err)
		return err;

	regs[insn->dst_reg] = *reg1;
	if (BPF_SRC(insn->code) == BPF_X)
		regs[insn->src_reg] = *reg2;
	return 0;
}

/* How many values of @reg are before the end of the order of @insn? 0 if all of them are. */
static u64 values_to_end(const struct bpf_insn *insn, const struct bpf_reg_state *reg)
{
	u8 op = BPF_OP(insn->code);
	bool sign = op == BPF_JSGT || op == BPF_JSGE || op == BPF_JSLT || op == BPF_JSLE;
	u64 first = sign ? S64_MIN : 0;
	u32 cnt32 = (first >> 32) - reg->r32.base;
	u64 cnt = first - reg->r64.base;

	if (BPF_CLASS(insn->code) == BPF_JMP32)
		return cnt32 <= reg->r32.size && reg->r32.size != U32_MAX ? cnt32 : 0;
	return cnt <= reg->r64.size && reg->r64.size != U64_MAX ? cnt : 0;
}

/*
 * A jump can cut a range in two: 'x u>= 3' leaves -4..-1 and 3 of -4..3. One range has both and
 * all values between them. So a state that knows less is proven where this one is not.
 * Do the jump for the values before the end of the order, then again for the values after it.
 * Returns 1 if the current state has fewer values now.
 */
static int cut_range(struct bpf_verifier_env *env, const struct bpf_insn *insn, u32 regno,
		     const struct bpf_reg_state *taken, const struct bpf_reg_state *not_taken)
{
	struct bpf_verifier_state *st = env->cur_state, *other;
	struct bpf_reg_state *reg = &cur_regs(env)[regno], front = *reg, back = *reg;
	u64 cnt = values_to_end(insn, reg);
	u8 op = BPF_OP(insn->code);
	const struct bpf_reg_state *equal = op == BPF_JEQ ? taken : not_taken;

	/* 'x != 0' is 'x u> 0' */
	if ((op == BPF_JEQ || op == BPF_JNE) && !tnum_equals_const(tnum_subreg(equal->var_off), 0))
		return 0;
	if (op == BPF_JSET || reg->type != SCALAR_VALUE || !cnt ||
	    !(values_to_end(insn, taken) || values_to_end(insn, not_taken)))
		return 0;
	env->imprecise |= !env->err;
	if (!env->path_sensitive && !bpf_xreg_in_deps(env, st, st->curframe, regno))
		return 0;
	if (BPF_CLASS(insn->code) == BPF_JMP32) {
		front.r32.size = cnt - 1;
		back.r32.base += cnt;
		back.r32.size -= cnt;
	} else {
		front.r64.size = cnt - 1;
		back.r64.base += cnt;
		back.r64.size -= cnt;
	}
	reg_bounds_sync(&front);
	reg_bounds_sync(&back);
	if (reg_is_empty(&front) || reg_is_empty(&back))
		return 0;
	other = push_stack(env, env->insn_idx, env->insn_idx, false);
	if (IS_ERR(other))
		return PTR_ERR(other);
	env->head->again = true;
	other->frame[other->curframe]->regs[regno] = back;
	*reg = front;
	return 1;
}

static int check_cond_jmp_op(struct bpf_verifier_env *env,
			     struct bpf_insn *insn, int *insn_idx)
{
	struct cnum64 near = cnum64_from_srange(-MAX_PACKET_OFF, 2 * MAX_PACKET_OFF);
	struct bpf_verifier_state *this_branch = env->cur_state;
	struct bpf_verifier_state *other_branch;
	struct bpf_reg_state *regs = this_branch->frame[this_branch->curframe]->regs;
	struct bpf_reg_state *dst_reg, *other_branch_regs, *src_reg = NULL;
	struct bpf_reg_state *eq_branch_regs;
	u8 opcode = BPF_OP(insn->code);
	bool is_jmp32;
	int pred = -1;
	int err;

	/* Only conditional jumps are expected to reach here. */
	if (opcode == BPF_JA || opcode > BPF_JCOND) {
		verbose(env, "invalid BPF_JMP/JMP32 opcode %x\n", opcode);
		return -EINVAL;
	}

	if (bpf_is_unwind_goto(insn)) {
		if (!env->cur_state->unwound)
			return 0;
		/* what the kernel unwinds does not get here, see check_unwound_arrival() */
		if (verifier_bug_if(env->cur_state->unwound != BPF_UNWOUND, env,
				    "unwind_goto at insn %d is taken for cancel_exit", *insn_idx))
			return -EFAULT;
		env->cur_state->unwound = false;
		*insn_idx += insn->off;
		return 0;
	}

	if (opcode == BPF_JCOND) {
		struct bpf_verifier_state *queued_st;
		int idx = *insn_idx;

		/* At a site the frame is cancelled here, and no state takes the jump. */
		err = check_may_goto_site(env);
		if (err)
			return min(err, 0);

		/* branch out 'fallthrough' insn as a new state to explore */
		queued_st = push_stack(env, idx + 1, idx, false);
		if (IS_ERR(queued_st))
			return PTR_ERR(queued_st);

		*insn_idx += insn->off;
		return 0;
	}

	/* check src2 operand */
	err = check_reg_arg(env, insn->dst_reg, SRC_OP);
	if (err)
		return err;

	dst_reg = &regs[insn->dst_reg];
	if (BPF_SRC(insn->code) == BPF_X) {
		/* check src1 operand */
		err = check_reg_arg(env, insn->src_reg, SRC_OP);
		if (err)
			return err;

		src_reg = &regs[insn->src_reg];
		/* A header and a 16-bit length fit. If a pointer wraps, it leaks the address. */
		if (!(reg_is_pkt_pointer_any(dst_reg) && reg_is_pkt_pointer_any(src_reg) &&
		      cnum64_is_subset(near, dst_reg->r64) &&
		      cnum64_is_subset(near, src_reg->r64)) &&
		    is_pointer_value(env, insn->src_reg)) {
			verbose(env, "R%d pointer comparison prohibited\n",
				insn->src_reg);
			return -EACCES;
		}

	} else {
		src_reg = &env->fake_reg[0];
		memset(src_reg, 0, sizeof(*src_reg));
		src_reg->type = SCALAR_VALUE;
		__mark_reg_known(src_reg, insn->imm);
	}

	is_jmp32 = BPF_CLASS(insn->code) == BPF_JMP32;
again:
	env->false_reg1 = *dst_reg;
	env->false_reg2 = *src_reg;
	env->true_reg1 = *dst_reg;
	env->true_reg2 = *src_reg;
	bpf_collect_iv_thresholds(env);
	pred = is_branch_taken(env, dst_reg, src_reg, opcode, is_jmp32);
	if (pred == 1) {
		/* Only follow the goto, ignore fall-through. If needed, push
		 * the fall-through branch for simulation under speculative
		 * execution.
		 */
		if (!env->bypass_spec_v1) {
			err = sanitize_speculative_path(env, insn, *insn_idx + 1, *insn_idx);
			if (err < 0)
				return err;
		}
		err = refine_live_branch(env, insn, &env->true_reg1, &env->true_reg2);
		if (err)
			return err;
		bpf_equations_jump(env, this_branch, *insn_idx, true);
		if (env->log.level & BPF_LOG_LEVEL)
			print_insn_state(env, this_branch, this_branch->curframe);
		*insn_idx += insn->off;
		return 0;
	} else if (pred == 0) {
		/* Only follow the fall-through branch, since that's where the
		 * program will go. If needed, push the goto branch for
		 * simulation under speculative execution.
		 */
		if (!env->bypass_spec_v1) {
			err = sanitize_speculative_path(env, insn, *insn_idx + insn->off + 1,
							*insn_idx);
			if (err < 0)
				return err;
		}
		err = refine_live_branch(env, insn, &env->false_reg1, &env->false_reg2);
		if (err)
			return err;
		bpf_equations_jump(env, this_branch, *insn_idx, false);
		if (env->log.level & BPF_LOG_LEVEL)
			print_insn_state(env, this_branch, this_branch->curframe);
		return 0;
	}

	err = cut_range(env, insn, insn->dst_reg, &env->true_reg1, &env->false_reg1);
	if (!err && BPF_SRC(insn->code) == BPF_X)
		err = cut_range(env, insn, insn->src_reg, &env->true_reg2, &env->false_reg2);
	if (err > 0)
		goto again;
	if (err)
		return err;

	other_branch = push_stack(env, *insn_idx + insn->off + 1, *insn_idx, false);
	if (IS_ERR(other_branch))
		return PTR_ERR(other_branch);
	other_branch_regs = other_branch->frame[other_branch->curframe]->regs;

	err = regs_bounds_sanity_check_branches(env);
	if (err)
		return err;

	*dst_reg = env->false_reg1;
	*src_reg = env->false_reg2;
	other_branch_regs[insn->dst_reg] = env->true_reg1;
	if (BPF_SRC(insn->code) == BPF_X)
		other_branch_regs[insn->src_reg] = env->true_reg2;

	/* if one pointer register is compared to another pointer
	 * register check if PTR_MAYBE_NULL could be lifted.
	 * E.g. register A - maybe null
	 *      register B - not null
	 * for JNE A, B, ... - A is not null in the false branch;
	 * for JEQ A, B, ... - A is not null in the true branch.
	 *
	 * Since PTR_TO_BTF_ID points to a kernel struct that does
	 * not need to be null checked by the BPF program, i.e.,
	 * could be null even without PTR_MAYBE_NULL marking, so
	 * only propagate nullness when neither reg is that type.
	 */
	if (!is_jmp32 && BPF_SRC(insn->code) == BPF_X &&
	    __is_pointer_value(false, src_reg) && __is_pointer_value(false, dst_reg) &&
	    base_type(src_reg->type) != PTR_TO_BTF_ID &&
	    base_type(dst_reg->type) != PTR_TO_BTF_ID) {
		eq_branch_regs = NULL;
		switch (opcode) {
		case BPF_JEQ:
			eq_branch_regs = other_branch_regs;
			break;
		case BPF_JNE:
			eq_branch_regs = regs;
			break;
		default:
			/* do nothing */
			break;
		}
		if (eq_branch_regs) {
			/* src == dst && dst != NULL => src != NULL */
			if (reg_not_null(env, dst_reg) && type_may_be_null(src_reg->type))
				mark_ptr_not_null_reg(&eq_branch_regs[insn->src_reg]);
			/* src == dst && src != NULL => dst != NULL */
			if (reg_not_null(env, src_reg) && type_may_be_null(dst_reg->type))
				mark_ptr_not_null_reg(&eq_branch_regs[insn->dst_reg]);
		}
	}

	/* detect if R == 0 where R is returned from bpf_map_lookup_elem().
	 * Also does the same detection for a register whose the value is
	 * known to be 0.
	 * NOTE: these optimizations below are related with pointer comparison
	 *       which will never be JMP32.
	 */
	if (!is_jmp32 && (opcode == BPF_JEQ || opcode == BPF_JNE) &&
	    type_may_be_null(dst_reg->type) &&
	    ((BPF_SRC(insn->code) == BPF_K && insn->imm == 0) ||
	     (BPF_SRC(insn->code) == BPF_X && bpf_register_is_null(src_reg)))) {
		/* Mark all identical registers in each branch as either
		 * safe or unknown depending R == 0 or R != 0 conditional.
		 */
		mark_ptr_or_null_regs(this_branch, insn->dst_reg,
				      opcode == BPF_JNE);
		mark_ptr_or_null_regs(other_branch, insn->dst_reg,
				      opcode == BPF_JEQ);
	} else if (!try_match_pkt_pointers(insn, dst_reg, &regs[insn->src_reg],
					   this_branch, other_branch) &&
		   is_pointer_value(env, insn->dst_reg)) {
		verbose(env, "R%d pointer comparison prohibited\n",
			insn->dst_reg);
		return -EACCES;
	}
	/* last: the code above takes the operands of one branch for both */
	bpf_equations_jump(env, this_branch, *insn_idx, false);
	bpf_equations_jump(env, other_branch, *insn_idx, true);
	if (env->log.level & BPF_LOG_LEVEL)
		print_insn_state(env, this_branch, this_branch->curframe);
	return 0;
}

/* verify BPF_LD_IMM64 instruction */
static int check_ld_imm(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_insn_aux_data *aux = cur_aux(env);
	struct bpf_reg_state *regs = cur_regs(env);
	struct bpf_reg_state *dst_reg;
	struct bpf_map *map;
	int err;

	if (BPF_SIZE(insn->code) != BPF_DW) {
		verbose(env, "invalid BPF_LD_IMM insn\n");
		return -EINVAL;
	}

	err = check_reg_arg(env, insn->dst_reg, DST_OP);
	if (err)
		return err;

	dst_reg = &regs[insn->dst_reg];
	bpf_diag_mod_begin(env, dst_reg, NULL, BPF_DIAG_MOD_WRITE);
	if (insn->src_reg == 0) {
		u64 imm = ((u64)(insn + 1)->imm << 32) | (u32)insn->imm;

		dst_reg->type = SCALAR_VALUE;
		__mark_reg_known(&regs[insn->dst_reg], imm);
		bpf_diag_mod_end(env);
		return 0;
	}

	/* All special src_reg cases are listed below. From this point onwards
	 * we either succeed and assign a corresponding dst_reg->type after
	 * zeroing the offset, or fail and reject the program.
	 */
	mark_reg_known_zero(env, regs, insn->dst_reg);

	if (insn->src_reg == BPF_PSEUDO_BTF_ID) {
		dst_reg->type = aux->btf_var.reg_type;
		switch (base_type(dst_reg->type)) {
		case PTR_TO_MEM:
			dst_reg->mem_size = aux->btf_var.mem_size;
			break;
		case PTR_TO_BTF_ID:
			dst_reg->btf = aux->btf_var.btf;
			dst_reg->btf_id = aux->btf_var.btf_id;
			break;
		default:
			verifier_bug(env, "pseudo btf id: unexpected dst reg type");
			return -EFAULT;
		}
		bpf_diag_mod_end(env);
		return 0;
	}

	if (insn->src_reg == BPF_PSEUDO_FUNC) {
		struct bpf_prog_aux *aux = env->prog->aux;
		u32 subprogno = bpf_find_subprog(env,
						 env->insn_idx + insn->imm + 1);

		if (!aux->func_info) {
			verbose(env, "missing btf func_info\n");
			return -EINVAL;
		}
		if (aux->func_info_aux[subprogno].linkage != BTF_FUNC_STATIC) {
			verbose(env, "callback function not static\n");
			return -EINVAL;
		}
		/*
		 * When env->subprog_cnt == 1 this instruction won't be rewritten
		 * to hold a real function address. Assume that no usable program
		 * combines e.g. main and timer callback and just reject here.
		 */
		if (bpf_subprog_is_main(env, subprogno)) {
			verbose(env, "callback function cannot be the main program\n");
			return -EINVAL;
		}

		dst_reg->type = PTR_TO_FUNC;
		dst_reg->subprogno = subprogno;
		bpf_diag_mod_end(env);
		return 0;
	}

	map = env->used_maps[aux->map_index];

	if (insn->src_reg == BPF_PSEUDO_MAP_VALUE ||
	    insn->src_reg == BPF_PSEUDO_MAP_IDX_VALUE) {
		if (map->map_type == BPF_MAP_TYPE_ARENA) {
			bpf_mark_reg_unknown(dst_reg);
			bpf_diag_mod_end(env);
			return 0;
		}
		__mark_reg_known(dst_reg, aux->map_off);
		dst_reg->type = PTR_TO_MAP_VALUE;
		dst_reg->map_ptr = map;
		if (bpf_map_is_percpu_map(map->map_type))
			env->prog->percpu_state = true;
		WARN_ON_ONCE(map->map_type != BPF_MAP_TYPE_INSN_ARRAY &&
			     map->max_entries != 1);
		/* We want reg->id to be same (0) as map_value is not distinct */
	} else if (insn->src_reg == BPF_PSEUDO_MAP_FD ||
		   insn->src_reg == BPF_PSEUDO_MAP_IDX) {
		dst_reg->type = CONST_PTR_TO_MAP;
		dst_reg->map_ptr = map;
	} else {
		verifier_bug(env, "unexpected src reg value for ldimm64");
		return -EFAULT;
	}

	bpf_diag_mod_end(env);
	return 0;
}

static bool may_access_skb(enum bpf_prog_type type)
{
	switch (type) {
	case BPF_PROG_TYPE_SOCKET_FILTER:
	case BPF_PROG_TYPE_SCHED_CLS:
	case BPF_PROG_TYPE_SCHED_ACT:
		return true;
	default:
		return false;
	}
}

/* verify safety of LD_ABS|LD_IND instructions:
 * - they can only appear in the programs where ctx == skb
 * - since they are wrappers of function calls, they scratch R1-R5 registers,
 *   preserve R6-R9, and store return value into R0
 *
 * Implicit input:
 *   ctx == skb == R6 == CTX
 *
 * Explicit input:
 *   SRC == any register
 *   IMM == 32-bit immediate
 *
 * Output:
 *   R0 - 8/16/32-bit skb data converted to cpu endianness
 */
static int check_ld_abs(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_reg_state *regs = cur_regs(env);
	static const int ctx_reg = BPF_REG_6;
	u8 mode = BPF_MODE(insn->code);
	int i, err;

	if (!may_access_skb(resolve_prog_type(env->prog))) {
		verbose(env, "BPF_LD_[ABS|IND] instructions not allowed for this program type\n");
		return -EINVAL;
	}

	for (i = state->curframe; i; i--) {
		if (state->frame[i]->in_callback_fn) {
			verbose(env, "cannot use BPF_LD_[ABS|IND] within callback\n");
			return -EINVAL;
		}
	}

	if (!env->ops->gen_ld_abs) {
		verifier_bug(env, "gen_ld_abs is null");
		return -EFAULT;
	}

	/* check whether implicit source operand (register R6) is readable */
	err = check_reg_arg(env, ctx_reg, SRC_OP);
	if (err)
		return err;

	/* Disallow usage of BPF_LD_[ABS|IND] with reference tracking, as
	 * gen_ld_abs() may terminate the program at runtime, leading to
	 * reference leak.
	 */
	err = check_resource_leak(env, true, "BPF_LD_[ABS|IND]");
	if (err)
		return err;

	if (regs[ctx_reg].type != PTR_TO_CTX) {
		verbose(env,
			"at the time of BPF_LD_ABS|IND R6 != pointer to skb\n");
		return -EINVAL;
	}

	if (mode == BPF_IND) {
		/* check explicit source operand */
		err = check_reg_arg(env, insn->src_reg, SRC_OP);
		if (err)
			return err;

		if (is_pointer_value(env, insn->src_reg)) {
			verbose(env, "R%d leaks addr as packet offset\n",
				insn->src_reg);
			return -EACCES;
		}
	}

	err = check_ptr_off_reg(env, &regs[ctx_reg], ctx_reg);
	if (err < 0)
		return err;

	/* reset caller saved regs to unreadable */
	bpf_diag_record_caller_saved(env, regs);
	bpf_diag_mod_begin(env, &regs[BPF_REG_0], NULL, BPF_DIAG_MOD_WRITE);
	for (i = 0; i < CALLER_SAVED_REGS; i++) {
		bpf_mark_reg_not_init(env, &regs[caller_saved[i]]);
		check_reg_arg(env, caller_saved[i], DST_OP_NO_MARK);
	}

	/* mark destination R0 register as readable, since it contains
	 * the value fetched from the packet.
	 * Already marked as written above.
	 */
	mark_reg_unknown(env, regs, BPF_REG_0);
	bpf_diag_mod_end(env);
	/*
	 * See bpf_gen_ld_abs() which emits a hidden BPF_EXIT with r0=0
	 * which must be explored by the verifier when in a subprog.
	 */
	if (env->cur_state->curframe) {
		struct bpf_verifier_state *branch;

		mark_reg_scratched(env, BPF_REG_0);
		branch = push_stack(env, env->insn_idx + 1, env->insn_idx, false);
		if (IS_ERR(branch))
			return PTR_ERR(branch);
		mark_reg_known_zero(env, regs, BPF_REG_0);
		err = prepare_func_exit(env, &env->insn_idx);
		if (err)
			return err;
		env->insn_idx--;
	}
	return 0;
}

static bool return_retval_range(struct bpf_verifier_env *env, struct bpf_retval_range *range)
{
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);
	const struct bpf_prog_aux *aux = env->prog->aux;
	const struct btf_type *t;

	/* Default return value range. */
	*range = retval_range(0, 1);

	switch (prog_type) {
	case BPF_PROG_TYPE_CGROUP_SOCK_ADDR:
		switch (env->prog->expected_attach_type) {
		case BPF_CGROUP_UDP4_RECVMSG:
		case BPF_CGROUP_UDP6_RECVMSG:
		case BPF_CGROUP_UNIX_RECVMSG:
		case BPF_CGROUP_INET4_GETPEERNAME:
		case BPF_CGROUP_INET6_GETPEERNAME:
		case BPF_CGROUP_UNIX_GETPEERNAME:
		case BPF_CGROUP_INET4_GETSOCKNAME:
		case BPF_CGROUP_INET6_GETSOCKNAME:
		case BPF_CGROUP_UNIX_GETSOCKNAME:
			*range = retval_range(1, 1);
			break;
		case BPF_CGROUP_INET4_BIND:
		case BPF_CGROUP_INET6_BIND:
			*range = retval_range(0, 3);
			break;
		default:
			break;
		}
		break;
	case BPF_PROG_TYPE_CGROUP_SKB:
		if (env->prog->expected_attach_type == BPF_CGROUP_INET_EGRESS)
			*range = retval_range(0, 3);
		break;
	case BPF_PROG_TYPE_CGROUP_SOCK:
	case BPF_PROG_TYPE_SOCK_OPS:
	case BPF_PROG_TYPE_CGROUP_DEVICE:
	case BPF_PROG_TYPE_CGROUP_SYSCTL:
	case BPF_PROG_TYPE_CGROUP_SOCKOPT:
		break;
	case BPF_PROG_TYPE_RAW_TRACEPOINT:
		if (!env->prog->aux->attach_btf_id)
			return false;
		*range = retval_range(0, 0);
		break;
	case BPF_PROG_TYPE_TRACING:
		switch (env->prog->expected_attach_type) {
		case BPF_TRACE_FENTRY:
		case BPF_TRACE_FEXIT:
		case BPF_TRACE_FSESSION:
		case BPF_TRACE_FENTRY_MULTI:
		case BPF_TRACE_FEXIT_MULTI:
		case BPF_TRACE_FSESSION_MULTI:
			*range = retval_range(0, 0);
			break;
		case BPF_TRACE_RAW_TP:
			return false;
		case BPF_MODIFY_RETURN:
			/* An extension replaces a global function of the program */
			if (!aux->attach_btf)
				return false;

			/* Allow only NULL or an error pointer for functions returning pointers */
			t = btf_type_skip_modifiers(aux->attach_btf,
						    aux->attach_func_proto->type, NULL);
			if (!btf_type_is_ptr(t))
				return false;
			*range = retval_range(-MAX_ERRNO, 0);
			break;
		case BPF_TRACE_ITER:
		default:
			break;
		}
		break;
	case BPF_PROG_TYPE_KPROBE:
		switch (env->prog->expected_attach_type) {
		case BPF_TRACE_KPROBE_SESSION:
		case BPF_TRACE_UPROBE_SESSION:
			break;
		default:
			return false;
		}
		break;
	case BPF_PROG_TYPE_SK_LOOKUP:
		*range = retval_range(SK_DROP, SK_PASS);
		break;

	case BPF_PROG_TYPE_LSM:
		if (env->prog->expected_attach_type != BPF_LSM_CGROUP) {
			/* no range found, any return value is allowed */
			if (!get_func_retval_range(env->prog, range))
				return false;
			/* no restricted range, any return value is allowed */
			if (range->minval == S32_MIN && range->maxval == S32_MAX)
				return false;
			range->return_32bit = true;
		} else if (!env->prog->aux->attach_func_proto->type) {
			/* Make sure programs that attach to void
			 * hooks don't try to modify return value.
			 */
			*range = retval_range(1, 1);
		}
		break;

	case BPF_PROG_TYPE_NETFILTER:
		*range = retval_range(NF_DROP, NF_ACCEPT);
		break;
	case BPF_PROG_TYPE_STRUCT_OPS:
		*range = retval_range(0, 0);
		break;
	case BPF_PROG_TYPE_EXT:
		/* freplace program can return anything as its return value
		 * depends on the to-be-replaced kernel func or bpf program.
		 */
	default:
		return false;
	}

	/* Continue calculating. */

	return true;
}

static bool program_returns_void(struct bpf_verifier_env *env)
{
	const struct bpf_prog *prog = env->prog;
	enum bpf_prog_type prog_type = prog->type;

	switch (prog_type) {
	case BPF_PROG_TYPE_LSM:
		/* See return_retval_range, for BPF_LSM_CGROUP can be 0 or 0-1 depending on hook. */
		if (prog->expected_attach_type != BPF_LSM_CGROUP &&
		    !prog->aux->attach_func_proto->type)
			return true;
		break;
	case BPF_PROG_TYPE_STRUCT_OPS:
		if (!prog->aux->attach_func_proto->type)
			return true;
		break;
	case BPF_PROG_TYPE_EXT:
		/*
		 * If the actual program is an extension, let it
		 * return void - attaching will succeed only if the
		 * program being replaced also returns void, and since
		 * it has passed verification its actual type doesn't matter.
		 */
		if (subprog_returns_void(env, 0))
			return true;
		break;
	default:
		break;
	}
	return false;
}

static bool fmodret_retval_allowed(const char *list, s64 value)
{
	char *end;

	if (!value)
		return true;
	for (; *list; list = *end ? end + 1 : end) {
		if (simple_strtoll(list, &end, 10) == value)
			return true;
	}
	return false;
}

/*
 * The build tags the functions which return errors: "bpf_fmodret_retval:-22,-12",
 * see tools/bpf/resolve_btfids/fmodret.c. An fmod_ret program can attach to such
 * a function. A caller can get each of these errors today: the function returns
 * them itself. So the program must return one of them, or 0 to call the function.
 */
static int check_fmodret_retval(struct bpf_verifier_env *env, int regno,
				const char *exit_ctx, const char *reg_name)
{
	const struct bpf_prog_aux *aux = env->prog->aux;
	struct bpf_reg_state *reg = reg_state(env, regno);
	s64 smin = reg_smin(reg), smax = reg_smax(reg), v;
	const struct btf_type *t;

	if (reg->type != SCALAR_VALUE) {
		verbose(env, "%s the register %s is not a known value (%s)\n",
			exit_ctx, reg_name, reg_type_str(env, reg->type));
		return -EINVAL;
	}

	/*
	 * "w0 = -22" zero-extends. The trampoline sign-extends the low 32 bits of
	 * the value for an int function, so its caller sees -22. The low 32 bits
	 * decide if the high ones are 0. Else the 64 bits have to be in the list.
	 *
	 * The trampolines of x86-64, arm64 and s390x do that: look here before
	 * another architecture is added to CONFIG_BPF_FMODRET_SCAN.
	 *
	 * A pointer is compared in 64 bits. Its t->size is the id of the type it points to.
	 */
	t = btf_type_skip_modifiers(aux->attach_btf, aux->attach_func_proto->type, NULL);
	if (!btf_type_is_ptr(t) && t->size == 4 && reg_umax(reg) <= U32_MAX) {
		smin = reg_s32_min(reg);
		smax = reg_s32_max(reg);
	}

	/* Stops at the first value which is not in the list, however wide the range is */
	for (v = smin; v <= smax; v++) {
		if (!fmodret_retval_allowed(env->fmodret_retvals, v)) {
			verbose(env, "%s the register %s should be 0 or one of %s\n",
				exit_ctx, reg_name, env->fmodret_retvals);
			return -EINVAL;
		}
	}
	return 0;
}

static int check_return_code(struct bpf_verifier_env *env, int regno, const char *reg_name)
{
	const char *exit_ctx = "At program exit";
	struct tnum enforce_attach_type_range = tnum_unknown;
	const struct bpf_prog *prog = env->prog;
	struct bpf_reg_state *reg = reg_state(env, regno);
	struct bpf_retval_range range = retval_range(0, 1);
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);
	struct bpf_func_state *frame = env->cur_state->frame[0];
	const struct btf_type *reg_type, *ret_type = NULL;
	int err;

	/* LSM and struct_ops func-ptr's return type could be "void" */
	if (!frame->in_async_callback_fn && program_returns_void(env))
		return 0;

	if (prog_type == BPF_PROG_TYPE_STRUCT_OPS) {
		/* Allow a struct_ops program to return a referenced kptr if it
		 * matches the operator's return type and is in its unmodified
		 * form. A scalar zero (i.e., a null pointer) is also allowed.
		 */
		reg_type = base_type(reg->type) == PTR_TO_BTF_ID ?
			   btf_type_by_id(reg->btf, reg->btf_id) : NULL;
		ret_type = btf_type_resolve_ptr(prog->aux->attach_btf,
						prog->aux->attach_func_proto->type,
						NULL);
		if (ret_type && ret_type == reg_type && reg_is_referenced(env, reg))
			return __check_ptr_off_reg(env, reg, argno_from_reg(regno), false);
	}

	/* eBPF calling convention is such that R0 is used
	 * to return the value from eBPF program.
	 * Make sure that it's readable at this time
	 * of bpf_exit, which means that program wrote
	 * something into it earlier
	 */
	err = check_reg_arg(env, regno, SRC_OP);
	if (err)
		return err;

	if (is_pointer_value(env, regno)) {
		verbose(env, "R%d leaks addr as return value\n", regno);
		return -EACCES;
	}

	if (frame->in_async_callback_fn) {
		exit_ctx = "At async callback return";
		range = frame->callback_ret_range;
		goto enforce_retval;
	}

	if (prog_type == BPF_PROG_TYPE_STRUCT_OPS && !ret_type)
		return 0;

	if (prog_type == BPF_PROG_TYPE_CGROUP_SKB && (env->prog->expected_attach_type == BPF_CGROUP_INET_EGRESS))
		enforce_attach_type_range = tnum_range(2, 3);

	if (env->fmodret_retvals)
		return check_fmodret_retval(env, regno, exit_ctx, reg_name);

	if (!return_retval_range(env, &range))
		return 0;

enforce_retval:
	if (reg->type != SCALAR_VALUE) {
		verbose(env, "%s the register R%d is not a known value (%s)\n",
			exit_ctx, regno, reg_type_str(env, reg->type));
		return -EINVAL;
	}

	if (!retval_range_within(range, reg)) {
		verbose_invalid_scalar(env, reg, range, exit_ctx, reg_name);
		if (prog->expected_attach_type == BPF_LSM_CGROUP &&
		    prog_type == BPF_PROG_TYPE_LSM &&
		    !prog->aux->attach_func_proto->type)
			verbose(env, "Note, BPF_LSM_CGROUP that attach to void LSM hooks can't modify return value!\n");
		return -EINVAL;
	}

	if (!tnum_is_unknown(enforce_attach_type_range) &&
	    reg_smax(reg) > 1)
		env->prog->enforce_expected_attach_type = 1;
	return 0;
}

static int check_global_ret_scalar_reg(struct bpf_verifier_env *env, u32 regno)
{
	struct bpf_reg_state *reg;
	int err;

	err = check_reg_arg(env, regno, SRC_OP);
	if (err)
		return err;

	/* Pointers to arena are safe to pass between subprograms. */
	if (is_arena_reg(env, regno))
		return 0;

	if (is_pointer_value(env, regno)) {
		verbose(env, "R%d leaks addr as return value\n", regno);
		return -EACCES;
	}

	reg = reg_state(env, regno);
	if (reg->type != SCALAR_VALUE) {
		verbose(env, "At subprogram exit the register R%d is not a scalar value (%s)\n",
			regno, reg_type_str(env, reg->type));
		return -EINVAL;
	}

	return 0;
}

static int check_global_subprog_return_code(struct bpf_verifier_env *env)
{
	struct bpf_func_state *cur_frame = cur_func(env);
	u32 subprog = cur_frame->subprogno;
	u32 i, nregs;
	int err;

	/*
	 * R0 is checked at unwind_exit in a void function too: the landing pads of the callers
	 * read it as a scalar, see check_func_call().
	 */
	if (subprog_returns_void(env, subprog) &&
	    !bpf_is_unwind_exit(&env->prog->insnsi[env->insn_idx]))
		return 0;

	nregs = bpf_ret_reg_pair(env, subprog) ? 2 : 1;
	for (i = 0; i < nregs; i++) {
		err = check_global_ret_scalar_reg(env, ret_regs[i]);
		if (err)
			return err;
	}

	return 0;
}

/* Bitmask with 1s for all caller saved registers */
#define ALL_CALLER_SAVED_REGS ((1u << CALLER_SAVED_REGS) - 1)

/* True if do_misc_fixups() replaces calls to helper number 'imm',
 * replacement patch is presumed to follow bpf_fastcall contract
 * (see mark_fastcall_pattern_for_call() below).
 */
bool bpf_verifier_inlines_helper_call(struct bpf_verifier_env *env, s32 imm)
{
	switch (imm) {
#ifdef CONFIG_X86_64
	case BPF_FUNC_get_smp_processor_id:
#ifdef CONFIG_SMP
	case BPF_FUNC_get_current_task_btf:
	case BPF_FUNC_get_current_task:
#endif
		return env->prog->jit_requested && bpf_jit_supports_percpu_insn();
#endif
	default:
		return false;
	}
}

/* If @call is a kfunc or helper call, fills @cs and returns true,
 * otherwise returns false.
 */
bool bpf_get_call_summary(struct bpf_verifier_env *env, struct bpf_insn *call,
			  struct bpf_call_summary *cs)
{
	struct bpf_call_arg_meta meta;
	const struct bpf_func_proto *fn;
	int i;

	if (bpf_helper_call(call)) {
		if (bpf_get_helper_proto(env, call->imm, &fn) < 0)
			/* error would be reported later */
			return false;
		cs->fastcall = fn->allow_fastcall &&
			       (bpf_verifier_inlines_helper_call(env, call->imm) ||
				bpf_jit_inlines_helper_call(call->imm));
		cs->is_void = fn->ret_type == RET_VOID;
		cs->arg_slot_cnt = 0;
		cs->implicit_slot_cnt = 0;
		for (i = 0; i < ARRAY_SIZE(fn->arg_type); ++i) {
			if (fn->arg_type[i] == ARG_UNUSED)
				break;
			cs->arg_slot_cnt++;
			cs->implicit_slot_cnt += fn->arg_type[i] == ARG_PTR_TO_PROG_AUX;
		}
		return true;
	}

	if (bpf_pseudo_kfunc_call(call)) {
		int err;

		err = bpf_fetch_kfunc_arg_meta(env, call->imm, call->off, &meta);
		if (err < 0)
			/* error would be reported later */
			return false;
		cs->arg_slot_cnt = btf_proto_slots(meta.btf, meta.func_proto);
		cs->implicit_slot_cnt = 0;
		if (meta.kfunc_flags & KF_IMPLICIT_ARGS) {
			const struct btf_type *func = btf_type_by_id(meta.btf, meta.func_id);

			/* the prototype without implicit args, see is_kfunc_arg_implicit() */
			cs->implicit_slot_cnt = cs->arg_slot_cnt -
				btf_proto_slots(meta.btf, btf_type_by_id(meta.btf, func->type));
		}
		cs->fastcall = meta.kfunc_flags & KF_FASTCALL;
		cs->is_void = btf_type_is_void(btf_type_by_id(meta.btf, meta.func_proto->type));
		return true;
	}

	return false;
}

/* LLVM define a bpf_fastcall function attribute.
 * This attribute means that function scratches only some of
 * the caller saved registers defined by ABI.
 * For BPF the set of such registers could be defined as follows:
 * - R0 is scratched only if function is non-void;
 * - R1-R5 are scratched only if corresponding parameter type is defined
 *   in the function prototype.
 *
 * The contract between kernel and clang allows to simultaneously use
 * such functions and maintain backwards compatibility with old
 * kernels that don't understand bpf_fastcall calls:
 *
 * - for bpf_fastcall calls clang allocates registers as-if relevant r0-r5
 *   registers are not scratched by the call;
 *
 * - as a post-processing step, clang visits each bpf_fastcall call and adds
 *   spill/fill for every live r0-r5;
 *
 * - stack offsets used for the spill/fill are allocated as lowest
 *   stack offsets in whole function and are not used for any other
 *   purposes;
 *
 * - when kernel loads a program, it looks for such patterns
 *   (bpf_fastcall function surrounded by spills/fills) and checks if
 *   spill/fill stack offsets are used exclusively in fastcall patterns;
 *
 * - if so, and if verifier or current JIT inlines the call to the
 *   bpf_fastcall function (e.g. a helper call), kernel removes unnecessary
 *   spill/fill pairs;
 *
 * - when old kernel loads a program, presence of spill/fill pairs
 *   keeps BPF program valid, albeit slightly less efficient.
 *
 * For example:
 *
 *   r1 = 1;
 *   r2 = 2;
 *   *(u64 *)(r10 - 8)  = r1;            r1 = 1;
 *   *(u64 *)(r10 - 16) = r2;            r2 = 2;
 *   call %[to_be_inlined]         -->   call %[to_be_inlined]
 *   r2 = *(u64 *)(r10 - 16);            r0 = r1;
 *   r1 = *(u64 *)(r10 - 8);             r0 += r2;
 *   r0 = r1;                            exit;
 *   r0 += r2;
 *   exit;
 *
 * The purpose of mark_fastcall_pattern_for_call is to:
 * - look for such patterns;
 * - mark spill and fill instructions in env->insn_aux_data[*].fastcall_pattern;
 * - mark set env->insn_aux_data[*].fastcall_spills_num for call instruction;
 * - update env->subprog_info[*]->fastcall_stack_off to find an offset
 *   at which bpf_fastcall spill/fill stack slots start;
 * - update env->subprog_info[*]->keep_fastcall_stack.
 *
 * The .fastcall_pattern and .fastcall_stack_off are used by
 * check_fastcall_stack_contract() to check if every stack access to
 * fastcall spill/fill stack slot originates from spill/fill
 * instructions, members of fastcall patterns.
 *
 * If such condition holds true for a subprogram, fastcall patterns could
 * be rewritten by remove_fastcall_spills_fills().
 * Otherwise bpf_fastcall patterns are not changed in the subprogram
 * (code, presumably, generated by an older clang version).
 *
 * For example, it is *not* safe to remove spill/fill below:
 *
 *   r1 = 1;
 *   *(u64 *)(r10 - 8)  = r1;            r1 = 1;
 *   call %[to_be_inlined]         -->   call %[to_be_inlined]
 *   r1 = *(u64 *)(r10 - 8);             r0 = *(u64 *)(r10 - 8);  <---- wrong !!!
 *   r0 = *(u64 *)(r10 - 8);             r0 += r1;
 *   r0 += r1;                           exit;
 *   exit;
 *
 * Both uses of the marks assume that a pattern is entered at its first
 * spill and thus executes as a unit, hence a pattern is not grown past
 * an instruction targeted by a jump.
 */
static void mark_fastcall_pattern_for_call(struct bpf_verifier_env *env,
					   struct bpf_subprog_info *subprog,
					   int insn_idx, s16 lowest_off)
{
	struct bpf_insn *insns = env->prog->insnsi, *stx, *ldx;
	struct bpf_insn *call = &env->prog->insnsi[insn_idx];
	u32 clobbered_regs_mask;
	struct bpf_call_summary cs;
	u32 expected_regs_mask;
	s16 off;
	int i;

	if (!bpf_get_call_summary(env, call, &cs))
		return;

	/* A bitmask specifying which caller saved registers are clobbered
	 * by a call to a helper/kfunc *as if* this helper/kfunc follows
	 * bpf_fastcall contract:
	 * - includes R0 if function is non-void;
	 * - includes R1-R5 if corresponding parameter has is described
	 *   in the function prototype.
	 */
	clobbered_regs_mask = GENMASK(cs.arg_slot_cnt, cs.is_void ? 1 : 0);
	/* e.g. if helper call clobbers r{0,1}, expect r{2,3,4,5} in the pattern */
	expected_regs_mask = ~clobbered_regs_mask & ALL_CALLER_SAVED_REGS;

	/* match pairs of form:
	 *
	 * *(u64 *)(r10 - Y) = rX   (where Y % 8 == 0)
	 * ...
	 * call %[to_be_inlined]
	 * ...
	 * rX = *(u64 *)(r10 - Y)
	 */
	for (i = 1, off = lowest_off; i <= ARRAY_SIZE(caller_saved); ++i, off += BPF_REG_SIZE) {
		if (insn_idx - i < 0 || insn_idx + i >= env->prog->len)
			break;
		/* stx/ldx/call must not be a jump targets, a jump to the first stx is fine */
		if (bpf_is_jump_target(env, insn_idx - i + 1) ||
		    bpf_is_jump_target(env, insn_idx + i))
			break;
		stx = &insns[insn_idx - i];
		ldx = &insns[insn_idx + i];
		/* must be a stack spill/fill pair */
		if (stx->code != (BPF_STX | BPF_MEM | BPF_DW) ||
		    ldx->code != (BPF_LDX | BPF_MEM | BPF_DW) ||
		    stx->dst_reg != BPF_REG_10 ||
		    ldx->src_reg != BPF_REG_10)
			break;
		/* must be a spill/fill for the same reg */
		if (stx->src_reg != ldx->dst_reg)
			break;
		/* must be one of the previously unseen registers */
		if ((BIT(stx->src_reg) & expected_regs_mask) == 0)
			break;
		/* must be a spill/fill for the same expected offset,
		 * no need to check offset alignment, BPF_DW stack access
		 * is always 8-byte aligned.
		 */
		if (stx->off != off || ldx->off != off)
			break;
		expected_regs_mask &= ~BIT(stx->src_reg);
		env->insn_aux_data[insn_idx - i].fastcall_pattern = 1;
		env->insn_aux_data[insn_idx + i].fastcall_pattern = 1;
	}
	if (i == 1)
		return;

	/* Conditionally set 'fastcall_spills_num' to allow forward
	 * compatibility when more helper functions are marked as
	 * bpf_fastcall at compile time than current kernel supports, e.g:
	 *
	 *   1: *(u64 *)(r10 - 8) = r1
	 *   2: call A                  ;; assume A is bpf_fastcall for current kernel
	 *   3: r1 = *(u64 *)(r10 - 8)
	 *   4: *(u64 *)(r10 - 8) = r1
	 *   5: call B                  ;; assume B is not bpf_fastcall for current kernel
	 *   6: r1 = *(u64 *)(r10 - 8)
	 *
	 * There is no need to block bpf_fastcall rewrite for such program.
	 * Set 'fastcall_pattern' for both calls to keep check_fastcall_stack_contract() happy,
	 * don't set 'fastcall_spills_num' for call B so that remove_fastcall_spills_fills()
	 * does not remove spill/fill pair {4,6}.
	 */
	if (cs.fastcall)
		env->insn_aux_data[insn_idx].fastcall_spills_num = i - 1;
	else
		subprog->keep_fastcall_stack = 1;
	/*
	 * The upper end of the longest pattern: no slot of a pattern is above it. Code that never
	 * runs may have a pattern that ends above the frame pointer.
	 */
	subprog->fastcall_stack_off = max(subprog->fastcall_stack_off, min_t(s16, off, 0));
}

static int mark_fastcall_patterns(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *subprog = env->subprog_info;
	struct bpf_insn *insn;
	s16 lowest_off;
	int s, i;

	for (s = 0; s < env->subprog_cnt; ++s, ++subprog) {
		subprog->fastcall_stack_off = S16_MIN;
		/* find lowest stack spill offset used in this subprog */
		lowest_off = 0;
		for (i = subprog->start; i < (subprog + 1)->start; ++i) {
			insn = env->prog->insnsi + i;
			if (insn->code != (BPF_STX | BPF_MEM | BPF_DW) ||
			    insn->dst_reg != BPF_REG_10)
				continue;
			lowest_off = min(lowest_off, insn->off);
		}
		/* use this offset to find fastcall patterns */
		for (i = subprog->start; i < (subprog + 1)->start; ++i) {
			insn = env->prog->insnsi + i;
			if (insn->code != (BPF_JMP | BPF_CALL))
				continue;
			mark_fastcall_pattern_for_call(env, subprog, i, lowest_off);
		}
	}
	return 0;
}

static void adjust_btf_func(struct bpf_verifier_env *env)
{
	struct bpf_prog_aux *aux = env->prog->aux;
	int i;

	if (!aux->func_info)
		return;

	for (i = 0; i < env->subprog_cnt; i++)
		aux->func_info[i].insn_off = env->subprog_info[i].start;
}

/* Return true if it's OK to have the same insn return a different type. */
static bool reg_type_mismatch_ok(enum bpf_reg_type type)
{
	switch (base_type(type)) {
	case PTR_TO_CTX:
	case PTR_TO_SOCKET:
	case PTR_TO_SOCK_COMMON:
	case PTR_TO_TCP_SOCK:
	case PTR_TO_XDP_SOCK:
	case PTR_TO_BTF_ID:
	case PTR_TO_ARENA:
		return false;
	case PTR_TO_MEM:
		return !bpf_may_fault_on_deref(type);
	default:
		return true;
	}
}

/* If an instruction was previously used with particular pointer types, then we
 * need to be careful to avoid cases such as the below, where it may be ok
 * for one branch accessing the pointer, but not ok for the other branch:
 *
 * R1 = sock_ptr
 * goto X;
 * ...
 * R1 = some_other_valid_ptr;
 * goto X;
 * ...
 * R2 = *(u32 *)(R1 + 0);
 */
static bool reg_type_mismatch(enum bpf_reg_type src, enum bpf_reg_type prev)
{
	return src != prev && (!reg_type_mismatch_ok(src) ||
			       !reg_type_mismatch_ok(prev));
}

static bool is_ptr_to_mem(enum bpf_reg_type type)
{
	return base_type(type) == PTR_TO_MEM;
}

static enum bpf_reg_type merge_ptr_types(enum bpf_reg_type type_a,
					 enum bpf_reg_type type_b)
{
	bool to_mem = is_ptr_to_mem(type_a) || is_ptr_to_mem(type_b);
	enum bpf_reg_type type_merged = to_mem ? PTR_TO_MEM : PTR_TO_BTF_ID;

	if (bpf_may_fault_on_deref(type_a) || bpf_may_fault_on_deref(type_b))
		type_merged |= to_mem ? MEM_RDONLY | PTR_UNTRUSTED :
					PTR_UNTRUSTED;
	else
		type_merged |= ((type_a | type_b) & MEM_RDONLY);
	return type_merged;
}

static int save_aux_ptr_type(struct bpf_verifier_env *env, enum bpf_reg_type type,
			     bool allow_trust_mismatch)
{
	enum bpf_reg_type *prev_type = &env->insn_aux_data[env->insn_idx].ptr_type;

	if (*prev_type == NOT_INIT) {
		/* Saw a valid insn
		 * dst_reg = *(u32 *)(src_reg + off)
		 * save type to validate intersecting paths
		 */
		*prev_type = type;
	} else if (reg_type_mismatch(type, *prev_type)) {
		/* Abuser program is trying to use the same insn
		 * dst_reg = *(u32*) (src_reg + off)
		 * with different pointer types:
		 * src_reg == ctx in one branch and
		 * src_reg == stack|map in some other branch.
		 * Reject it.
		 */
		if (allow_trust_mismatch &&
		    bpf_is_ptr_to_mem_or_btf_id(type) &&
		    bpf_is_ptr_to_mem_or_btf_id(*prev_type)) {
			/*
			 * Have to support a use case when one path through
			 * the program yields a TRUSTED pointer while another
			 * is UNTRUSTED. Merge them into a type which keeps
			 * the BPF_PROBE_MEM/BPF_PROBE_MEMSX rewrite when
			 * either side needs it.
			 */
			*prev_type = merge_ptr_types(type, *prev_type);
		} else {
			return fixups_differ(env, "same insn cannot be used with different pointers");
		}
	}

	return 0;
}


/*
 * The program starts to unwind with the value in R@regno. In a program with bpf_throw() the landing
 * pads pass it on and the main program returns it, so check it like R0 at the exit of the main
 * program. Two cases are skipped: an async callback, whose return value nobody reads, and a
 * program with an exception callback, which gets the value. The callback is not called a second
 * time, so a value that is thrown in the callback or in a function that it reaches is checked.
 */
static int check_unwound_value(struct bpf_verifier_env *env, int regno, const char *reg_name)
{
	if (env->cur_state->frame[0]->in_async_callback_fn)
		return 0;
	if (env->exception_callback_subprog &&
	    !env->subprog_info[cur_func(env)->subprogno].in_exception_cb)
		return 0;
	return check_return_code(env, regno, reg_name);
}

/*
 * What comes out of a recursion goes around too. A frame that leaves in unwind_frame() is not
 * checked: it holds no more than at its call, so what a recursion holds does not grow there.
 */
static int check_held_at_exit(struct bpf_verifier_env *env)
{
	struct bpf_func_state *frame = cur_func(env);

	if (!env->subprog_info[frame->subprogno].recursive)
		return 0;
	return check_held_in_leftover(env, frame->loop_stack);
}

static int process_bpf_exit_full(struct bpf_verifier_env *env, bool *do_print_state)
{
	struct bpf_func_state *cur_frame = cur_func(env);

	if (!env->cur_state->curframe && env->cur_state->instance_id)
		return check_held_at_exit(env) ?: exit_func_on_its_own(env, env->insn_idx);

	/* We must do check_reference_leak here before
	 * prepare_func_exit to handle the case when
	 * state->curframe > 0, it may be a callback function,
	 * for which reference_state must match caller reference
	 * state when it exits.
	 */
	int err = check_resource_leak(env, !env->cur_state->curframe,
				      "BPF_EXIT instruction in main prog");
	if (err)
		return err;

	if (env->cur_state->curframe) {
		/* exit from nested function */
		err = prepare_func_exit(env, &env->insn_idx);
		if (err)
			return err;
		*do_print_state = true;
		return INSN_IDX_UPDATED;
	}

	/*
	 * Return from a regular global subprogram differs from return
	 * from the main program or async/exception callback.
	 * Main program exit implies return code restrictions
	 * that depend on program type.
	 * Exit from exception callback is equivalent to main program exit.
	 * Exit from async callback implies return code restrictions
	 * that depend on async scheduling mechanism.
	 */
	if (!bpf_subprog_is_main(env, cur_frame->subprogno) &&
	    !cur_frame->in_async_callback_fn &&
	    !cur_frame->in_exception_callback_fn)
		err = check_global_subprog_return_code(env);
	else
		err = check_return_code(env, BPF_REG_0, "R0");
	if (err)
		return err;
	return PROCESS_BPF_EXIT;
}

static int indirect_jump_min_max_index(struct bpf_verifier_env *env,
				       int regno,
				       struct bpf_map *map,
				       u32 *pmin_index, u32 *pmax_index)
{
	struct bpf_reg_state *reg = reg_state(env, regno);
	u64 min_index = reg_umin(reg);
	u64 max_index = reg_umax(reg);
	const u32 size = 8;

	if (min_index > (u64) U32_MAX * size) {
		verbose(env, "the sum of R%u umin_value %llu is too big\n", regno, reg_umin(reg));
		return -ERANGE;
	}
	if (max_index > (u64) U32_MAX * size) {
		verbose(env, "the sum of R%u umax_value %llu is too big\n", regno, reg_umax(reg));
		return -ERANGE;
	}

	min_index /= size;
	max_index /= size;

	if (max_index >= map->max_entries) {
		verbose(env, "R%u points to outside of jump table: [%llu,%llu] max_entries %u\n",
			     regno, min_index, max_index, map->max_entries);
		return -EINVAL;
	}

	*pmin_index = min_index;
	*pmax_index = max_index;
	return 0;
}

static int reject_gotox_out_of_subprog(struct bpf_verifier_env *env, u32 target,
				       u32 subprog_start, u32 subprog_end)
{
	verbose(env, "indirect jump from insn %d to %u leaves the subprog [%u,%u)\n",
		env->insn_idx, target, subprog_start, subprog_end);
	bpf_diag_program_structure(
		env, env->insn_idx, "indirect jump leaves subprogram",
		"Keep every reachable jump-table target inside the subprogram of the indirect jump.",
		"Instruction %d can jump indirectly to instruction %u, which is outside its own subprogram [%u,%u).",
		env->insn_idx, target, subprog_start, subprog_end);
	return -EINVAL;
}

/* gotox *dst_reg */
static int check_indirect_jump(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_verifier_state *other_branch;
	struct bpf_subprog_info *subprog;
	u32 subprog_start, subprog_end;
	struct bpf_reg_state *dst_reg;
	struct bpf_map *map;
	u32 min_index, max_index;
	int err = 0;
	int n;
	int i;

	dst_reg = reg_state(env, insn->dst_reg);
	if (dst_reg->type != PTR_TO_INSN) {
		verbose(env, "R%d has type %s, expected PTR_TO_INSN\n",
			     insn->dst_reg, reg_type_str(env, dst_reg->type));
		return -EINVAL;
	}

	map = dst_reg->map_ptr;
	if (verifier_bug_if(!map, env, "R%d has an empty map pointer", insn->dst_reg))
		return -EFAULT;

	if (verifier_bug_if(map->map_type != BPF_MAP_TYPE_INSN_ARRAY, env,
			    "R%d has incorrect map type %d", insn->dst_reg, map->map_type))
		return -EFAULT;

	err = indirect_jump_min_max_index(env, insn->dst_reg, map, &min_index, &max_index);
	if (err)
		return err;
	/* the targets are sorted */
	n = max_index - min_index + 1;
	err = bpf_add_cost_and_check(env, (u64)n * ilog2(n), BPF_COST_COPY);
	if (err)
		return err;

	/* Ensure that the buffer is large enough */
	if (!env->gotox_tmp_buf || env->gotox_tmp_buf->cnt < max_index - min_index + 1) {
		env->gotox_tmp_buf = bpf_iarray_realloc(env->gotox_tmp_buf,
						        max_index - min_index + 1);
		if (!env->gotox_tmp_buf)
			return -ENOMEM;
	}

	n = bpf_copy_insn_array_uniq(map, min_index, max_index, env->gotox_tmp_buf->items);
	if (n < 0)
		return n;
	if (n == 0) {
		verbose(env, "register R%d doesn't point to any offset in map id=%d\n",
			     insn->dst_reg, map->id);
		return -EINVAL;
	}

	subprog = bpf_find_containing_subprog(env, env->insn_idx);
	if (verifier_bug_if(!subprog, env, "no subprog contains insn %d", env->insn_idx))
		return -EFAULT;
	subprog_start = subprog->start;
	subprog_end = (subprog + 1)->start;

	/*
	 * Maps are confined to a subprog, see compute_subprog_jts(), and the
	 * targets are sorted and free of duplicates, see sort_insn_array_uniq(),
	 * so either all of them belong to this subprog or none of them does.
	 */
	if (env->gotox_tmp_buf->items[0] < subprog_start)
		return reject_gotox_out_of_subprog(env, env->gotox_tmp_buf->items[0],
						   subprog_start, subprog_end);
	/* it's the first insn of a function, it would be executed again */
	if (is_arena_sp_adj(&env->prog->insnsi[env->gotox_tmp_buf->items[0]])) {
		verbose(env, "jump to the insn that changes R%d\n", BPF_REG_ARENA_SP);
		return -EINVAL;
	}
	if (env->gotox_tmp_buf->items[n - 1] >= subprog_end)
		return reject_gotox_out_of_subprog(env, env->gotox_tmp_buf->items[n - 1],
						   subprog_start, subprog_end);

	for (i = 0; i < n - 1; i++) {
		mark_indirect_target(env, env->gotox_tmp_buf->items[i]);
		other_branch = push_stack(env, env->gotox_tmp_buf->items[i],
					  env->insn_idx, env->cur_state->speculative);
		if (IS_ERR(other_branch))
			return PTR_ERR(other_branch);
	}
	env->insn_idx = env->gotox_tmp_buf->items[n-1];
	mark_indirect_target(env, env->insn_idx);
	return INSN_IDX_UPDATED;
}

/*
 * r12 is not in regs[]. Only the kernel and 'r12 += N' change it, so it points
 * to the stack in arena. What is there is not tracked, like the rest of arena.
 */
static int check_arena_sp_insn(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	struct bpf_reg_state arena = { .type = PTR_TO_ARENA };
	argno_t argno = argno_from_reg(BPF_REG_ARENA_SP);
	struct bpf_reg_state *regs = cur_regs(env);
	int size = BPF_SIZE(insn->code);
	int err, value_regno = -1;

	if (is_arena_sp_adj(insn))
		return 0;

	/* the address of the frame is a number */
	if (is_arena_sp_mov(insn)) {
		bpf_diag_mod_begin(env, &regs[insn->dst_reg], NULL, BPF_DIAG_MOD_WRITE);
		err = check_reg_arg(env, insn->dst_reg, DST_OP);
		if (!err)
			bpf_diag_mod_end(env);
		return err;
	}

	/* An access to the stack in arena can fault like any access to arena: it is a site. */
	err = check_arena_site(env, &arena);
	if (err)
		return err;

	if (is_arena_sp_ldx(insn)) {
		err = check_reg_arg(env, insn->dst_reg, DST_OP_NO_MARK);
		if (err)
			return err;
		bpf_diag_mod_begin(env, &regs[insn->dst_reg], NULL, BPF_DIAG_MOD_WRITE);
		err = check_mem_access(env, env->insn_idx, &arena, argno, insn->off, size,
				       BPF_READ, insn->dst_reg, false,
				       BPF_MODE(insn->code) == BPF_MEMSX);
		err = err ?: save_aux_ptr_type(env, PTR_TO_ARENA, false);
		if (!err)
			bpf_diag_mod_end(env);
		return err;
	}

	if (BPF_CLASS(insn->code) == BPF_STX) {
		err = check_reg_arg(env, insn->src_reg, SRC_OP);
		if (err)
			return err;
		value_regno = insn->src_reg;
	}
	err = check_mem_access(env, env->insn_idx, &arena, argno, insn->off, size,
			       BPF_WRITE, value_regno, false, false);
	return err ?: save_aux_ptr_type(env, PTR_TO_ARENA, false);
}

static int do_check_insn(struct bpf_verifier_env *env, bool *do_print_state)
{
	int err, i;
	struct bpf_insn *insn = &env->prog->insnsi[env->insn_idx];
	u8 class = BPF_CLASS(insn->code);

	if (is_arena_sp_insn(insn))
		return check_arena_sp_insn(env, insn);

	switch (class) {
	case BPF_ALU:
	case BPF_ALU64:
		return check_alu_op(env, insn);

	case BPF_LDX:
		return check_load_mem(env, insn, false,
				      BPF_MODE(insn->code) == BPF_MEMSX,
				      true, "ldx");

	case BPF_STX:
		if (BPF_MODE(insn->code) == BPF_ATOMIC)
			return check_atomic(env, insn);
		return check_store_reg(env, insn, false);

	case BPF_ST: {
		/* Handle stack arg write (store immediate) */
		if (is_stack_arg_st(insn)) {
			struct bpf_verifier_state *vstate = env->cur_state;
			struct bpf_func_state *state = vstate->frame[vstate->curframe];

			return check_stack_arg_write(env, state, insn->off, NULL);
		}

		enum bpf_reg_type dst_reg_type;

		err = check_reg_arg(env, insn->dst_reg, SRC_OP);
		if (err)
			return err;

		dst_reg_type = cur_regs(env)[insn->dst_reg].type;
		err = check_arena_site(env, cur_regs(env) + insn->dst_reg);
		if (err)
			return err;

		err = check_mem_access(env, env->insn_idx, cur_regs(env) + insn->dst_reg,
				       argno_from_reg(insn->dst_reg),
				       insn->off, BPF_SIZE(insn->code),
				       BPF_WRITE, -1, false, false);
		if (err)
			return err;

		return save_aux_ptr_type(env, dst_reg_type, false);
	}
	case BPF_JMP:
	case BPF_JMP32: {
		u8 opcode = BPF_OP(insn->code);

		if (opcode == BPF_CALL) {
			cur_func(env)->fault_edge = false;
			if (env->cur_state->active_locks) {
				/* similar to static subprog calls callx is allowed under a lock */
				if (!bpf_is_callx(insn) &&
				    ((insn->src_reg == BPF_REG_0 &&
				      insn->imm != BPF_FUNC_spin_unlock &&
				      insn->imm != BPF_FUNC_kptr_xchg) ||
				     (insn->src_reg == BPF_PSEUDO_KFUNC_CALL &&
				      !kfunc_spin_allowed(env, insn->imm, insn->off)))) {
					verbose(env,
						"function calls are not allowed while holding a lock\n");
					bpf_diag_ctx_active(
						env, env->insn_idx,
						"function call", BPF_DIAG_CONTEXT_LOCK,
						"Release the BPF spin lock before making this call, or move the call outside the locked region.");
					return -EINVAL;
				}
			}
			mark_reg_scratched(env, BPF_REG_0);
			if (bpf_in_stack_arg_cnt(&env->subprog_info[cur_func(env)->subprogno]))
				end_stack_arg_loads(env, cur_func(env));
			/* func_is_on_its_own() uses the names of the ids */
			if (bpf_is_callx(insn))
				return bpf_renumber_ids(env, env->cur_state) ?:
				       check_func_callx(env, insn, &env->insn_idx);
			if (insn->src_reg == BPF_PSEUDO_CALL)
				return bpf_renumber_ids(env, env->cur_state) ?:
				       check_func_call(env, insn, &env->insn_idx);
			/* a callback is one function */
			for (i = BPF_REG_1; i <= BPF_REG_5; i++) {
				err = split_func_set(env, i);
				if (err)
					return err;
			}
			if (insn->src_reg == BPF_PSEUDO_KFUNC_CALL)
				return check_kfunc_call(env, insn, &env->insn_idx);
			return check_helper_call(env, insn, &env->insn_idx);
		} else if (opcode == BPF_JA) {
			if (BPF_SRC(insn->code) == BPF_X)
				return check_indirect_jump(env, insn);

			if (class == BPF_JMP)
				env->insn_idx += insn->off + 1;
			else
				env->insn_idx += insn->imm + 1;
			return INSN_IDX_UPDATED;
		} else if (opcode == BPF_EXIT) {
			if (bpf_is_unwind_exit(insn) && env->has_throw) {
				err = check_unwound_value(env, BPF_REG_0, "R0");
				if (err)
					return err;
			}
			return process_bpf_exit_full(env, do_print_state);
		}
		return check_cond_jmp_op(env, insn, &env->insn_idx);
	}
	case BPF_LD: {
		u8 mode = BPF_MODE(insn->code);

		if (mode == BPF_ABS || mode == BPF_IND)
			return check_ld_abs(env, insn);

		if (mode == BPF_IMM) {
			err = check_ld_imm(env, insn);
			if (err)
				return err;

			env->insn_idx++;
			sanitize_mark_insn_seen(env);
		}
		return 0;
	}
	}
	/* all class values are handled above. silence compiler warning */
	return -EFAULT;
}

/* Does the insn read what an unproven insn made up? Then what it writes is made up too. */
static bool reads_from_unproven(struct bpf_verifier_env *env)
{
	struct bpf_reg_state *regs = cur_regs(env);
	int i;

	for (i = BPF_REG_0; env->err && i < BPF_REG_FP; i++)
		if ((cur_aux(env)->use_regs & BIT(i)) && regs[i].from_unproven)
			return true;
	return false;
}

/* The operands of @insn that have more than one value, without the number that is stored */
static unsigned long operands_with_range(struct bpf_verifier_env *env, const struct bpf_insn *insn)
{
	unsigned long use = cur_aux(env)->use_regs & GENMASK(BPF_REG_9, BPF_REG_0), ranges = 0;
	struct bpf_reg_state *regs = cur_regs(env);
	int i;

	if (BPF_CLASS(insn->code) == BPF_STX && !bpf_atomic_is_load_acq(insn))
		use &= BIT(insn->dst_reg);
	for_each_set_bit(i, &use, BPF_REG_FP)
		if (regs[i].r64.size)
			ranges |= BIT(i);
	return ranges;
}

static void mark_from_unproven(struct bpf_verifier_env *env, int idx, bool from_unproven)
{
	struct bpf_reg_state *regs = cur_regs(env);
	int i;

	/* a fill has what was spilled */
	if (!from_unproven && BPF_CLASS(env->prog->insnsi[idx].code) == BPF_LDX)
		return;
	for (i = BPF_REG_0; env->err && i < BPF_REG_FP; i++)
		if (env->insn_aux_data[idx].def_regs & BIT(i))
			regs[i].from_unproven = from_unproven;
}

static void note_error(struct bpf_verifier_env *env, int err);

static u32 held_cnt(const struct bpf_verifier_state *st)
{
	return st->acquired_refs + st->active_rcu_locks + st->active_preempt_locks;
}

/* The current state enters @loop in @frame. It is in trip 0. */
static struct loop_stack_entry *push_loop(struct bpf_verifier_env *env,
					  struct bpf_func_state *frame, struct bpf_loop *loop)
{
	u32 cnt = frame->loop_stack_cnt;
	struct loop_stack_entry *stack;

	stack = krealloc(frame->loop_stack, kmalloc_size_roundup((cnt + 1) * sizeof(*stack)),
			 BPF_VERIFIER_GFP);
	if (!stack)
		return NULL;
	frame->loop_stack = stack;
	stack[cnt] = (struct loop_stack_entry){
		.loop = loop,
		.held_cnt = held_cnt(env->cur_state),
		.entry_id = ++env->loop_entry_cnt,
		.peeled = true,
		.exit_threshold = U64_MAX,
	};
	scalar_set_const(&frame->loop_stack[cnt].trip_index, 0);
	frame->loop_stack_cnt++;
	return &frame->loop_stack[cnt];
}

static bool try_peel_trip(const struct loop_stack_entry *entry)
{
	struct bpf_loop *loop = entry->loop;

	if (entry->trip >= loop->peel_cnt &&
	    (entry->trip >= loop->max_peel_cnt || !bpf_loop_partition_is_active(loop)))
		return false;
	loop->this_pass.peeled_cnt = max(loop->this_pass.peeled_cnt, entry->trip + 1);
	return true;
}

/* The loop of @entry starts its leftover. Nothing grew in it so far. */
static void leave_peeled_trips(struct bpf_verifier_env *env, struct loop_stack_entry *entry)
{
	struct bpf_func_state *frame;
	struct bpf_reg_state *reg;
	u32 i;

	entry->peeled = false;
	entry->loop->this_pass.has_leftover = true;
	entry->loop->leftover_epoch++;
	/* the leftover of the last pass had no trip count */
	entry->loop->guarded |= entry->loop->last_pass.needs_guard && !env->cur_state->speculative;
	entry->trip_index.grew_once = entry->trip_widened = false;
	bpf_for_each_reg_in_vstate(env->cur_state, frame, reg, reg->grew_once = false);
	for (i = 0; i < env->cur_state->equations.sym_cnt; i++)
		env->cur_state->equations.syms[i].grew_once = false;
}

/*
 * Push the loop entered at insn_idx onto the stack. Usually this adds a single
 * entry on top of its enclosing loop. However, an edge may enter an inner loop
 * directly, bypassing the header(s) of its enclosing loop(s), e.g.:
 *
 *   1: for (...):       // enclosing loop, header at 1
 *   2:   for (...):     // inner loop, header at 2
 *        ...
 *   3: if ...:
 *        goto 2b;       // enters loop 2 without going through header 1
 *
 * Such a bypass makes the enclosing loop irreducible, so its header is missing
 * from the stack and both headers (1) and (2) need to be pushed onto stack.
 *
 * Assumes loop_stack_pop() has already truncated the stack to the common ancestor
 * of the bpf_loop_at_index(env->insn_idx) and whatever was at the top of the loop stack.
 */
static int loop_stack_push(struct bpf_verifier_env *env, bool *pushed)
{
	struct bpf_insn_aux_data *aux = env->insn_aux_data;
	struct bpf_func_state *frame = cur_func(env);
	struct loop_stack_entry *entry = bpf_top_loop(frame);
	u32 missing_headers[LOOP_STACK_SIZE];
	u32 num_missing = 0;
	int h;

	/* bpf_compute_loops() checked how deep loops nest */
	for (h = bpf_loop_at_index(env, env->insn_idx);
	     h >= 0 && !(entry && entry->loop == aux[h].loop); h = aux[h].loop_header)
		missing_headers[num_missing++] = h;

	*pushed = num_missing;
	while (num_missing--) {
		h = missing_headers[num_missing];
		/* wherever it is entered: a loop can have more than one entry */
		if (aux[h].loop->exit_to < 0) {
			verbose(env, "loop at insn %d never exits\n", h);
			return -EINVAL;
		}
		entry = push_loop(env, frame, aux[h].loop);
		if (!entry)
			return -ENOMEM;
		if (env->log.level & BPF_LOG_LEVEL2)
			verbose(env, "entering loop %d\n", h);
		if (h != env->insn_idx && !env->path_sensitive && !try_peel_trip(entry))
			leave_peeled_trips(env, entry);
	}
	return 0;
}

/*
 * An exit from a loop can cross several nested loops, e.g.:
 *
 *   1: for (...):
 *   2:   for (...):
 *   3:     for (...):
 *            if ...:    // before goto the loop stack is [1, 2, 3 <top>]
 *              goto 1b; // after goto it should become [1]
 */
static void loop_stack_pop(struct bpf_verifier_env *env)
{
	struct bpf_insn_aux_data *aux = env->insn_aux_data;
	struct bpf_func_state *frame = cur_func(env);
	int cnt = frame->loop_stack_cnt, new_cnt;
	int h, i;

	/* the function stays in its recursion */
	new_cnt = cnt && frame->loop_stack[0].loop->kind == BPF_LOOP_RECURSION;
	/*
	 * Walk the loop nest of insn_idx outwards (innermost first) and stop at
	 * the first loop that is present on the stack - that loop is the common
	 * ancestor and becomes the new top. If no enclosing loop is on the
	 * stack, drop all loops.
	 */
	for (h = bpf_loop_at_index(env, env->insn_idx); h >= 0; h = aux[h].loop_header) {
		for (i = cnt - 1; i >= 0; i--) {
			if (frame->loop_stack[i].loop == aux[h].loop) {
				new_cnt = i + 1;
				goto pop;
			}
		}
	}

pop:
	if (env->log.level & BPF_LOG_LEVEL2)
		for (i = cnt - 1; i >= new_cnt; i--)
			if (frame->loop_stack[i].loop->kind == BPF_LOOP_JUMPS)
				verbose(env, "exiting loop %d\n",
					frame->loop_stack[i].loop->header);
	leave_loops(frame, new_cnt);
	if (new_cnt != cnt)
		bpf_equations_clean(env, env->cur_state);
}

static bool xreg_has_id(struct bpf_verifier_state *st, u32 id)
{
	u32 mask = BIT(STACK_SPILL) | BIT(STACK_DYNPTR) | BIT(STACK_ITER) | BIT(STACK_IRQ_FLAG);
	struct bpf_stack_state *slot;
	struct bpf_func_state *frame;
	struct bpf_reg_state *reg;

	bpf_for_each_reg_in_vstate_mask(st, frame, reg, slot, mask, ({
		if (reg->id == id || reg->parent_id == id)
			return true;
	}));
	return false;
}

/*
 * The current state went around a loop. If it holds more than the states at the header, none of
 * them subsumes it, and it has no join. It goes around again:
 *	bpf_for(i, 0, n) { if (prev) release(prev); prev = cur; cur = acquire(); }
 * The number of xregs limits the references: a reference that is in no xreg is a leak. The
 * number of peeled trips limits the rest. The state continues until it holds more, so it is
 * unproven where a check fails on a path. Returns 1 if it ends here.
 */
static int check_held_in_leftover(struct bpf_verifier_env *env,
				  const struct loop_stack_entry *entry)
{
	struct bpf_verifier_state *st = env->cur_state;
	u32 held = held_cnt(st), i;
	bool leak = false;

	if (entry->peeled || held <= entry->held_cnt)
		return 0;
	/* the callers have xregs for the first ones */
	for (i = st->frame[0]->entry_refs; i < st->acquired_refs && !leak; i++) {
		if (st->refs[i].type != REF_TYPE_PTR || st->refs[i].ctx_arg)
			continue;
		bpf_add_cost(env, bpf_xreg_cnt(st), BPF_COST_SCAN);
		leak = !xreg_has_id(st, st->refs[i].id);
		held--;
	}
	if (!leak && held <= entry->held_cnt + entry->loop->this_pass.peeled_cnt)
		return 0;
	if (st->speculative)
		return -EINVAL;
	verbose(env, "loop at insn %d acquires more than it releases\n", entry->loop->header);
	env->imprecise |= !env->err;
	st->suspect_loops |= entry->loop->suspect_bit;
	st->holds_too_much = true;
	if (bpf_same_insns_unproven(env))
		return -EINVAL;
	note_error(env, -EINVAL);
	st->holds_too_much = false;
	st->max_held_cnt = st->max_held_cnt ?: held_cnt(st);
	return held_cnt(st) > st->max_held_cnt;
}

/*
 * A path-sensitive run is in a loop with a trip count. If only the jump on the iv depends on
 * the xregs that moved, the path can take the same edges again and again:
 *	for (i = 0; i < 100000; i++) { if (rnd() && n < 8) n++; }
 * Two trips show a step also for 'sum += i', and more than 2^32 trips also for a ring index.
 * If the steps are not constant, the skip or "infinite" is a guess.
 * If the bound moved, there is no skip. A later saved trip can have the same bound.
 * Returns 1 if it skipped these trips.
 */
static int fast_forward_trips(struct bpf_verifier_env *env, struct loop_stack_entry *entry)
{
	struct bpf_verifier_state *cur = env->cur_state, *old = &entry->header_state->st;
	const struct loop_stack_entry *saved = bpf_top_loop(old->frame[old->curframe]);
	u32 period = entry->trip - saved->trip;
	bool infinite = entry->trips_left > BPF_MAX_TRIPS, guess;
	u64 factor = div_u64(entry->trips_left - 1, period);
	DECLARE_BITMAP(iv_xregs, MAX_BPF_XREG) = {};
	int err;

	/* the answer needs a walk over the program */
	if ((infinite ? entry->loop->infinite : entry->trips_left <= period) ||
	    (!infinite && saved->exit_threshold != entry->exit_threshold) ||
	    (u64)entry->trip * entry->loop->nr_insns < env->prog->len)
		return 0;
	bpf_fast_forward_xregs(env, old, cur, 0, iv_xregs);
	err = bpf_jumps_see_same(env, old, cur, entry->iv_jump_idx, infinite ? NULL : iv_xregs);
	if (err <= 0)
		return err;
	guess = !bpf_steps_are_constant(env, entry, iv_xregs, infinite, factor);
	if (infinite) {
		entry->loop->infinite = true;
		entry->loop->infinite_is_guess = guess || env->run_has_guess;
		return 0;
	}
	env->run_has_guess |= guess;
	bpf_fast_forward_xregs(env, old, cur, factor, iv_xregs);
	entry->iv_jump_idx = 0;
	entry->trips_left = 1;
	return 1;
}

/*
 * A path of a path-sensitive run starts a trip. Compare it with the state in which it started
 * trip 0, 1, 2, 4, ...
 * If the jumps see the same values, the loop is infinite and needs may_goto.
 * With a trip count the path makes that many trips. Else it makes up to
 * env->failing_path_max_trips. Returns 1 if it ends here.
 */
static int failing_path_trip(struct bpf_verifier_env *env, struct loop_stack_entry *entry)
{
	struct bpf_verifier_state *cur = env->cur_state, *old = &entry->header_state->st;
	struct bpf_loop *loop = entry->loop;
	struct loop_stack_entry mine;
	int err;

	if (entry->trip > env->failing_path_max_trips &&
	    (!entry->trips_left || entry->trips_left > BPF_MAX_TRIPS)) {
		env->too_deep = true;
		return 1;
	}
	if (entry->header_state) {
		mine = *entry;
		*entry = *bpf_top_loop(old->frame[old->curframe]);
		err = bpf_same_join_key(old, cur);
		*entry = mine;
		if (err)
			err = entry->trips_left ? fast_forward_trips(env, entry) :
						  bpf_jumps_see_same(env, old, cur, -1, NULL);
		if (err < 0)
			return err;
		if (err && entry->trips_left)
			return bpf_flow_save_header_state(env, entry);
		if (err && !loop->infinite && !loop->rt_bounded) {
			loop->infinite = true;
			/* the next runs keep it */
			loop->infinite_is_guess = env->run_has_guess;
			bpf_flow_needs_guard(env, loop);
			return 0;
		} else if (err && !bpf_values_grew_in_deps(env, old, cur)) {
			return 1;
		}
	}
	return bpf_trip_is_saved(entry) ? bpf_flow_save_header_state(env, entry) : 0;
}

/*
 * The cpu can speculate past the jump that the equations decide.
 * The removal of dead code can delete an edge only from a conditional jump.
 */
static bool infeasible_state_ends(struct bpf_verifier_env *env)
{
	int from = env->cur_state->last_insn_idx;

	return env->cur_state->equations.infeasible && env->bypass_spec_v1 && from >= 0 &&
	       bpf_insn_is_cond_jump(env->prog->insnsi[from].code);
}

/* The current state came back to the header of the loop of @entry. Returns 1 if it ends here. */
static int next_trip(struct bpf_verifier_env *env, struct loop_stack_entry *entry,
		     bool *starts_leftover)
{
	entry->trip++;
	if (entry->loop->kind != BPF_LOOP_RECURSION) {
		bpf_equations_next_trip(env, env->cur_state, entry - cur_func(env)->loop_stack);
		/* No run makes 2^63 trips. The header is not dead code: a trip started there. */
		if (infeasible_state_ends(env) ||
		    (env->bypass_spec_v1 && cnum64_is_empty(entry->trip_index.r64)))
			return 1;
	}
	if (env->path_sensitive)
		return failing_path_trip(env, entry);
	if (!entry->peeled)
		return check_held_in_leftover(env, entry);
	*starts_leftover = !bpf_flow_trip_is_new(env, entry) || !try_peel_trip(entry);
	if (*starts_leftover)
		entry->entry_id = ++env->loop_entry_cnt;
	return 0;
}

/* @callee is the frame of a function that is verified on its own */
static int enter_recursion(struct bpf_verifier_env *env, struct bpf_func_state *callee)
{
	u32 cycle = env->subprog_info[callee->subprogno].cycle;
	struct bpf_loop *loop = env->insn_aux_data[env->subprog_info[cycle].start].recursion_loop;
	struct loop_stack_entry *entry, *from = env->cur_state->frame[0]->loop_stack;
	bool starts_leftover;
	int err = 0;

	if (!loop)
		return 0;
	entry = push_loop(env, callee, loop);
	if (!entry)
		return -ENOMEM;
	starts_leftover = !try_peel_trip(entry);
	if (env->cur_state->frame[0]->loop_stack_cnt && from->loop == loop) {
		*entry = *from;
		starts_leftover = false;
		err = next_trip(env, entry, &starts_leftover);
	}
	if (starts_leftover)
		leave_peeled_trips(env, entry);
	return err;
}

/* The helper at env->insn_idx calls the callback again and again. @back: the callback returned. */
static int enter_callback(struct bpf_verifier_env *env, bool back, struct bpf_loop **backedge_loop)
{
	struct bpf_loop *loop = cur_aux(env)->callback_loop;
	struct bpf_func_state *frame = cur_func(env);
	struct loop_stack_entry *entry;
	bool starts_leftover = false;
	int err = 0;

	if (!loop)
		return 0;
	if (back) {
		entry = bpf_top_loop(frame);
		err = next_trip(env, entry, &starts_leftover);
		*backedge_loop = starts_leftover ? NULL : loop;
	} else {
		entry = push_loop(env, frame, loop);
		if (!entry)
			return -ENOMEM;
		if (env->path_sensitive)
			return failing_path_trip(env, entry);
		starts_leftover = !try_peel_trip(entry);
	}
	if (starts_leftover)
		leave_peeled_trips(env, entry);
	return err;
}

/* The current state is at the header of a loop and starts its leftover */
int bpf_flow_start_leftover(struct bpf_verifier_env *env)
{
	leave_peeled_trips(env, bpf_top_loop(cur_func(env)));
	return enter_callback(env, false, NULL);
}

/*
 * @st came back from a call unwound and is at the insn behind the call. It does not go on there:
 * the frame is unwound in turn, at the call, see check_unwound_arrival(). What the kernel unwound
 * always, whatever the insn is. What left with unwind_exit of the program unless the program has
 * unwind_goto there, which is a jump for it.
 */
static bool unwound_in_turn(const struct bpf_verifier_env *env, const struct bpf_verifier_state *st)
{
	if (st->unwound == BPF_CANCELLED)
		return true;
	return st->unwound == BPF_UNWOUND && !bpf_is_unwind_goto(&env->prog->insnsi[env->insn_idx]);
}

/*
 * The current state gets to env->insn_idx. Leave the loops that the insn is not in. Enter
 * the loops that it is in. Returns 1 if the state ends here.
 * @backedge_loop: the state came back to the header of that loop.
 * @starts_leftover: see bpf_flow_start_leftover()
 */
int bpf_flow_loop_enter(struct bpf_verifier_env *env, struct bpf_loop **backedge_loop,
			bool *starts_leftover)
{
	struct bpf_func_state *frame = cur_func(env);
	struct loop_stack_entry *entry;
	bool pushed;
	int err;

	if (infeasible_state_ends(env))
		return 1;

	/* The state does not run this insn: its frame leaves at the call before it. */
	if (unwound_in_turn(env, env->cur_state))
		return 0;

	/* The callback came back to the helper that calls it, in the same trip. */
	if (frame->callback_depth)
		return enter_callback(env, true, backedge_loop);

	loop_stack_pop(env);
	if (infeasible_state_ends(env))
		return 1;

	err = loop_stack_push(env, &pushed);
	if (err)
		return err;

	entry = bpf_top_loop(frame);
	if (!entry || entry->loop != cur_aux(env)->loop)
		return enter_callback(env, false, NULL);
	if (env->path_sensitive)
		return (pushed ? failing_path_trip(env, entry) :
			next_trip(env, entry, starts_leftover)) ?:
		       enter_callback(env, false, NULL);
	if (pushed) {
		*starts_leftover = !try_peel_trip(entry);
		return *starts_leftover ? 0 : enter_callback(env, false, NULL);
	}

	*backedge_loop = entry->loop;
	err = next_trip(env, entry, starts_leftover);
	if (err || *starts_leftover)
		return err;
	return enter_callback(env, false, NULL);
}

/*
 * The value that a cancelled struct_ops program returns. The struct_ops chooses it for the member
 * that @prog is attached to, see bpf_struct_ops.cancelled_retval. It is asked only about a member
 * that returns an integer, for which check_return_code() accepts every value. A member that
 * returns void or a pointer keeps 0.
 */
static int struct_ops_cancelled_retval(const struct bpf_prog *prog)
{
	const struct bpf_struct_ops *st_ops = prog->aux->st_ops;
	const struct btf_type *proto = prog->aux->attach_func_proto;

	if (!st_ops->cancelled_retval || !proto->type ||
	    btf_type_resolve_ptr(prog->aux->attach_btf, proto->type, NULL))
		return 0;
	return st_ops->cancelled_retval(prog);
}

/*
 * The value that a cancelled program returns to the kernel. No code of the program chose it, so it
 * is the value that refuses, drops or changes nothing. That is 0, except for:
 *
 *	tc					TC_ACT_SHOT, 0 is TC_ACT_OK
 *	lwt, flow dissector			BPF_DROP, 0 is BPF_OK
 *	syscall					-ECANCELED, 0 tells user space that all was done
 *	struct_ops				what the struct_ops chooses for the member, or 0
 *	lsm, the hook returns an errno		-EPERM, 0 allows the operation
 *	the range is [1, 1]			1, hooks that cannot refuse
 *
 * Each is a value that check_return_code() accepts. It has to be, because no state is checked with
 * it. An extension returns the value for the type of the program that it extends. If the program
 * has an exception callback, the callback gets the value and chooses what the program returns.
 *
 * Two values can be wrong in a way that is not known at load time: a cls_bpf classifier that is not
 * in direct-action mode takes 2 for a class, and a stream parser of sk_skb takes 0 for a message
 * that is not complete.
 */
int bpf_cancelled_retval(struct bpf_verifier_env *env)
{
	struct bpf_prog *prog = env->prog;
	struct bpf_retval_range range;

	switch (resolve_prog_type(prog)) {
	case BPF_PROG_TYPE_SCHED_CLS:
	case BPF_PROG_TYPE_SCHED_ACT:
		return TC_ACT_SHOT;
	case BPF_PROG_TYPE_LWT_IN:
	case BPF_PROG_TYPE_LWT_OUT:
	case BPF_PROG_TYPE_LWT_XMIT:
	case BPF_PROG_TYPE_LWT_SEG6LOCAL:
	case BPF_PROG_TYPE_FLOW_DISSECTOR:
		return BPF_DROP;
	case BPF_PROG_TYPE_SYSCALL:
		return -ECANCELED;
	case BPF_PROG_TYPE_XDP:
		return XDP_ABORTED;
	case BPF_PROG_TYPE_NETFILTER:
		return NF_DROP;
	case BPF_PROG_TYPE_SK_SKB:
	case BPF_PROG_TYPE_SK_MSG:
	case BPF_PROG_TYPE_SK_REUSEPORT:
	case BPF_PROG_TYPE_SK_LOOKUP:
		return SK_DROP;
	default:
		break;
	}
	if (prog->type == BPF_PROG_TYPE_STRUCT_OPS)
		return struct_ops_cancelled_retval(prog);
	if (get_func_retval_range(prog, &range) && range.minval < 0)
		return -EPERM;
	if (!program_returns_void(env) && return_retval_range(env, &range) && range.minval > 0)
		return range.minval;
	return 0;
}

/*
 * The kernel called the current frame of @st, or it is the main program of an extension or the
 * exception callback. The program ends when this frame leaves.
 */
static bool frame_is_top(const struct bpf_verifier_env *env, const struct bpf_verifier_state *st)
{
	const struct bpf_func_state *frame = st->frame[st->curframe];

	if (st->curframe)
		return false;
	return bpf_subprog_is_main(env, frame->subprogno) || frame->in_async_callback_fn ||
	       frame->in_exception_callback_fn;
}

/*
 * Does the current frame of @st hold what it acquired since its entry, or is it in other sections
 * than it was called in? A frame that released a lock of a caller (took_locks) counts too: the
 * hidden slots of the caller have to learn that, see bpf_pad_visit().
 */
static bool frame_holds_resources(const struct bpf_verifier_state *st)
{
	const struct bpf_func_state *frame = st->frame[st->curframe];

	return st->acquired_refs != frame->entry_refs || frame->took_locks ||
	       st->active_rcu_locks != frame->call_rcu_locks ||
	       st->active_preempt_locks != frame->call_preempt_locks;
}

/*
 * Returns why the current frame of @st cannot be cancelled, or 0 if it can: its function has no
 * exit, the program is loaded without CAP_PERFMON, or the frame has a caller in the program and
 * its function cannot leave with cancel_exit.
 */
static enum bpf_pad_conflict frame_cannot_unwind(struct bpf_verifier_env *env,
						 const struct bpf_verifier_state *st)
{
	const struct bpf_func_state *frame = st->frame[st->curframe];
	const struct bpf_subprog_info *sub = &env->subprog_info[frame->subprogno];

	/* unwind_frame() needs an insn at which the state leaves the function. */
	if (sub->exit_idx == U32_MAX)
		return BPF_CONFLICT_NO_EXIT;
	/* A landing pad has no nospec barrier, so only a loader with CAP_PERFMON gets one. */
	if (!bpf_may_unwind(env))
		return BPF_CONFLICT_NO_PERFMON;
	if (!frame_is_top(env, st) && !sub->bail_unwinds)
		return BPF_CONFLICT_CANNOT_UNWIND;
	return BPF_NO_CONFLICT;
}

/*
 * The current frame calls @subprog, with a call, callx or a helper that has an unwind label. If the
 * frame cannot be cancelled, or its function is 'stuck' and has a caller in the program, a
 * cancellation of @subprog would have nowhere to go. So mark @subprog 'stuck' too, see
 * check_may_goto_site(). If a state has left @subprog before, or a frame of @subprog has made a
 * call before, the pass is repeated with the mark set from its start.
 */
static void stuck_frame_calls(struct bpf_verifier_env *env, int subprog)
{
	struct bpf_subprog_info *caller = &env->subprog_info[cur_func(env)->subprogno];
	struct bpf_subprog_info *sub = &env->subprog_info[subprog];
	const struct bpf_verifier_state *st = env->cur_state;

	if (sub->stuck)
		return;
	if (!frame_cannot_unwind(env, st) && (!caller->stuck || frame_is_top(env, st))) {
		caller->made_calls = true;
		return;
	}
	env->faults_late |= sub->soft_unwinds || sub->made_calls ||
			    ((sub->did_unwind || sub->did_cancel) && sub->bail_unwinds);
	bpf_subprog_set_stuck(sub, BPF_STUCK_CALLED, env->insn_idx);
}

/* This insn is a site of @kind. Push a copy of the current state that leaves its frame here. */
static int push_unwind_edge(struct bpf_verifier_env *env, enum bpf_site_kind kind)
{
	struct bpf_verifier_state *branch;

	if (env->cur_state->speculative)
		return 0;
	branch = push_stack(env, -1, env->insn_idx, false);
	if (IS_ERR(branch))
		return PTR_ERR(branch);
	env->head->site_kind = kind;
	return 0;
}

/*
 * The pass does not expect @loop to need may_goto before this insn. If it does, the pass restarts
 * for the states that did not take the edge, see bpf_flow_needs_guard(). In a frame that the kernel
 * called and that holds nothing the edge ends at the landing pad: no check can fail on it and no
 * caller gets the state. So the record at the site is all of the edge, and it needs no copy.
 */
static int guess_loop_guard(struct bpf_verifier_env *env, struct bpf_loop *loop)
{
	const struct bpf_verifier_state *st = env->cur_state;

	if (env->path_sensitive || bpf_prog_is_offloaded(env->prog->aux) ||
	    !frame_is_top(env, st) || frame_holds_resources(st) || frame_cannot_unwind(env, st)) {
		loop->this_pass.no_guard_edges = true;
		return 0;
	}
	cur_aux(env)->loop_guard = true;
	return PTR_ERR_OR_ZERO(bpf_pad_visit(env, st, env->insn_idx, BPF_SITE_GUARD));
}

/*
 * A loop has no trip count, and nothing stops it at run time. It gets may_goto
 * before this insn. When the time of may_goto is up, the frame is cancelled here,
 * with the registers and the stack as they are, see unwind_frame().
 * Every state that goes through the loop does that, see bpf_flow_needs_guard().
 */
static int check_loop_guard(struct bpf_verifier_env *env)
{
	struct bpf_insn_aux_data *aux = &env->insn_aux_data[env->insn_idx];
	struct bpf_loop *loop;
	int err;

	/* The callback came back to the helper that calls it: the program is not in front of it. */
	if (!aux->guard_place || cur_func(env)->callback_depth)
		return 0;
	loop = env->insn_aux_data[bpf_loop_at_index(env, env->insn_idx)].loop;
	if (loop->rt_bounded) {
		loop->this_pass.no_guard_edges = true;
		return 0;
	}
	if (!(env->path_sensitive ? loop->infinite : loop->guarded))
		return guess_loop_guard(env, loop);

	env->imprecise |= !env->err;
	env->run_has_guess |= loop->infinite_is_guess;
	/* the device runs the insns that the driver was given, without may_goto */
	if (bpf_prog_is_offloaded(env->prog->aux)) {
		verbose(env, "loop at insn %d has no known bound in an offloaded program\n",
			loop->header);
		env->cur_state->suspect_loops |= loop->suspect_bit;
		return -EINVAL;
	}

	aux->loop_guard = true;
	err = push_unwind_edge(env, BPF_SITE_GUARD);
	/* more peeled trips can show that the edge is dead */
	if (!err && env->head)
		env->head->st.suspect_loops |= loop->suspect_bit;
	/*
	 * The state on that edge leaves the function and never gets to the code after the loop.
	 * So the state that stays carries the loop as a suspect for errors in that code.
	 */
	if (!err && env->head && !frame_is_top(env, env->cur_state))
		env->cur_state->suspect_loops |= loop->suspect_bit;
	return err;
}

/*
 * The insn is a may_goto of the program (can_loop, cond_break). When its time is up, the kernel
 * cancels the program here, as at a may_goto that the verifier adds: a copy of the state leaves the
 * frame, see unwind_frame(), and no state takes the jump. The jump stays an edge of the control
 * flow graph and of liveness, so what the program reads only at the target is live here.
 *
 * Returns 1 if the frame is cancelled here. Returns 0 if the insn stays a plain jump: it jumps
 * over nothing, see bpf_mark_may_goto_nops(), no JIT runs the timed form (BPF_MAX_LOOPS trips are
 * a bound of the loop, not a time-out), or its function cannot be cancelled ('stuck'). An insn is
 * rewritten in one way, so the mark holds for all frames of the function, and the pass is repeated
 * if the mark comes late.
 */
static int check_may_goto_site(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = &env->subprog_info[cur_func(env)->subprogno];
	int err;

	if (cur_aux(env)->may_goto_nop || !env->prog->jit_requested ||
	    !bpf_jit_supports_timed_may_goto() || bpf_prog_is_offloaded(env->prog->aux))
		return 0;
	if (sub->stuck || frame_cannot_unwind(env, env->cur_state)) {
		env->faults_late |= (sub->soft_unwinds || sub->made_calls) && !sub->stuck;
		bpf_subprog_set_stuck(sub, BPF_STUCK_AT_SITE, env->insn_idx);
		return 0;
	}
	sub->soft_unwinds = true;
	err = push_unwind_edge(env, BPF_SITE_MAY_GOTO);
	return err ?: 1;
}

/*
 * An access through @reg faults when @reg points to arena and the page is not mapped, and the
 * kernel cancels the program there. The site is the access itself, with the state before the insn:
 * the fault comes before the insn writes anything. The fault is skipped, and a load reads 0, where
 * the JIT has no unwind_exit and in a function that is 'stuck', as for check_may_goto_site().
 *
 * A program can have thousands of such accesses. So nothing is recorded where no state holds
 * anything: the landing pad releases nothing. If a state that holds something comes after states
 * that passed without a record, the pass is repeated and all states record, see bpf_pad_visit().
 * And one cancelled copy of the state serves a stretch of insns without a call or a store to the
 * stack of a caller ('fault_edge'), because only those change what the caller gets.
 */
static int check_arena_site(struct bpf_verifier_env *env, const struct bpf_reg_state *reg)
{
	struct bpf_insn_aux_data *aux = cur_aux(env);
	struct bpf_verifier_state *st = env->cur_state;
	struct bpf_func_state *frame = cur_func(env);
	struct bpf_subprog_info *sub = &env->subprog_info[frame->subprogno];
	struct bpf_pad_plan *plan;
	bool visits;

	/* frame_cannot_unwind() does not ask the JIT about a frame that the kernel called. */
	if (reg->type != PTR_TO_ARENA || !bpf_jit_supports_unwind())
		return 0;
	if (sub->stuck || frame_cannot_unwind(env, st)) {
		env->faults_late |= (sub->soft_unwinds || sub->made_calls) && !sub->stuck;
		bpf_subprog_set_stuck(sub, BPF_STUCK_AT_SITE, env->insn_idx);
		aux->fault_skips = true;
		return 0;
	}
	sub->soft_unwinds = true;
	visits = frame_holds_resources(st) || aux->fault_full || bpf_pad_plan(aux, BPF_SITE_FAULT);
	if (!visits) {
		aux->fault_empty = true;
		if (frame->fault_edge)
			return 0;
	} else {
		if (aux->fault_empty && !aux->fault_full) {
			aux->fault_full = true;
			env->faults_late = true;
		}
		plan = bpf_pad_visit(env, st, env->insn_idx, BPF_SITE_FAULT);
		if (IS_ERR(plan))
			return PTR_ERR(plan);
		/* No error if the function turns out to be 'stuck', see do_check_all(). */
		if (plan->conflict) {
			bpf_pad_log(env, env->insn_idx, plan);
			/* for bpf_pads_note_causes() */
			plan->failed = true;
			return -EINVAL;
		}
		if (frame->fault_edge)
			return 0;
	}
	frame->fault_edge = true;
	return push_unwind_edge(env, BPF_SITE_FAULT);
}

/*
 * A landing pad releases the irq flags or the iterator with @id. The object can be in the stack of
 * a caller, so invalidate its stack slots in every frame.
 */
static void unmark_stack_obj(struct bpf_verifier_env *env, int id)
{
	u32 mask = (1 << STACK_IRQ_FLAG) | (1 << STACK_ITER);
	struct bpf_stack_state *slot;
	struct bpf_func_state *frame;
	struct bpf_reg_state *reg;
	int nr;

	bpf_for_each_reg_in_vstate_mask(env->cur_state, frame, reg, slot, mask, ({
		/* a lock in a global variable has no id, nor have the other slots of an iterator */
		if (!slot || !id || reg->id != id)
			continue;
		nr = 1;
		if (slot->slot_type[0] == STACK_ITER)
			nr = btf_type_by_id(reg->iter.btf, reg->iter.btf_id)->size / BPF_REG_SIZE;
		for (; nr; nr--, slot--) {
			bpf_mark_reg_not_init(env, &slot->spilled_ptr);
			memset(slot->slot_type, STACK_INVALID, sizeof(slot->slot_type));
		}
	}));
}

/*
 * The current frame leaves at a site. Do to the current state what the landing pad does: release
 * what the frame acquired since its entry, youngest first, and bring the state back to the sections
 * that it was in at the call. Pointers of the callers that are valid only under a lock or in a
 * section are invalidated like after a release by the program.
 * @plan: the record of the site, or NULL at an access to arena where no state holds anything.
 */
static int release_frame_resources(struct bpf_verifier_env *env, const struct bpf_pad_plan *plan)
{
	struct bpf_verifier_state *st = env->cur_state;
	struct bpf_func_state *frame = cur_func(env);
	u32 rcu, preempt, refs = st->acquired_refs;
	struct bpf_reference_state *ref;
	int id, err;

	/* The landing pad releases them, not an insn: nothing is recorded for the hidden slots. */
	env->pad_releases = true;
	while (st->acquired_refs > frame->entry_refs) {
		ref = &st->refs[st->acquired_refs - 1];
		id = ref->id;
		if (ref->type == REF_TYPE_PTR)
			err = release_reference(env, ref->id);
		else if (ref->type == REF_TYPE_IRQ)
			err = release_irq_state(env, ref->id);
		else
			err = release_lock_state(env, ref->type, ref->id, ref->ptr);
		if (verifier_bug_if(err, env, "the youngest of refs[] cannot be released"))
			return -EFAULT;
		unmark_stack_obj(env, id);
	}
	env->pad_releases = false;
	/* A lock is gone, or an object was freed under the lock of a caller who may point to it. */
	if (st->acquired_refs != refs)
		invalidate_non_owning_refs(env);
	/*
	 * When the pad releases the pointers, it has left the sections of the frame, and those of
	 * the callers too if a release may sleep ('outside'). It enters the sections of the call
	 * again only afterwards. If nothing protects RCU pointers in between, they are invalidated.
	 */
	rcu = min(st->active_rcu_locks, frame->call_rcu_locks);
	preempt = min(st->active_preempt_locks, frame->call_preempt_locks);
	if (plan) {
		rcu -= min(rcu, plan->outside[BPF_PAD_RCU]);
		preempt -= min(preempt, plan->outside[BPF_PAD_PREEMPT]);
	}
	st->active_rcu_locks = rcu;
	st->active_preempt_locks = preempt;
	if (!in_rcu_cs(env))
		invalidate_rcu_protected_refs(env);
	/* After the pad the caller is in the sections of its call, wherever the callee left. */
	st->active_rcu_locks = frame->call_rcu_locks;
	st->active_preempt_locks = frame->call_preempt_locks;
	return 0;
}

/*
 * Is it certain that the program keeps the site of @plan at @insn_idx? A pass takes the edge of
 * may_goto also in a loop that turns out to have a trip count and gets no may_goto, and a call is
 * a site only as long as a callee leaves at one. Until bpf_pads_settle() knows all sites, a
 * missing landing pad is an error only at a site that is certain.
 */
static bool site_is_certain(struct bpf_verifier_env *env, const struct bpf_pad_plan *plan,
			    int insn_idx)
{
	int s;

	switch (plan->kind) {
	case BPF_SITE_GUARD:
		return !bpf_flow_guard_is_guess(env, insn_idx);
	case BPF_SITE_CALL:
		bpf_pad_for_each_callee(plan, s)
			if (env->subprog_info[s].unwinds_for_sure)
				return true;
		return false;
	case BPF_SITE_CANCEL_CALL:
		bpf_pad_for_each_callee(plan, s)
			if (env->subprog_info[s].cancels_for_sure)
				return true;
		return false;
	default:
		return true;
	}
}

/*
 * The current frame of @st leaves at @insn_idx, a site of @kind, and @st is consumed. No insn
 * stands for the landing pad in the main pass: the verifier generates it afterwards, see
 * kernel/bpf/pads.c. So record what the frame holds, see bpf_pad_visit(), and do to @st what the
 * pad will do: release what the frame holds, put the value of the cancellation into R0 and leave
 * the frame as an exit does, marked as cancelled. At BPF_SITE_CALL the program unwinds instead:
 * the pad ends in unwind_exit and can pass R0 on, see bpf_pad_passes_on().
 *
 * If the verifier cannot generate the pad, @st ends here. That is an error of the pass, recorded
 * as an unproven insn, only at a site that the program is certain to keep, see site_is_certain().
 * Otherwise bpf_pads_settle() raises it if the site is still there. A call in a frame that cannot
 * be cancelled is no error if its callees can skip their sites, see bpf_pad_skip_faults().
 */
static int unwind_frame(struct bpf_verifier_env *env, struct bpf_verifier_state *st, int insn_idx,
			enum bpf_site_kind kind)
{
	struct bpf_func_state *frame = st->frame[st->curframe];
	struct bpf_subprog_info *sub = &env->subprog_info[frame->subprogno];
	struct bpf_verifier_state *cur = env->cur_state;
	int cur_idx = env->insn_idx, err = 0;
	bool kernel = bpf_site_is_cancel(kind), passes_on, late;
	struct bpf_pad_plan *plan = NULL;
	bool print_state, certain = true, stuck;
	enum bpf_pad_conflict conflict;
	u32 cnt;

	env->cur_state = st;
	env->insn_idx = insn_idx;
	passes_on = bpf_pad_passes_on(env, frame->subprogno, kind);
	if (kind != BPF_SITE_FAULT) {
		/* Keep the suspects for an error that only bpf_pads_settle() raises. */
		env->insn_aux_data[insn_idx].suspect_loops |= st->suspect_loops;
		plan = bpf_pad_visit(env, st, insn_idx, kind);
		err = PTR_ERR_OR_ZERO(plan);
		if (err)
			goto out;
		conflict = frame_cannot_unwind(env, st);
		/*
		 * The frame cannot be cancelled. If the site can be skipped, that replaces any
		 * other reason: no landing pad runs in this frame, see bpf_pads_settle().
		 */
		if (conflict && (!plan->conflict || !bpf_pad_must_unwind(env, plan)))
			plan->conflict = conflict;
		/* The value becomes the return value of the program, so it has to be a scalar. */
		if (!plan->conflict && !passes_on &&
		    bpf_site_has_value(env, frame->subprogno, kind) &&
		    frame->regs[bpf_site_value_reg(kind)].type != SCALAR_VALUE)
			plan->conflict = BPF_CONFLICT_NO_VALUE;
		certain = site_is_certain(env, plan, insn_idx);
		stuck = plan->conflict == BPF_CONFLICT_CANNOT_UNWIND ||
			plan->conflict == BPF_CONFLICT_NO_EXIT;
		/*
		 * There is no other way out. Not for may_goto of the program, an access to arena
		 * and a call above them either, but in a subprog that cannot unwind, and whether
		 * it is one may be found later in the pass. Then this error was none, see
		 * do_check_all().
		 */
		if (plan->conflict && certain && (bpf_pad_must_unwind(env, plan) || !stuck)) {
			bpf_pad_log(env, insn_idx, plan);
			/* for bpf_pads_note_causes() */
			plan->failed = true;
			err = -EINVAL;
			goto unproven;
		}
		/*
		 * The frame of the call cannot be cancelled, and its callees were cancelled only at
		 * sites that can be skipped. Mark them 'stuck', which stuck_frame_calls() missed.
		 */
		if (stuck && bpf_site_is_call(kind) && !bpf_pad_must_unwind(env, plan))
			err = bpf_pad_skip_faults(env, plan, insn_idx);
		if (plan->conflict)
			goto out;
	}

	/* At an access to arena check_arena_site() has recorded the state, if anything is held. */
	err = release_frame_resources(env, bpf_pad_plan(&env->insn_aux_data[insn_idx], kind));
	if (err)
		goto out;
	if (passes_on) {
		/* R0 stays as the callee left it, unless a release invalidated it. */
	} else if (!bpf_site_has_value(env, frame->subprogno, kind)) {
		bpf_mark_reg_known_scalar(&frame->regs[BPF_REG_0], bpf_cancelled_retval(env));
		bpf_equations_forget_xreg(env, st, bpf_xreg(st->curframe, BPF_REG_0));
	} else if (bpf_site_value_reg(kind) != BPF_REG_0) {
		frame->regs[BPF_REG_0] = frame->regs[bpf_site_value_reg(kind)];
		bpf_equations_forget_xreg(env, st, bpf_xreg(st->curframe, BPF_REG_0));
	}
	/* A pad that does not pass R2 on clears it. R2 matters only for a returned pair. */
	if (!bpf_pad_passes_r2(env, frame->subprogno, kind)) {
		if (bpf_ret_reg_pair(env, frame->subprogno))
			__mark_reg_const_zero(&frame->regs[BPF_REG_2]);
		bpf_equations_forget_xreg(env, st, bpf_xreg(st->curframe, BPF_REG_2));
	}

	st->unwound = 0;
	if (sub->bail_unwinds && !frame_is_top(env, st))
		st->unwound = bpf_unwound_mark(kernel, false);
	/*
	 * The callers of a global subprog were verified before it. Mark them, and start the pass
	 * again if the subprog still unwinds when the pass ends, see settle_late_unwinds().
	 */
	late = st->unwound && bpf_subprog_is_global(env, frame->subprogno) &&
	       !(kernel ? sub->did_cancel : sub->did_unwind);
	if (st->unwound && kernel)
		sub->did_cancel = true;
	else if (st->unwound)
		sub->did_unwind = true;
	if (late) {
		err = mark_unwind_above(env);
		if (err)
			goto out;
		env->pads_late = true;
	}
	if (st->unwound)
		bpf_pad_note_left(env, sub, plan, kind);
	/* Recorded per way of leaving: a caller asks about cancel_exit or about unwind_exit. */
	if (st->unwound && kernel) {
		sub->must_cancel |= plan && bpf_pad_must_unwind(env, plan);
		sub->cancels_for_sure |= certain;
	} else if (st->unwound) {
		sub->must_unwind |= plan && bpf_pad_must_unwind(env, plan);
		sub->unwinds_for_sure |= certain;
	}
	if (env->log.level & BPF_LOG_LEVEL2)
		verbose(env, "from %d to %s of func#%d\n", insn_idx,
			!st->unwound ? "exit" : kernel ? "cancel_exit" : "unwind_exit",
			frame->subprogno);
	if (frame_is_top(env, st)) {
		err = PROCESS_BPF_EXIT;
	} else if (!st->curframe && st->instance_id) {
		/*
		 * The states that leave the function are compared as if they were at one exit, so
		 * leave the loops first. A recursion is not left, see loop_stack_pop().
		 */
		cnt = frame->loop_stack_cnt &&
		      frame->loop_stack[0].loop->kind == BPF_LOOP_RECURSION;
		if (frame->loop_stack_cnt != cnt) {
			leave_loops(frame, cnt);
			bpf_equations_clean(env, st);
		}
		err = exit_func_on_its_own(env, sub->exit_idx);
	} else {
		err = process_bpf_exit_full(env, &print_state);
	}
	if (err == INSN_IDX_UPDATED)
		err = bpf_flow_deliver(env, st, env->insn_idx, insn_idx, false);
	else if (err == PROCESS_BPF_EXIT)
		err = 0;
unproven:
	/* The site is an unproven insn for @st, also if a check of the exit failed. */
	if (err < 0 && st->frame[0])
		err = min(bpf_flow_edge_unproven(env, st, insn_idx, err), 0);
out:
	env->cur_state = cur;
	/* On an error env->insn_idx stays at the site, where the error is recorded. */
	if (err >= 0)
		env->insn_idx = cur_idx;
	return err;
}

/*
 * The callee of the call before this insn did not return, and the current frame leaves in turn, at
 * the call. If the callee left with unwind_exit, the program has no unwind_goto after the call and
 * the verifier adds one. If the callee was cancelled, the verifier adds a cancel_goto, whether the
 * program has an unwind_goto there or not: a landing pad of the program could continue running, and
 * a cancellation ends only in the frame that the kernel called. The current state is consumed.
 */
static int check_unwound_arrival(struct bpf_verifier_env *env)
{
	bool kernel = bpf_unwound_cancelled(env->cur_state->unwound);

	env->cur_state->unwound = false;
	return unwind_frame(env, env->cur_state, env->insn_idx - 1,
			    kernel ? BPF_SITE_CANCEL_CALL : BPF_SITE_CALL);
}

/* Deliver the states that the insn pushed: to their next insn, or out of their frame at a site. */
static int flow_drain(struct bpf_verifier_env *env)
{
	struct bpf_verifier_stack_elem *elem;
	int err = 0;

	while ((elem = env->head)) {
		env->head = elem->next;
		if (err)
			;
		else if (elem->insn_idx < 0)
			err = unwind_frame(env, &elem->st, elem->prev_insn_idx, elem->site_kind);
		else
			err = bpf_flow_deliver(env, &elem->st, elem->insn_idx,
					       elem->prev_insn_idx, elem->again);
		bpf_free_verifier_state(env, &elem->st, false);
		kfree(elem);
	}
	return err;
}

/*
 * A subprog on a cycle of the call graph checks the stack at run time, see
 * bpf_insert_recursion_checks(). When there is no room, or the time slice is over, it leaves
 * at once: the frame is cancelled here, see unwind_frame().
 */
static int check_recursion_guard(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = &env->subprog_info[cur_func(env)->subprogno];

	if (!sub->recursive || env->insn_idx != sub->start)
		return 0;
	/* It got here by a jump, which goes past the check: at its entry a frame holds nothing. */
	if (frame_holds_resources(env->cur_state))
		return 0;
	return push_unwind_edge(env, BPF_SITE_RECURSION);
}

static bool is_error_of_state(struct bpf_verifier_env *env, int err)
{
	return err != -ENOMEM && err != -EINTR && !env->over_limit && !env->bug;
}

/* The pass has an error. The log ends with the first error. */
static void note_error(struct bpf_verifier_env *env, int err)
{
	if (!is_error_of_state(env, err))
		return;
	if (!env->err) {
		env->err = err;
		env->err_insn = env->insn_idx;
		env->log.level = 0;
		env->pass_max_cost = min(env->pass_max_cost, bpf_pass_max_cost(env));
	}
	if (!env->path_sensitive)
		bpf_note_unproven_insn(env, env->cur_state, env->insn_idx);
}

/* An error in a speculative state is no error */
static bool nospec_ends_path(struct bpf_verifier_env *env,
			     const struct bpf_verifier_state *st, int err)
{
	return st->speculative && err < 0 && is_error_of_state(env, err);
}

/* @st cannot take the edge to or from @idx. Returns 1 if only its path ends. */
int bpf_flow_edge_unproven(struct bpf_verifier_env *env, struct bpf_verifier_state *st, u32 idx,
			   int err)
{
	bool last;

	if (nospec_ends_path(env, st, err)) {
		need_nospec(env, idx);
		return 1;
	}
	swap(env->insn_idx, idx);
	last = !error_is_recoverable(err) || env->path_sensitive || bpf_same_insns_unproven(env);
	swap(env->cur_state, st);
	if (!env->path_sensitive)
		note_error(env, err);
	env->cur_state = st;
	if (last)
		return err;
	env->insn_idx = idx;
	return 1;
}

/* The call releases, locks, or makes a dynptr, an iterator or an irq flag */
static bool call_writes_held(struct bpf_verifier_env *env, const struct bpf_insn *insn)
{
	const struct bpf_func_proto *fn = NULL;
	struct bpf_kfunc_desc *desc;
	enum bpf_arg_type type;
	int i;

	if (bpf_helper_call(insn)) {
		bpf_get_helper_proto(env, insn->imm, &fn);
	} else {
		desc = find_kfunc_desc(env, insn->imm, insn->off);
		fn = desc ? &desc->proto : NULL;
	}
	for (i = 0; fn && i < MAX_BPF_FUNC_REG_ARGS; i++) {
		/* nothing is held for a pointer that an unproven insn made up */
		if (cur_regs(env)[BPF_REG_1 + i].type == SCALAR_VALUE)
			continue;
		type = fn->arg_type[i];
		if (arg_type_is_release(type) || (arg_type_is_dynptr(type) && (type & MEM_UNINIT)))
			return true;
		switch (base_type(type)) {
		case ARG_PTR_TO_SPIN_LOCK:
		case ARG_PTR_TO_RES_SPIN_LOCK:
		case ARG_PTR_TO_IRQ_FLAG:
		case ARG_PTR_TO_ITER:
		case ARG_PTR_TO_LIST_NODE:
		case ARG_PTR_TO_RB_NODE:
			return true;
		default:
			break;
		}
	}
	return false;
}

/*
 * Continue as if @insn is proven, to find the other unproven insns of the pass.
 * If it changes what is held, the next errors follow from this one, so the path ends.
 * Returns 0 if the path continues.
 */
static int skip_unproven_insn(struct bpf_verifier_env *env, const struct bpf_insn *insn)
{
	struct bpf_func_state *frame = cur_func(env);
	struct bpf_reg_state *regs = cur_regs(env);
	u16 def = cur_aux(env)->def_regs;
	u8 class = BPF_CLASS(insn->code), *type;
	int i, spi;

	if (bpf_insn_is_cond_jump(insn->code))
		return PTR_ERR_OR_ZERO(push_stack(env, env->insn_idx + insn->off + 1,
						  env->insn_idx, false));
	if (class == BPF_LD || ((class == BPF_JMP || class == BPF_JMP32) &&
				!bpf_helper_call(insn) && !bpf_pseudo_kfunc_call(insn)))
		return PROCESS_BPF_EXIT;
	/* nothing follows bpf_throw(), see bpf_insn_successors() */
	if (class == BPF_JMP && (call_writes_held(env, insn) ||
				 bpf_is_throw_kfunc((struct bpf_insn *)insn)))
		return PROCESS_BPF_EXIT;
	/* what it stores can be read */
	for_each_set_bit(spi, cur_aux(env)->may_write_mask, bpf_stack_nr_slots(frame)) {
		type = bpf_stack_slot(frame, spi)->slot_type;
		for (i = 0; i < BPF_REG_SIZE; i++)
			if (type[i] == STACK_INVALID || type[i] == STACK_POISON)
				type[i] = STACK_MISC;
	}
	for (i = BPF_REG_0; i < BPF_REG_FP; i++) {
		if (!(def & BIT(i)))
			continue;
		if (class == BPF_JMP && i)
			bpf_mark_reg_not_init(env, &regs[i]);
		else
			mark_reg_unknown(env, regs, i);
	}
	leave_callback(frame);
	return 0;
}

/* These decide where the program can be attached, or what it reads */
struct prog_requirements {
	u32 val[12];
};

static struct prog_requirements get_prog_requirements(struct bpf_verifier_env *env)
{
	const struct bpf_prog *prog = env->prog;
	const struct bpf_prog_aux *aux = prog->aux;

	return (struct prog_requirements){{
		env->ops->convert_ctx_access ? 0 : aux->max_ctx_offset,
		aux->max_tp_access, aux->max_rdonly_access, aux->max_rdwr_access,
		aux->min_rdwr_write, aux->max_rdwr_write, aux->kprobe_write_ctx,
		prog->type == BPF_PROG_TYPE_EXT && env->seen_direct_write,
		prog->type == BPF_PROG_TYPE_PERF_EVENT && prog->call_get_stack,
		prog->tstamp_type_access, prog->kprobe_override, prog->enforce_expected_attach_type,
	}};
}

static void free_pushed_states(struct bpf_verifier_env *env)
{
	struct bpf_verifier_stack_elem *elem;

	while ((elem = env->head)) {
		env->head = elem->next;
		bpf_free_verifier_state(env, &elem->st, false);
		kfree(elem);
	}
}

/*
 * A load with a range of offsets makes a number of the pointers that are spilled there. If an
 * insn needed a pointer and got that number, load each slot in its own state:
 *	char *p[2] = { a, b };
 *	return p[i & 1][63];
 * Other loads keep the number: 'sum += word[i]' fails for a pointer.
 */
static int fork_stack_load(struct bpf_verifier_env *env, const struct bpf_insn *insn,
			   unsigned long ranges)
{
	struct bpf_verifier_state *st = env->cur_state, *part;
	DECLARE_BITMAP(slots, MAX_BPF_XREG) = {};
	u32 regno = insn->src_reg, xregno, last;
	struct bpf_stack_state *slot;
	struct bpf_func_state *frame;
	struct bpf_reg_state *reg;
	struct scalar value = {};
	bool has_ptr = false, needs_ptr;
	s64 min_off, max_off;
	int spi;

	/* the cpu can speculate with the address of another state */
	if (insn->code != (BPF_LDX | BPF_MEM | BPF_DW) || !(ranges & BIT(regno)) ||
	    cur_regs(env)[regno].type != PTR_TO_STACK || !env->bypass_spec_v1)
		return 0;
	/* without allow_ptr_leaks the load fails */
	needs_ptr = !env->allow_ptr_leaks || bpf_insn_makes_ptr(env);
	reg = &cur_regs(env)[regno];
	frame = bpf_func(env, reg);
	min_off = reg_smin(reg) + insn->off;
	max_off = reg_smax(reg) + insn->off;
	if (offset_is_far(reg) || min_off < -frame->allocated_stack || max_off >= 0 ||
	    !tnum_is_aligned(tnum_add(reg->var_off, tnum_const(insn->off)), BPF_REG_SIZE))
		return 0;
	bpf_add_cost(env, (max_off - min_off) / BPF_REG_SIZE, BPF_COST_XREG);
	for (spi = bpf_get_spi(max_off); spi <= bpf_get_spi(min_off); spi++) {
		scalar_set_const(&value, -(spi + 1) * BPF_REG_SIZE - insn->off);
		if (!scalar_subsumes(scalar_of(reg), &value))
			continue;
		slot = bpf_stack_slot(frame, spi);
		__set_bit(bpf_spi_to_xreg(spi), slots);
		has_ptr |= bpf_is_spilled_reg(slot) && !bpf_is_spilled_scalar_reg(slot);
	}
	if (!has_ptr)
		return 0;
	env->imprecise |= !env->err;
	if (!needs_ptr)
		return 0;
	/* no run has to load from all slots */
	env->extra_values = true;
	if (env->log.level & BPF_LOG_LEVEL)
		verbose(env, "fork R%d\n", regno);
	mark_reg_scratched(env, regno);
	last = find_last_bit(slots, MAX_BPF_XREG);
	for_each_set_bit(xregno, slots, MAX_BPF_XREG) {
		part = xregno == last ? st : push_stack(env, env->insn_idx, env->insn_idx, false);
		if (IS_ERR(part))
			return PTR_ERR(part);
		spi = bpf_xreg_to_spi(xregno);
		scalar_set_const(scalar_of(&part->frame[part->curframe]->regs[regno]),
				 -(spi + 1) * BPF_REG_SIZE - insn->off);
		bpf_equations_refine_by_reg(env, part, regno);
		if (part != st)
			env->head->again = true;
	}
	return 0;
}

/* Process the current state until it gets to the start of a basic block. */
static int do_check_block(struct bpf_verifier_env *env, int prev_insn_idx)
{
	struct bpf_verifier_state *state = env->cur_state;
	struct bpf_verifier_stack_elem *elem;
	struct bpf_insn *insns = env->prog->insnsi;
	int insn_cnt = env->prog->len;
	bool do_print_state = true, from_unproven;
	struct prog_requirements prog_requirements, new_requirements;
	bool again = prev_insn_idx == env->insn_idx;
	unsigned long ranges;
	bool stack_args;
	u32 held;

	mark_verifier_state_scratched(env);
	for (;;) {
		struct bpf_insn *insn;
		struct bpf_insn_aux_data *insn_aux;
		struct bpf_insn_fixups fixups;
		int err;

		err = bpf_check_limits(env);
		if (err)
			return err;

		env->prev_insn_idx = prev_insn_idx;
		if (env->insn_idx >= insn_cnt) {
			verbose(env, "invalid insn idx %d insn_cnt %d\n",
				env->insn_idx, insn_cnt);
			return -EFAULT;
		}

		insn = &insns[env->insn_idx];
		insn_aux = &env->insn_aux_data[env->insn_idx];

		/* A callback unwound: the call of its helper is visited once more. */
		if (bpf_unwound_cb(state->unwound)) {
			state->unwound = bpf_unwound_mark(bpf_unwound_cancelled(state->unwound),
							  false);
		} else if (unwound_in_turn(env, state)) {
			err = check_unwound_arrival(env);
			if (err)
				return err;
			goto process_bpf_exit;
		}

		account_processed_insn(env);

		state->last_insn_idx = env->prev_insn_idx;
		state->insn_idx = env->insn_idx;
		/*
		 * Record the incoming edge. A zero-offset conditional has identical
		 * successors, so its outcome cannot be reconstructed from the edge.
		 */
		if (!state->speculative && prev_insn_idx >= 0 && prev_insn_idx < insn_cnt) {
			struct bpf_insn *prev_insn = &insns[prev_insn_idx];
			int fallthrough_idx = prev_insn_idx + 1;
			int branch_idx = prev_insn_idx + bpf_jmp_offset(prev_insn) + 1;
			u8 class = BPF_CLASS(prev_insn->code);
			u8 opcode = BPF_OP(prev_insn->code);

			if ((class == BPF_JMP || class == BPF_JMP32) &&
			    opcode != BPF_JA && opcode != BPF_CALL && opcode != BPF_EXIT &&
			    opcode <= BPF_JCOND && branch_idx != fallthrough_idx) {
				if (env->insn_idx == branch_idx)
					bpf_diag_record_branch(env, prev_insn_idx, true);
				else if (env->insn_idx == fallthrough_idx)
					bpf_diag_record_branch(env, prev_insn_idx, false);
			}
		}

		if (env->log.level & BPF_LOG_LEVEL2 && do_print_state) {
			verbose(env, "\nfrom %d to %d%s:",
				env->prev_insn_idx, env->insn_idx,
				env->cur_state->speculative ?
				" (speculative execution)" : "");
			print_verifier_state(env, state, state->curframe, true);
			do_print_state = false;
		}

		if (env->log.level & BPF_LOG_LEVEL) {
			if (verifier_state_scratched(env))
				print_insn_state(env, state, state->curframe);

			verbose_linfo(env, env->insn_idx, "; ");
			env->prev_log_pos = env->log.end_pos;
			verbose(env, "%d: ", env->insn_idx);
			bpf_verbose_insn(env, insn);
			verbose(env, "\n");
			env->prev_insn_print_pos = env->log.end_pos - env->prev_log_pos;
			env->prev_log_pos = env->log.end_pos;
		}

		if (env->replay) {
			err = bpf_prog_offload_verify_insn(env, env->insn_idx,
							   env->prev_insn_idx);
			if (err)
				return err;
		} else if (bpf_prog_is_offloaded(env->prog->aux)) {
			/* the driver cannot forget what an imprecise state shows */
			note_pessimized_insn(env, env->insn_idx);
		}

		sanitize_mark_insn_seen(env);
		insn_aux->suspect_loops |= state->suspect_loops;
		prev_insn_idx = env->insn_idx;

		/* Sanity check: precomputed constants must match verifier state */
		if (!state->speculative && !env->err && !env->extra_values &&
		    insn_aux->const_reg_mask) {
			struct bpf_reg_state *regs = cur_regs(env);
			u16 mask = insn_aux->const_reg_mask;

			for (int r = 0; r < ARRAY_SIZE(insn_aux->const_reg_vals); r++) {
				u32 cval = insn_aux->const_reg_vals[r];

				if (!(mask & BIT(r)))
					continue;
				if (regs[r].type != SCALAR_VALUE)
					continue;
				if (!tnum_is_const(regs[r].var_off))
					continue;
				if (verifier_bug_if((u32)regs[r].var_off.value != cval,
						    env, "const R%d: %u != %llu",
						    r, cval, regs[r].var_off.value))
					return -EFAULT;
			}
		}

		/* Reduce verification complexity by stopping speculative path
		 * verification when a nospec is encountered.
		 */
		if (state->speculative && insn_aux->non_speculative_first)
			need_nospec(env, env->insn_idx);
		if (state->speculative && insn_aux->nospec)
			goto process_bpf_exit;
		insn_aux->speculative_first |= !insn_aux->seen;

		ranges = operands_with_range(env, insn);
		stack_args = cur_func(env)->out_stack_arg_cnt;

		err = check_loop_guard(env) ?: check_recursion_guard(env);
		err = err ?: fork_stack_load(env, insn, ranges);
		if (err)
			return err;

		bpf_equations_before_insn(env);
		held = held_cnt(state);
		from_unproven = reads_from_unproven(env);
		fixups = insn_aux->fixups;
		prog_requirements = get_prog_requirements(env);
		env->no_report = state->speculative;
		err = do_check_insn(env, &do_print_state) ?: bpf_equations_after_insn(env);
		env->no_report = false;
		new_requirements = get_prog_requirements(env);
		/* a join adds values only to a range */
		if ((ranges || stack_args || again) &&
		    memcmp(&prog_requirements, &new_requirements, sizeof(new_requirements)))
			note_pessimized_insn(env, prev_insn_idx);
		/* a call or an exit gave the state to the flow, the error is from there */
		if (err < 0 && !state->frame[0])
			return err;
		insn_aux->releases |= held_cnt(state) < held && err != PROCESS_BPF_EXIT;
		insn_aux->acquires |= held_cnt(state) > held;
		if (nospec_ends_path(env, state, err)) {
			/* Prevent this speculative path from ever reaching the
			 * insn that would have been unsafe to execute.
			 * What it noted does not apply to the other paths.
			 * check_fastcall_stack_contract() clears the pattern only once.
			 */
			fixups.fastcall_spills_num = insn_aux->fastcall_spills_num;
			insn_aux->fixups = fixups;
			need_nospec(env, prev_insn_idx);
			free_pushed_states(env);
			goto process_bpf_exit;
		} else if (error_is_recoverable(err) && !env->path_sensitive) {
			env->insn_idx = prev_insn_idx;
			if (bpf_same_insns_unproven(env))
				return err;
			if (from_unproven)
				bpf_note_reads_from_unproven(env, prev_insn_idx);
			else
				note_error(env, err);
			err = skip_unproven_insn(env, insn);
			if (err < 0)
				return err;
			if (err)
				goto process_bpf_exit;
			mark_from_unproven(env, prev_insn_idx, true);
			env->insn_idx++;
		} else if (err < 0) {
			return err;
		} else if (err == PROCESS_BPF_EXIT) {
			goto process_bpf_exit;
		} else if (err == INSN_IDX_UPDATED) {
		} else if (err == 0) {
			if (!bpf_pseudo_call(insn) && !bpf_is_callx(insn))
				mark_from_unproven(env, prev_insn_idx, from_unproven);
			env->insn_idx++;
		}

		/* only a store that stays gets it, see bpf_convert_ctx_accesses() */
		if (state->speculative && insn_aux->nospec_result && !insn_aux->fastcall_pattern) {
process_bpf_exit:
			account_current_path(env);
			bpf_free_verifier_state(env, state, false);
			memset(state, 0, sizeof(*state));
			return flow_drain(env);
		}

		/* if the insn pushed a part, the current state is a part too */
		for (elem = env->head; elem; elem = elem->next)
			again |= elem->again;
		err = flow_drain(env);
		if (err)
			return err;

		/* the parts of a state meet at the next insn */
		if (env->insn_idx < insn_cnt &&
		    (again || bpf_flow_is_bb_start(env, env->insn_idx))) {
			account_current_path(env);
			return bpf_flow_deliver(env, state, env->insn_idx, prev_insn_idx, false);
		}
	}
}

/* What the pass assumed about loops does not hold, see do_check_all() */
static bool pass_needs_restart(struct bpf_verifier_env *env)
{
	return (env->restart && bpf_flow_loops_lost_bound(env)) || env->guards_late ||
	       env->pads_late || env->faults_late;
}

/*
 * The loops that keep the current state apart pay for the work since the last state, but not
 * a loop that the state enters. A trip that is peeled on the budget of a loop belongs to that
 * loop. Such trips can use up the budget of an inner loop.
 */
static void charge_loops(struct bpf_verifier_env *env, u64 cost)
{
	const struct bpf_verifier_state *st = env->cur_state;
	const struct loop_stack_entry *e;
	struct bpf_loop *starved_loop = NULL;
	int fr, i;

	for (fr = st->curframe; env->pass && fr >= 0; fr--) {
		for (i = st->frame[fr]->loop_stack_cnt - 1; i >= 0; i--) {
			e = &st->frame[fr]->loop_stack[i];
			if ((e->peeled || e->loop->disjoint_apart) &&
			    (e->trip || e->loop->header != st->insn_idx))
				e->loop->this_pass.cost += cost;
			if (e->peeled && e->trip >= e->loop->peel_cnt) {
				if (starved_loop && e->loop->partitioned)
					starved_loop->this_pass.starved =
						e->loop->this_pass.starves = true;
				return;
			}
			if (e->loop->partitioned && !bpf_loop_has_budget(e->loop))
				starved_loop = e->loop;
		}
	}
}

static int do_check(struct bpf_verifier_env *env)
{
	bool level2 = env->log.level & BPF_LOG_LEVEL2;
	u64 log_pos = env->log.end_pos, diag_pos = 0;
	u64 cost = env->cost;
	int prev_insn_idx, err;

	err = bpf_flow_deliver(env, env->cur_state, env->insn_idx, -1, false);
	while (!err && !(env->path_sensitive && env->cost >= env->failing_path_max_cost)) {
		err = bpf_flow_next(env, &prev_insn_idx, &log_pos, &diag_pos);
		/* at the limit the work on equations is not complete, such a pass proves nothing */
		if (err == -ENOENT)
			return bpf_check_limits(env);
		if (err)
			break;
		charge_loops(env, env->cost - cost);
		cost = env->cost;
		/* A pass logs one basic block at a time. A path-sensitive run logs a full path. */
		bpf_diag_event_log_restore(env, diag_pos);
		if (!level2) {
			bpf_vlog_reset(&env->log, log_pos);
			env->prev_linfo = NULL;
		}
		err = do_check_block(env, prev_insn_idx);
		if (env->bug)
			return -EFAULT;
		/* a pass had no error at this insn, possibly with a state that has more values */
		if (err && env->path_sensitive && is_error_of_state(env, err) &&
		    (env->cur_state->infeasible || env->cur_state->equations.infeasible ||
		     !bpf_failing_path_may_end_at(env, env->insn_idx))) {
			bpf_free_verifier_state(env, env->cur_state, false);
			memset(env->cur_state, 0, sizeof(*env->cur_state));
			free_pushed_states(env);
			err = 0;
		}
	}
	/* bpf_flow_edge_unproven() noted it with the state that failed */
	if (err && !bpf_insn_is_unproven(env))
		note_error(env, err);
	env->run_over_budget |= !err;
	return err;
}

static int find_btf_percpu_datasec(struct btf *btf)
{
	const struct btf_type *t;
	const char *tname;
	int i, n;

	/*
	 * Both vmlinux and module each have their own ".data..percpu"
	 * DATASECs in BTF. So for module's case, we need to skip vmlinux BTF
	 * types to look at only module's own BTF types.
	 */
	n = btf_nr_types(btf);
	for (i = btf_named_start_id(btf, true); i < n; i++) {
		t = btf_type_by_id(btf, i);
		if (BTF_INFO_KIND(t->info) != BTF_KIND_DATASEC)
			continue;

		tname = btf_name_by_offset(btf, t->name_off);
		if (!strcmp(tname, ".data..percpu"))
			return i;
	}

	return -ENOENT;
}

/*
 * Add btf to the env->used_btfs array. If needed, refcount the
 * corresponding kernel module. To simplify caller's logic
 * in case of error or if btf was added before the function
 * decreases the btf refcount.
 */
static int __add_used_btf(struct bpf_verifier_env *env, struct btf *btf)
{
	struct btf_mod_pair *btf_mod;
	int ret = 0;

	/* check whether we recorded this BTF (and maybe module) already */
	if (bpf_index_find(&env->used_index, (unsigned long)btf) >= 0)
		goto ret_put;

	if (env->signature) {
		verbose(env, "signed program cannot bind any BTF\n");
		ret = -EACCES;
		goto ret_put;
	}
	btf_mod = bpf_table_next(env->used_btfs, env->used_btf_cnt);
	if (!btf_mod) {
		ret = -ENOMEM;
		goto ret_put;
	}
	btf_mod->btf = btf;
	btf_mod->module = NULL;

	/* if we reference variables from kernel module, bump its refcount */
	if (btf_is_module(btf)) {
		btf_mod->module = btf_try_get_module(btf);
		if (!btf_mod->module) {
			ret = -ENXIO;
			goto ret_put;
		}
	}

	return bpf_index_add(&env->used_index, (unsigned long)btf, env->used_btf_cnt++);

ret_put:
	/* Either error or this BTF was already added */
	btf_put(btf);
	return ret;
}

/* replace pseudo btf_id with kernel symbol address */
static int __check_pseudo_btf_id(struct bpf_verifier_env *env,
				 struct bpf_insn *insn,
				 struct bpf_insn_aux_data *aux,
				 struct btf *btf)
{
	const struct btf_var_secinfo *vsi;
	const struct btf_type *datasec;
	const struct btf_type *t;
	const char *sym_name;
	bool percpu = false;
	u32 type, id = insn->imm;
	s32 datasec_id;
	u64 addr;
	int i;

	t = btf_type_by_id(btf, id);
	if (!t) {
		verbose(env, "ldimm64 insn specifies invalid btf_id %d.\n", id);
		return -ENOENT;
	}

	if (!btf_type_is_var(t) && !btf_type_is_func(t)) {
		verbose(env, "pseudo btf_id %d in ldimm64 isn't KIND_VAR or KIND_FUNC\n", id);
		return -EINVAL;
	}

	sym_name = btf_name_by_offset(btf, t->name_off);
	addr = kallsyms_lookup_name(sym_name);
	if (!addr) {
		verbose(env, "ldimm64 failed to find the address for kernel symbol '%s'.\n",
			sym_name);
		return -ENOENT;
	}
	insn[0].imm = (u32)addr;
	insn[1].imm = addr >> 32;

	if (btf_type_is_func(t)) {
		aux->btf_var.reg_type = PTR_TO_MEM | MEM_RDONLY;
		aux->btf_var.mem_size = 0;
		return 0;
	}

	datasec_id = find_btf_percpu_datasec(btf);
	if (datasec_id > 0) {
		datasec = btf_type_by_id(btf, datasec_id);
		for_each_vsi(i, datasec, vsi) {
			if (vsi->type == id) {
				percpu = true;
				break;
			}
		}
	}

	if (!percpu && !env->allow_ptr_leaks) {
		verbose(env, "access to '%s' is allowed only to CAP_PERFMON and CAP_SYS_ADMIN\n",
			sym_name);
		return -EPERM;
	}

	type = t->type;
	t = btf_type_skip_modifiers(btf, type, NULL);
	if (percpu) {
		aux->btf_var.reg_type = PTR_TO_BTF_ID | MEM_PERCPU;
		aux->btf_var.btf = btf;
		aux->btf_var.btf_id = type;
	} else if (!btf_type_is_struct(t)) {
		const struct btf_type *ret;
		const char *tname;
		u32 tsize;

		/* resolve the type size of ksym. */
		ret = btf_resolve_size(btf, t, &tsize);
		if (IS_ERR(ret)) {
			tname = btf_name_by_offset(btf, t->name_off);
			verbose(env, "ldimm64 unable to resolve the size of type '%s': %ld\n",
				tname, PTR_ERR(ret));
			return -EINVAL;
		}
		aux->btf_var.reg_type = PTR_TO_MEM | MEM_RDONLY;
		aux->btf_var.mem_size = tsize;
	} else {
		aux->btf_var.reg_type = PTR_TO_BTF_ID;
		aux->btf_var.btf = btf;
		aux->btf_var.btf_id = type;
	}

	return 0;
}

static int check_pseudo_btf_id(struct bpf_verifier_env *env,
			       struct bpf_insn *insn,
			       struct bpf_insn_aux_data *aux)
{
	struct btf *btf;
	int btf_fd;
	int err;

	btf_fd = insn[1].imm;
	if (btf_fd) {
		btf = btf_get_by_fd(btf_fd);
		if (IS_ERR(btf)) {
			verbose(env, "invalid module BTF object FD specified.\n");
			return -EINVAL;
		}
		if (!btf_is_kernel(btf)) {
			verbose(env, "BTF fd for ksym is not a kernel BTF\n");
			btf_put(btf);
			return -EINVAL;
		}
	} else {
		if (!btf_vmlinux) {
			verbose(env, "kernel is missing BTF, make sure CONFIG_DEBUG_INFO_BTF=y is specified in Kconfig.\n");
			return -EINVAL;
		}
		btf_get(btf_vmlinux);
		btf = btf_vmlinux;
	}

	err = __check_pseudo_btf_id(env, insn, aux, btf);
	if (err) {
		btf_put(btf);
		return err;
	}

	return __add_used_btf(env, btf);
}

static bool is_tracing_prog_type(enum bpf_prog_type type)
{
	switch (type) {
	case BPF_PROG_TYPE_KPROBE:
	case BPF_PROG_TYPE_TRACEPOINT:
	case BPF_PROG_TYPE_PERF_EVENT:
	case BPF_PROG_TYPE_RAW_TRACEPOINT:
	case BPF_PROG_TYPE_RAW_TRACEPOINT_WRITABLE:
		return true;
	default:
		return false;
	}
}

/* A program that may run in NMI context must not free an object with NMI unsafe fields. */
bool bpf_prog_may_run_in_nmi(const struct bpf_verifier_env *env)
{
	enum bpf_prog_type prog_type = resolve_prog_type(env->prog);

	return is_tracing_prog_type(prog_type) ||
	       /* is_tracing_prog_type() for now doesn't cover non-iterator tracing progs. */
	       (prog_type == BPF_PROG_TYPE_TRACING &&
		env->prog->expected_attach_type != BPF_TRACE_ITER && !env->prog->sleepable);
}

static bool bpf_map_is_cgroup_storage(struct bpf_map *map)
{
	return (map->map_type == BPF_MAP_TYPE_CGROUP_STORAGE ||
		map->map_type == BPF_MAP_TYPE_PERCPU_CGROUP_STORAGE);
}

static int check_map_prog_compatibility(struct bpf_verifier_env *env,
					struct bpf_map *map,
					struct bpf_prog *prog)

{
	enum bpf_prog_type prog_type = resolve_prog_type(prog);

	if (btf_record_has_field(map->record, BPF_LIST_HEAD) ||
	    btf_record_has_field(map->record, BPF_RB_ROOT)) {
		if (is_tracing_prog_type(prog_type)) {
			verbose(env, "tracing progs cannot use bpf_{list_head,rb_root} yet\n");
			return -EINVAL;
		}
	}

	if (btf_record_has_field(map->record, BPF_SPIN_LOCK | BPF_RES_SPIN_LOCK)) {
		if (prog_type == BPF_PROG_TYPE_SOCKET_FILTER) {
			verbose(env, "socket filter progs cannot use bpf_spin_lock yet\n");
			return -EINVAL;
		}
	}

	if (btf_record_has_field(map->record, BPF_SPIN_LOCK)) {
		if (is_tracing_prog_type(prog_type)) {
			verbose(env, "tracing progs cannot use bpf_spin_lock yet\n");
			return -EINVAL;
		}
	}

	if ((bpf_prog_is_offloaded(prog->aux) || bpf_map_is_offloaded(map)) &&
	    !bpf_offload_prog_map_match(prog, map)) {
		verbose(env, "offload device mismatch between prog and map\n");
		return -EINVAL;
	}

	if (map->map_type == BPF_MAP_TYPE_STRUCT_OPS) {
		verbose(env, "bpf_struct_ops map cannot be used in prog\n");
		return -EINVAL;
	}

	/* the map can be for another entry, see check_map_func_compatibility() */
	if (prog->sleepable && !prog->aux->entry_cnt && !map_needs_no_rcu(map)) {
		verbose(env,
			"Sleepable programs can only use array, hash, ringbuf and local storage maps\n");
		return -EINVAL;
	}

	if (bpf_map_is_cgroup_storage(map) &&
	    bpf_cgroup_storage_assign(env->prog->aux, map)) {
		verbose(env, "only one cgroup storage of each type is allowed\n");
		return -EBUSY;
	}

	if (map->map_type == BPF_MAP_TYPE_ARENA) {
		if (env->prog->aux->arena) {
			verbose(env, "Only one arena per program\n");
			return -EBUSY;
		}
		if (!env->allow_ptr_leaks || !env->bpf_capable) {
			verbose(env, "CAP_BPF and CAP_PERFMON are required to use arena\n");
			return -EPERM;
		}
		if (!env->prog->jit_requested) {
			verbose(env, "JIT is required to use arena\n");
			return -EOPNOTSUPP;
		}
		if (!bpf_jit_supports_arena()) {
			verbose(env, "JIT doesn't support arena\n");
			return -EOPNOTSUPP;
		}
		env->prog->aux->arena = (void *)map;
		env->prog->jit_required = true;
		if (!bpf_arena_get_user_vm_start(env->prog->aux->arena)) {
			verbose(env, "arena's user address must be set via map_extra or mmap()\n");
			return -EINVAL;
		}
	}

	return 0;
}

/*
 * Keep track of whether the map is used by one program only. Such program may
 * store the addresses of its functions into the map when it's frozen, see
 * resolve_func_ptrs(), since nothing else relies on what the map has. After
 * that the map is not available to other programs.
 */
static int bpf_map_claim(struct bpf_verifier_env *env, struct bpf_map *map)
{
	unsigned long me = (unsigned long)env->prog->aux, old;

	for (;;) {
		old = READ_ONCE(map->user);
		if (old == me || old == BPF_MAP_USER_MANY)
			return 0;
		if (old & BPF_MAP_USER_PATCHED) {
			verbose(env, "map '%s' has addresses of functions of another program\n",
				map->name);
			return -EBUSY;
		}
		if (cmpxchg(&map->user, old, old ? BPF_MAP_USER_MANY : me) == old)
			return 0;
	}
}

/*
 * An exclusive map is bound to the digest of its program. The digest covers
 * the insns as they are verified, after the CO-RE relocations the kernel
 * applies, so it exists only once check_and_resolve_insns() has computed it,
 * and the maps are checked against it there, whether an insn referred to
 * them or a continuous fd_array bound them before.
 */
static int check_excl_maps(struct bpf_verifier_env *env)
{
	int i;

	for (i = 0; i < env->used_map_cnt; i++) {
		struct bpf_map *map = env->used_maps[i];

		/* the digest doesn't say which functions are main programs */
		if (map->excl_prog_sha && env->main_cnt > 1) {
			verbose(env, "programs with exclusive maps cannot have entries\n");
			return -EOPNOTSUPP;
		}
		if (map->excl_prog_sha &&
		    memcmp(map->excl_prog_sha, env->prog->digest, SHA256_DIGEST_SIZE)) {
			verbose(env, "program's hash doesn't match map's excl_prog_hash\n");
			return -EACCES;
		}
	}
	return 0;
}

/*
 * The program may use every map it referred to, see check_excl_maps(). Only now
 * does it leave a trace on them: it claims each as its user, see
 * bpf_map_claim(), and takes over its insn arrays. A program rejected before
 * this point, one that is not the owner of an exclusive map in particular,
 * leaves the maps as it found them. Nothing consults a claim before
 * resolve_func_ptrs() and the fixup passes, which run later.
 */
static int claim_used_maps(struct bpf_verifier_env *env)
{
	int i, err;

	for (i = 0; i < env->used_map_cnt; i++) {
		struct bpf_map *map = env->used_maps[i];

		err = bpf_map_claim(env, map);
		if (err)
			return err;

		if (map->map_type != BPF_MAP_TYPE_INSN_ARRAY)
			continue;
		if (!bpf_table_next(env->insn_array_maps, env->insn_array_map_cnt))
			return -ENOMEM;
		err = bpf_insn_array_init(map, env->prog);
		if (err) {
			verbose(env, "Failed to properly initialize insn array\n");
			return err;
		}
		env->insn_array_maps[env->insn_array_map_cnt++] = map;
		env->prog->jit_required = true;
	}
	return 0;
}

static int __add_used_map(struct bpf_verifier_env *env, struct bpf_map *map)
{
	struct bpf_map *inner = map->inner_map_meta ?: map;
	int i, err;

	/* check whether we recorded this map already */
	i = bpf_index_find(&env->used_index, (unsigned long)map);
	if (i >= 0)
		return i;

	if (env->signature &&
	    env->prog->aux->sig.verdict == BPF_SIG_VERIFIED) {
		verbose(env, "signed program cannot bind map '%s' not covered by the signature\n",
			map->name);
		return -EACCES;
	}

	err = check_map_prog_compatibility(env, map, env->prog);
	if (err)
		return err;

	if (!bpf_table_next(env->used_maps, env->used_map_cnt) ||
	    bpf_index_add(&env->used_index, (unsigned long)map, env->used_map_cnt))
		return -ENOMEM;
	env->max_key_size = max3(env->max_key_size, map->key_size, inner->key_size);
	env->max_value_size = max3(env->max_value_size, map->value_size, inner->value_size);

	if (bpf_prog_runs_sleepable(env->prog))
		atomic64_inc(&map->sleepable_refcnt);

	/* hold the map. If the program is rejected by verifier,
	 * the map will be released by release_maps() or it
	 * will be used by the valid program until it's unloaded
	 * and all maps are released in bpf_free_used_maps()
	 */
	bpf_map_inc(map);

	env->used_maps[env->used_map_cnt++] = map;

	return env->used_map_cnt - 1;
}

/* Add map behind fd to used maps list, if it's not already there, and return
 * its index.
 * Returns <0 on error, or >= 0 index, on success.
 */
static int add_used_map(struct bpf_verifier_env *env, int fd)
{
	struct bpf_map *map;
	CLASS(fd, f)(fd);

	map = __bpf_map_get(f);
	if (IS_ERR(map)) {
		verbose(env, "fd %d is not pointing to valid bpf_map\n", fd);
		return PTR_ERR(map);
	}

	return __add_used_map(env, map);
}

static int fd_array_get_map_idx_continuous(struct bpf_verifier_env *env, u32 idx)
{
	struct bpf_map *map;

	if (idx >= env->fd_array_cnt) {
		verbose(env, "fd_idx %u out of bounds, fd_array_cnt %u\n",
			idx, env->fd_array_cnt);
		return -EINVAL;
	}
	map = fd_slot_map(env->fd_array[idx]);
	if (!map) {
		verbose(env, "fd_idx %u is not a map\n", idx);
		return -EINVAL;
	}
	return __add_used_map(env, map);
}

static int fd_array_get_map_idx_sparse(struct bpf_verifier_env *env, u32 idx)
{
	int fd;

	if (copy_from_bpfptr_offset(&fd, env->fd_array_raw,
				    (size_t)idx * sizeof(fd), sizeof(fd)))
		return -EFAULT;
	return add_used_map(env, fd);
}

static int fd_array_get_map_idx(struct bpf_verifier_env *env, u32 idx)
{
	if (env->fd_array)
		return fd_array_get_map_idx_continuous(env, idx);
	if (env->signature) {
		verbose(env, "signed program must bind maps via a continuous fd_array (fd_array_cnt)\n");
		return -EACCES;
	}
	if (!bpfptr_is_null(env->fd_array_raw))
		return fd_array_get_map_idx_sparse(env, idx);

	verbose(env, "fd_idx without fd_array is invalid\n");
	return -EPROTO;
}

static bool is_valid_alu_variant(const struct bpf_insn *insn)
{
	switch (BPF_OP(insn->code)) {
	case BPF_MUL:
		return insn->off == 0 || bpf_insn_is_hmul(insn);
	case BPF_DIV:
	case BPF_MOD:
		/* off == 1 selects SDIV/SMOD. */
		return insn->off == 0 || insn->off == 1;
	default:
		return insn->off == 0;
	}
}

/* The interpreter supports uhmul and shmul. JITs opt in. */
static int check_hmul_jit(struct bpf_verifier_env *env)
{
	if (bpf_prog_is_offloaded(env->prog->aux) ||
	    (env->prog->jit_requested && !bpf_jit_supports_hmul())) {
		verbose(env, "JIT doesn't support uhmul and shmul\n");
		return -EOPNOTSUPP;
	}
	return 0;
}

static int check_alu_fields(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	u8 class = BPF_CLASS(insn->code);
	u8 opcode = BPF_OP(insn->code);

	switch (opcode) {
	case BPF_NEG:
		if (BPF_SRC(insn->code) != BPF_K || insn->src_reg != BPF_REG_0 ||
		    insn->off != 0 || insn->imm != 0) {
			verbose(env, "BPF_NEG uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_END:
		if (insn->src_reg != BPF_REG_0 || insn->off != 0 ||
		    (insn->imm != 16 && insn->imm != 32 && insn->imm != 64) ||
		    (class == BPF_ALU64 && BPF_SRC(insn->code) != BPF_TO_LE)) {
			verbose(env, "BPF_END uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_MOV:
		if (BPF_SRC(insn->code) == BPF_X) {
			if (class == BPF_ALU) {
				if ((insn->off != 0 && insn->off != 8 && insn->off != 16) ||
				    insn->imm) {
					verbose(env, "BPF_MOV uses reserved fields\n");
					return -EINVAL;
				}
			} else if (insn->off == BPF_ADDR_SPACE_CAST) {
				if (insn->imm != 1 && insn->imm != 1u << 16) {
					verbose(env, "addr_space_cast insn can only convert between address space 1 and 0\n");
					return -EINVAL;
				}
			} else if ((insn->off != 0 && insn->off != 8 &&
				    insn->off != 16 && insn->off != 32) || insn->imm) {
				verbose(env, "BPF_MOV uses reserved fields\n");
				return -EINVAL;
			}
		} else if (insn->src_reg != BPF_REG_0 || insn->off != 0) {
			verbose(env, "BPF_MOV uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_ADD:
	case BPF_SUB:
	case BPF_AND:
	case BPF_OR:
	case BPF_XOR:
	case BPF_LSH:
	case BPF_RSH:
	case BPF_ARSH:
	case BPF_MUL:
	case BPF_DIV:
	case BPF_MOD:
		if (!is_valid_alu_variant(insn) ||
		    (BPF_SRC(insn->code) == BPF_X && insn->imm != 0) ||
		    (BPF_SRC(insn->code) == BPF_K && insn->src_reg != BPF_REG_0)) {
			verbose(env, "BPF_ALU uses reserved fields\n");
			return -EINVAL;
		}
		if (bpf_insn_is_hmul(insn))
			return check_hmul_jit(env);
		return 0;
	default:
		verbose(env, "invalid BPF_ALU opcode %x\n", opcode);
		return -EINVAL;
	}
}

static int check_jmp_fields(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	u8 class = BPF_CLASS(insn->code);
	u8 opcode = BPF_OP(insn->code);

	switch (opcode) {
	case BPF_CALL:
		if (bpf_is_callx(insn)) {
			/* callx dst_reg */
			if (insn->src_reg != BPF_REG_0 || insn->imm != 0 || insn->off != 0) {
				verbose(env, "BPF_CALL|BPF_X uses reserved fields\n");
				return -EINVAL;
			}
			return 0;
		}
		if (BPF_SRC(insn->code) != BPF_K ||
		    (insn->src_reg != BPF_PSEUDO_KFUNC_CALL && insn->off != 0) ||
		    (insn->src_reg != BPF_REG_0 && insn->src_reg != BPF_PSEUDO_CALL &&
		     insn->src_reg != BPF_PSEUDO_KFUNC_CALL) ||
		    insn->dst_reg != BPF_REG_0 || class == BPF_JMP32) {
			verbose(env, "BPF_CALL uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_JA:
		if (BPF_SRC(insn->code) == BPF_X) {
			if (insn->src_reg != BPF_REG_0 || insn->imm != 0 || insn->off != 0) {
				verbose(env, "BPF_JA|BPF_X uses reserved fields\n");
				return -EINVAL;
			}
		} else if (insn->src_reg != BPF_REG_0 || insn->dst_reg != BPF_REG_0 ||
			   (class == BPF_JMP && insn->imm != 0) ||
			   (class == BPF_JMP32 && insn->off != 0)) {
			verbose(env, "BPF_JA uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_EXIT:
		/* Only the verifier emits cancel_exit, see BPF_CANCEL_EXIT. */
		if (BPF_SRC(insn->code) != BPF_K || insn->imm != 0 ||
		    insn->src_reg > BPF_UNWIND_EXIT || insn->dst_reg != BPF_REG_0 ||
		    class == BPF_JMP32) {
			verbose(env, "BPF_EXIT uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_JCOND:
		/* The same for cancel_goto and for the form of unwind_goto with a 32 bit offset. */
		if (insn->code != (BPF_JMP | BPF_JCOND) || insn->src_reg > BPF_UNWIND_GOTO ||
		    insn->dst_reg || insn->imm) {
			verbose(env, "invalid may_goto imm %d\n", insn->imm);
			return -EINVAL;
		}
		return 0;
	default:
		if (BPF_SRC(insn->code) == BPF_X) {
			if (insn->imm != 0) {
				verbose(env, "BPF_JMP/JMP32 uses reserved fields\n");
				return -EINVAL;
			}
		} else if (insn->src_reg != BPF_REG_0) {
			verbose(env, "BPF_JMP/JMP32 uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	}
}

static int check_insn_fields(struct bpf_verifier_env *env, struct bpf_insn *insn)
{
	switch (BPF_CLASS(insn->code)) {
	case BPF_ALU:
	case BPF_ALU64:
		return check_alu_fields(env, insn);
	case BPF_LDX:
		if ((BPF_MODE(insn->code) != BPF_MEM && BPF_MODE(insn->code) != BPF_MEMSX) ||
		    insn->imm != 0) {
			verbose(env, "BPF_LDX uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_STX:
		if (BPF_MODE(insn->code) == BPF_ATOMIC)
			return 0;
		if (BPF_MODE(insn->code) != BPF_MEM || insn->imm != 0) {
			verbose(env, "BPF_STX uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_ST:
		if (BPF_MODE(insn->code) != BPF_MEM || insn->src_reg != BPF_REG_0) {
			verbose(env, "BPF_ST uses reserved fields\n");
			return -EINVAL;
		}
		return 0;
	case BPF_JMP:
	case BPF_JMP32:
		return check_jmp_fields(env, insn);
	case BPF_LD: {
		u8 mode = BPF_MODE(insn->code);

		if (mode == BPF_ABS || mode == BPF_IND) {
			if (insn->dst_reg != BPF_REG_0 || insn->off != 0 ||
			    BPF_SIZE(insn->code) == BPF_DW ||
			    (mode == BPF_ABS && insn->src_reg != BPF_REG_0)) {
				verbose(env, "BPF_LD_[ABS|IND] uses reserved fields\n");
				return -EINVAL;
			}
		} else if (mode != BPF_IMM) {
			verbose(env, "invalid BPF_LD mode\n");
			return -EINVAL;
		}
		return 0;
	}
	default:
		verbose(env, "unknown insn class %d\n", BPF_CLASS(insn->code));
		return -EINVAL;
	}
}

static bool jumps_to_arena_sp_adj(struct bpf_insn *insn)
{
	u8 class = BPF_CLASS(insn->code), op = BPF_OP(insn->code);

	if (class != BPF_JMP && class != BPF_JMP32)
		return false;
	if (op == BPF_CALL || op == BPF_EXIT || insn->code == (BPF_JMP | BPF_JA | BPF_X))
		return false;
	return is_arena_sp_adj(insn + bpf_jmp_offset(insn) + 1);
}

/*
 * Find the insns with BPF_REG_ARENA_SP. The sizes of the frames are in the text
 * of the program.
 */
static int check_arena_stack(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int i;

	for (i = 0; i < env->prog->len; i++, insn++) {
		if (i == (sub + 1)->start)
			sub++;
		/* it would be executed again */
		if (jumps_to_arena_sp_adj(insn)) {
			verbose(env, "jump to the insn that changes R%d\n", BPF_REG_ARENA_SP);
			return -EINVAL;
		}
		if (!is_arena_sp_insn(insn))
			continue;
		sub->uses_arena_sp = true;
		env->uses_arena_sp = true;
		if (!is_arena_sp_adj(insn))
			continue;
		if (i != sub->start) {
			verbose(env, "R%d can be changed by the first insn of a function only\n",
				BPF_REG_ARENA_SP);
			return -EINVAL;
		}
		if (insn->imm <= 0 || insn->imm % 16 || insn->imm > BPF_ARENA_STACK_MAX) {
			verbose(env, "invalid size of the frame in the stack in arena %d\n",
				insn->imm);
			return -EINVAL;
		}
		sub->arena_stack_depth = insn->imm;
	}
	if (!env->uses_arena_sp)
		return 0;

	if (!env->prog->aux->arena) {
		verbose(env, "R%d can only be used in a program that has an associated arena\n",
			BPF_REG_ARENA_SP);
		return -EINVAL;
	}
	if (!bpf_jit_supports_arena_stack() || !bpf_jit_supports_percpu_insn() ||
	    bpf_prog_is_offloaded(env->prog->aux)) {
		verbose(env, "JIT doesn't support R%d\n", BPF_REG_ARENA_SP);
		return -EOPNOTSUPP;
	}
	/* bpf_insert_arena_stack() relies on r2-r5 being free when the program starts */
	if (env->prog->type == BPF_PROG_TYPE_EXT) {
		verbose(env, "R%d is not supported in extension programs\n", BPF_REG_ARENA_SP);
		return -EINVAL;
	}
	/*
	 * It ends the function when the offset is out of the packet. bpf_do_misc_fixups()
	 * emits that exit, after bpf_insert_arena_stack(): the frame wouldn't be dropped
	 * and the stack wouldn't be returned.
	 */
	for (i = 0; i < env->subprog_cnt; i++) {
		if (!env->subprog_info[i].has_ld_abs)
			continue;
		verbose(env, "BPF_LD_[ABS|IND] is not allowed in programs that use R%d\n",
			BPF_REG_ARENA_SP);
		return -EINVAL;
	}
	return bpf_arena_stack_init(env->prog->aux->arena);
}

/*
 * Check that insns are sane and rewrite pseudo imm in ld_imm64 instructions:
 *
 * 1. if it accesses map FD, replace it with actual map pointer.
 * 2. if it accesses btf_id of a VAR, replace it with pointer to the var.
 *
 * NOTE: btf_vmlinux is required for converting pseudo btf_id.
 */
static int check_and_resolve_insns(struct bpf_verifier_env *env)
{
	struct bpf_insn *insn = env->prog->insnsi;
	int insn_cnt = env->prog->len;
	int i, err;

	err = bpf_prog_calc_tag(env->prog);
	if (err)
		return err;

	for (i = 0; i < insn_cnt; i++, insn++) {
		if (insn->dst_reg >= MAX_BPF_REG &&
		    !is_stack_arg_st(insn) && !is_stack_arg_stx(insn) &&
		    !is_arena_sp_adj(insn) && !is_arena_sp_st(insn)) {
			verbose(env, "R%d is invalid\n", insn->dst_reg);
			return -EINVAL;
		}
		if (insn->src_reg >= MAX_BPF_REG && !is_stack_arg_ldx(insn) &&
		    !is_arena_sp_mov(insn) && !is_arena_sp_ldx(insn)) {
			verbose(env, "R%d is invalid\n", insn->src_reg);
			return -EINVAL;
		}
		if (insn[0].code == (BPF_LD | BPF_IMM | BPF_DW)) {
			struct bpf_insn_aux_data *aux;
			struct bpf_map *map;
			int map_idx;
			u64 addr;

			if (i == insn_cnt - 1 || insn[1].code != 0 ||
			    insn[1].dst_reg != 0 || insn[1].src_reg != 0 ||
			    insn[1].off != 0) {
				verbose(env, "invalid bpf_ld_imm64 insn\n");
				return -EINVAL;
			}

			if (insn[0].off != 0) {
				verbose(env, "BPF_LD_IMM64 uses reserved fields\n");
				return -EINVAL;
			}

			if (insn[0].src_reg == 0)
				/* valid generic load 64-bit imm */
				goto next_insn;

			if (insn[0].src_reg == BPF_PSEUDO_BTF_ID) {
				aux = &env->insn_aux_data[i];
				err = check_pseudo_btf_id(env, insn, aux);
				if (err)
					return err;
				goto next_insn;
			}

			if (insn[0].src_reg == BPF_PSEUDO_FUNC) {
				aux = &env->insn_aux_data[i];
				aux->ptr_type = PTR_TO_FUNC;
				goto next_insn;
			}

			/* In final convert_pseudo_ld_imm64() step, this is
			 * converted into regular 64-bit imm load insn.
			 */
			switch (insn[0].src_reg) {
			case BPF_PSEUDO_MAP_VALUE:
			case BPF_PSEUDO_MAP_IDX_VALUE:
				break;
			case BPF_PSEUDO_MAP_FD:
			case BPF_PSEUDO_MAP_IDX:
				if (insn[1].imm == 0)
					break;
				fallthrough;
			default:
				verbose(env, "unrecognized bpf_ld_imm64 insn\n");
				return -EINVAL;
			}

			switch (insn[0].src_reg) {
			case BPF_PSEUDO_MAP_IDX_VALUE:
			case BPF_PSEUDO_MAP_IDX:
				map_idx = fd_array_get_map_idx(env, insn[0].imm);
				break;
			default:
				if (env->signature) {
					verbose(env, "signed program cannot reference a map by fd, only via fd_array index\n");
					return -EINVAL;
				}
				map_idx = add_used_map(env, insn[0].imm);
				break;
			}

			if (map_idx < 0)
				return map_idx;
			map = env->used_maps[map_idx];

			aux = &env->insn_aux_data[i];
			aux->map_index = map_idx;

			if (insn[0].src_reg == BPF_PSEUDO_MAP_FD ||
			    insn[0].src_reg == BPF_PSEUDO_MAP_IDX) {
				addr = (unsigned long)map;
			} else {
				u32 off = insn[1].imm;

				if (!map->ops->map_direct_value_addr) {
					verbose(env, "no direct value access support for this map type\n");
					return -EINVAL;
				}

				err = map->ops->map_direct_value_addr(map, &addr, off);
				if (err) {
					verbose(env, "invalid access to map value pointer, value_size=%u off=%u\n",
						map->value_size, off);
					return err;
				}

				aux->map_off = off;
				addr += off;
			}

			insn[0].imm = (u32)addr;
			insn[1].imm = addr >> 32;

next_insn:
			insn++;
			i++;
			continue;
		}

		/* Basic sanity check before we invest more work here. */
		if (!bpf_opcode_in_insntable(insn->code)) {
			verbose(env, "unknown opcode %02x\n", insn->code);
			return -EINVAL;
		}

		err = check_insn_fields(env, insn);
		if (err)
			return err;
	}

	/* now all pseudo BPF_LD_IMM64 instructions load valid
	 * 'struct bpf_map *' into a register instead of user map_fd.
	 * These pointers will be used later by verifier to validate map access.
	 */
	err = check_excl_maps(env);
	if (err)
		return err;
	return claim_used_maps(env);
}

static int add_func_ptr(struct bpf_verifier_env *env, struct bpf_map *map, u32 map_off,
			u32 xlated_off)
{
	if (!bpf_table_next(env->func_ptrs, env->func_ptr_cnt))
		return -ENOMEM;
	env->func_ptrs[env->func_ptr_cnt++] = (struct bpf_func_ptr){
		.map = map,
		.map_off = map_off,
		.orig_off = xlated_off,
		.xlated_off = xlated_off,
	};
	return 0;
}

static int cmp_maps(const void *a, const void *b)
{
	return cmp_int(*(const unsigned long *)a, *(const unsigned long *)b);
}

/*
 * Compilers put pointers to functions into read-only data: tables of functions,
 * structures of operations, vtables, where they are mixed with other data.
 * The loader stores such data in a frozen read-only array map and resolves
 * a pointer to a static function to the offset in bytes of its first
 * instruction in the program: the address of the function in the program.
 *
 * Find 64-bit values that look like that in the maps of a program that uses
 * callx. It's a guess. When the value is not a pointer, the program either
 * fails to load, because it does with a pointer what can be done with
 * a number only, or it sees the address of a function instead of the number.
 * It's known before the control flow graph of the program is built and the main
 * verification pass begins which functions may be called via callx.
 *
 * When the program is jitted the offsets are replaced with the addresses of
 * the functions in the map itself, see jit_subprogs(). Hence the program has to
 * be the only user of the map, see bpf_map_claim(): nothing else may rely on
 * what the map had.
 *
 * The program reads the addresses of its functions from there like any other
 * data, so it has to be allowed to leak pointers.
 *
 * Not with entries: a number of one main program can match a function of another one.
 */
static int resolve_func_ptrs(struct bpf_verifier_env *env)
{
	struct bpf_map *map, **maps __free(kvfree) = NULL;
	int insn_cnt = env->prog->len;
	int i, err, subprog;
	u64 addr, val;
	u32 off;

	if (!env->has_callx || !env->allow_ptr_leaks || !env->used_map_cnt || env->main_cnt > 1)
		return 0;

	/* with the maps in order the pointers are in order */
	maps = kvmalloc_objs(*maps, env->used_map_cnt, BPF_VERIFIER_GFP);
	if (!maps)
		return -ENOMEM;
	memcpy(maps, env->used_maps, env->used_map_cnt * sizeof(*maps));
	sort(maps, env->used_map_cnt, sizeof(*maps), cmp_maps, NULL);

	for (i = 0; i < env->used_map_cnt; i++) {
		map = maps[i];
		/* coincidences in maps that are shared with other programs don't matter */
		if (READ_ONCE(map->user) != (unsigned long)env->prog->aux)
			continue;
		if (map->map_type != BPF_MAP_TYPE_ARRAY || map->max_entries != 1 ||
		    !bpf_map_is_rdonly(map) || !map->ops->map_direct_value_addr ||
		    !IS_ERR_OR_NULL(map->record))
			continue;
		if (map->ops->map_direct_value_addr(map, &addr, 0))
			continue;

		for (off = 0; off + sizeof(u64) <= map->value_size; off += sizeof(u64)) {
			if (bpf_must_abort())
				return -EINTR;
			val = *(u64 *)(unsigned long)(addr + off);
			if (!val || val % sizeof(struct bpf_insn) ||
			    val / sizeof(struct bpf_insn) >= insn_cnt)
				continue;
			subprog = bpf_find_subprog(env, val / sizeof(struct bpf_insn));
			if (subprog <= 0 || bpf_subprog_is_global(env, subprog))
				continue;
			err = add_func_ptr(env, map, off, val / sizeof(struct bpf_insn));
			if (err)
				return err;
		}
	}
	return 0;
}

/* drop refcnt of maps used by the rejected program */
static void release_maps(struct bpf_verifier_env *env)
{
	__bpf_free_used_maps(env->prog->aux, env->used_maps,
			     env->used_map_cnt);
	kvfree(env->used_maps);
}

/* drop refcnt of maps used by the rejected program */
static void release_btfs(struct bpf_verifier_env *env)
{
	__bpf_free_used_btfs(env->used_btfs, env->used_btf_cnt);
	kvfree(env->used_btfs);
}

/* convert pseudo BPF_LD_IMM64 into generic BPF_LD_IMM64 */
static void convert_pseudo_ld_imm64(struct bpf_verifier_env *env)
{
	struct bpf_insn *insn = env->prog->insnsi;
	int insn_cnt = env->prog->len;
	int i;

	for (i = 0; i < insn_cnt; i++, insn++) {
		if (insn->code != (BPF_LD | BPF_IMM | BPF_DW))
			continue;
		if (insn->src_reg == BPF_PSEUDO_FUNC)
			continue;
		insn->src_reg = 0;
	}
}

static void release_insn_arrays(struct bpf_verifier_env *env)
{
	int i;

	for (i = 0; i < env->insn_array_map_cnt; i++)
		bpf_insn_array_release(env->insn_array_maps[i]);
}

/* The verifier does more data flow analysis than llvm and will not
 * explore branches that are dead at run time. Malicious programs can
 * have dead code too. Therefore replace all dead at-run-time code
 * with 'ja -1'.
 *
 * Just nops are not optimal, e.g. if they would sit at the end of the
 * program and through another bug we would manage to jump there, then
 * we'd execute beyond program memory otherwise. Returning exception
 * code also wouldn't work since we can have subprogs where the dead
 * code could be located.
 */
static void sanitize_dead_code(struct bpf_verifier_env *env)
{
	struct bpf_insn_aux_data *aux_data = env->insn_aux_data;
	struct bpf_insn trap = BPF_JMP_IMM(BPF_JA, 0, 0, -1);
	struct bpf_insn *insn = env->prog->insnsi;
	const int insn_cnt = env->prog->len;
	int i;

	for (i = 0; i < insn_cnt; i++) {
		if (aux_data[i].seen)
			continue;
		memcpy(insn + i, &trap, sizeof(trap));
		aux_data[i].zext_dst = false;
	}
}

static void free_states(struct bpf_verifier_env *env)
{
	bpf_free_verifier_state(env, env->cur_state, true);
	env->cur_state = NULL;
	free_pushed_states(env);
	bpf_flow_reset(env);
}

/* A multiple of the shortest path. It doubles with each pass. A function gets half. */
static u64 func_failing_path_budget(struct bpf_verifier_env *env)
{
	u64 hops = (bpf_failing_path_hops(env, env->cur_state) + 1ULL) * BPF_COST_STATE;

	env->failing_path_budget = min(hops << env->failing_path_budget_shift,
				       env->failing_path_budget);
	return env->failing_path_budget / 2;
}

/*
 * The arguments of a main prog that is called without a trampoline. Their types are
 * those of loads from the ctx that a trampoline would make of them.
 */
static int init_main_args(struct bpf_verifier_env *env, struct bpf_func_state *state)
{
	const struct btf_func_model *m = bpf_prog_args(env->prog);
	u32 arg, n, size, slot = 0;
	struct bpf_reg_state *reg;
	int err;

	n = bpf_in_stack_arg_cnt(subprog_info(env, state->subprogno));
	err = grow_stack_arg_slots(env, state, n);
	if (err)
		return err;
	for (arg = 0; arg < m->nr_args; arg++) {
		size = m->arg_size[arg];
		for (n = btf_func_model_arg_slots(m, arg); n; n--, slot++) {
			struct bpf_insn_access_aux info = { .reg_type = SCALAR_VALUE };

			if (slot >= MAX_BPF_FUNC_REG_ARGS + state->out_stack_arg_cnt ||
			    !env->ops->is_valid_access(slot * BPF_REG_SIZE, BPF_REG_SIZE, BPF_READ,
						       env->prog, &info))
				continue;
			reg = get_func_arg_reg(state, state->regs, slot);
			mark_ctx_reg(env, reg, &info);
			/* See fix_main_arg() */
			if (size >= sizeof(u32))
				continue;
			if (m->arg_flags[arg] & BTF_FMODEL_SIGNED_ARG)
				reg_set_srange64(reg, -BIT(size * 8 - 1), BIT(size * 8 - 1) - 1);
			else
				reg_set_urange64(reg, 0, BIT(size * 8) - 1);
			reg_bounds_sync(reg);
		}
	}
	return 0;
}

static int do_check_common(struct bpf_verifier_env *env, int subprog,
			   enum bpf_func_context context)
{
	bool pop_log = !(env->log.level & BPF_LOG_LEVEL2);
	struct bpf_subprog_info *sub = subprog_info(env, subprog);
	struct bpf_prog_aux *aux = env->prog->aux;
	struct bpf_verifier_state *state;
	struct bpf_reg_state *regs;
	u32 old_insns_total = sub->insns_total;
	u32 insn_processed = env->insn_processed;
	int ret, i;

	env->prev_linfo = NULL;
	env->check_cnt++;

	state = kzalloc_obj(struct bpf_verifier_state, BPF_VERIFIER_GFP);
	if (!state)
		return -ENOMEM;
	state->curframe = 0;
	state->speculative = false;
	state->in_sleepable = context == BPF_FUNC_CTX_SLEEPABLE;
	env->no_rcu_read_lock = context == BPF_FUNC_CTX_NO_RCU_LOCK;
	state->frame[0] = kzalloc_obj(struct bpf_func_state, BPF_VERIFIER_GFP);
	if (!state->frame[0]) {
		kfree(state);
		return -ENOMEM;
	}
	env->cur_state = state;
	init_func_state(env, state->frame[0],
			BPF_MAIN_FUNC /* callsite */,
			0 /* frameno */,
			subprog);
	enter_empty_handed(env, subprog);
	state->last_insn_idx = -1;

	regs = state->frame[state->curframe]->regs;
	if (!sub->main || env->prog->type == BPF_PROG_TYPE_EXT) {
		const char *sub_name = bpf_subprog_name(env, subprog);
		struct bpf_subprog_arg_info *arg;
		struct bpf_reg_state *reg;

		if (env->log.level & BPF_LOG_LEVEL)
			verbose(env, "Validating %s() func#%d...\n", sub_name, subprog);
		ret = btf_prepare_func_args(env, subprog);
		if (ret)
			goto out;

		if (subprog_is_exc_cb(env, subprog)) {
			state->frame[0]->in_exception_callback_fn = true;

			/*
			 * Global functions are scalar or void, make sure
			 * we return a scalar.
			 */
			if (subprog_returns_void(env, subprog)) {
				verbose(env, "exception cb cannot return void\n");
				ret = -EINVAL;
				goto out;
			}

			/* Also ensure the callback only has a single scalar argument. */
			if (sub->arg_slot_cnt != 1 || sub->args[0].arg_type != ARG_SCALAR) {
				verbose(env, "exception cb only supports single integer argument\n");
				ret = -EINVAL;
				goto out;
			}
		}
		for (i = BPF_REG_1;
		     i <= min_t(u32, sub->arg_slot_cnt, MAX_BPF_FUNC_REG_ARGS); i++) {
			arg = &sub->args[i - BPF_REG_1];
			reg = &regs[i];

			if (arg->arg_type == ARG_PTR_TO_CTX) {
				reg->type = PTR_TO_CTX;
				mark_reg_known_zero(env, regs, i);
			} else if (arg->arg_type == ARG_SCALAR) {
				reg->type = SCALAR_VALUE;
				mark_reg_unknown(env, regs, i);
			} else if (arg->arg_type == ARG_PTR_TO_DYNPTR) {
				/*
				 * The callers may hand in a dynptr of any type.
				 * Take it for that of an skb, so that a write
				 * through it and its slices are treated with care.
				 */
				__mark_dynptr_reg(reg, BPF_DYNPTR_TYPE_SKB, true,
						  bpf_new_id(env), 0);
			} else if (base_type(arg->arg_type) == ARG_PTR_TO_MEM) {
				reg->type = PTR_TO_MEM;
				reg->type |= arg->arg_type &
					     (PTR_MAYBE_NULL | PTR_UNTRUSTED | MEM_RDONLY);
				mark_reg_known_zero(env, regs, i);
				reg->mem_size = arg->mem_size;
				if (arg->arg_type & PTR_MAYBE_NULL)
					reg->id = bpf_new_id(env);
			} else if (base_type(arg->arg_type) == ARG_PTR_TO_BTF_ID) {
				reg->type = PTR_TO_BTF_ID;
				if (arg->arg_type & PTR_MAYBE_NULL)
					reg->type |= PTR_MAYBE_NULL;
				if (arg->arg_type & PTR_UNTRUSTED)
					reg->type |= PTR_UNTRUSTED;
				if (arg->arg_type & PTR_TRUSTED)
					reg->type |= PTR_TRUSTED;
				mark_reg_known_zero(env, regs, i);
				reg->btf = bpf_get_btf_vmlinux(); /* can't fail at this point */
				reg->btf_id = arg->btf_id;
				reg->id = bpf_new_id(env);
			} else if (base_type(arg->arg_type) == ARG_PTR_TO_ARENA) {
				/* caller can pass either PTR_TO_ARENA or SCALAR */
				mark_reg_unknown(env, regs, i);
			} else {
				verifier_bug(env, "unhandled arg#%d type %d",
					     i - BPF_REG_1 + 1, arg->arg_type);
				ret = -EFAULT;
				goto out;
			}
		}
		if (env->prog->type == BPF_PROG_TYPE_EXT &&
		    sub->arg_slot_cnt > MAX_BPF_FUNC_REG_ARGS) {
			verbose(env, "freplace programs with >%d args not supported yet\n",
				MAX_BPF_FUNC_REG_ARGS);
			ret = -EINVAL;
			goto out;
		}
	} else {
		/* if main BPF program has associated BTF info, validate that
		 * it's matching expected signature, and otherwise mark BTF
		 * info for main program as unreliable
		 */
		if (subprog && (env->log.level & BPF_LOG_LEVEL))
			verbose(env, "Validating entry %s() func#%d...\n", sub->name, subprog);
		if (aux->func_info_aux && bpf_prog_has_args(env->prog))
			aux->func_info_aux[subprog].unreliable = true;
		if (aux->func_info_aux && !aux->func_info_aux[subprog].unreliable) {
			ret = btf_prepare_func_args(env, subprog);
			if (ret || sub->arg_slot_cnt != 1 ||
			    sub->args[0].arg_type != ARG_PTR_TO_CTX) {
				aux->func_info_aux[subprog].unreliable = true;
				sub->arg_slot_cnt = 1;
			}
		}

		if (!bpf_prog_has_args(env->prog)) {
			/* 1st arg to a function */
			regs[BPF_REG_1].type = PTR_TO_CTX;
			mark_reg_known_zero(env, regs, BPF_REG_1);
		}
	}

	/* Acquire references for struct_ops program arguments tagged with "__ref" */
	if (sub->main && env->prog->type == BPF_PROG_TYPE_STRUCT_OPS) {
		for (i = 0; i < aux->ctx_arg_info_size; i++) {
			ret = aux->ctx_arg_info[i].refcounted ? acquire_reference(env, 0, 0) : 0;
			if (ret < 0)
				goto out;

			aux->ctx_arg_info[i].ref_arg = ret ? i + 1 : 0;
			if (ret) {
				state->refs[state->acquired_refs - 1].ctx_arg = i + 1;
				/* No insn acquires a __ref argument: no store fills a slot. */
				bpf_pad_no_slots(env, BPF_PAD_GROUP_REFS);
			}
		}
	}

	if (sub->main && bpf_prog_has_args(env->prog)) {
		ret = init_main_args(env, state->frame[0]);
		if (ret)
			goto out;
	}

	state->insn_idx = sub->start;
	if (env->path_sensitive)
		env->failing_path_max_cost = env->cost + func_failing_path_budget(env);
	ret = do_check(env);
out:
	if (ret && !env->err)
		note_error(env, ret);
	account_current_path(env);
	if (!ret && pop_log)
		bpf_vlog_reset(&env->log, 0);
	bpf_diag_event_log_restore(env, 0);
	free_states(env);

	/*
	 * The override is needed to account for async subprograms, which
	 * are verified with their own set of stack frames and thus are
	 * not accounted as callees by account_current_path().
	 * Accumulate their total counts as total counts of the main or
	 * global subprog hosting the async call.
	 * Start from the saved total of earlier contexts: adding to the current
	 * total would count the synchronous paths of this check twice.
	 */
	sub->insns_total = old_insns_total + (env->insn_processed - insn_processed);
	return ret;
}

/* Lazily verify all global functions based on their BTF, if they are called
 * from main BPF program or any of subprograms transitively.
 * BPF global subprogs called from dead code are not validated.
 * All callable global functions must pass verification.
 * Otherwise the whole program is rejected.
 * Consider:
 * int bar(int);
 * int foo(int f)
 * {
 *    return bar(f);
 * }
 * int bar(int b)
 * {
 *    ...
 * }
 * foo() will be verified first for R1=any_scalar_value. During verification it
 * will be assumed that bar() already verified successfully and call to bar()
 * from foo() will be checked for type match only. Later bar() will be verified
 * independently to check that it's safe for R1=any_scalar_value.
 */
static int do_check_subprogs(struct bpf_verifier_env *env)
{
	struct bpf_prog_aux *aux = env->prog->aux;
	struct bpf_func_info_aux *sub_aux;
	int context, i, ret, new_cnt;

	if (!aux->func_info)
		return 0;

	/*
	 * A landing pad of the main program calls the exception callback after its
	 * releases, so the callback runs in the context of the main program. It is
	 * presumed to be always called.
	 */
	if (env->exception_callback_subprog) {
		sub_aux = subprog_aux(env, env->exception_callback_subprog);
		sub_aux->called[env->prog->sleepable] = true;
	}

again:
	new_cnt = 0;
	for (i = 1; i < env->subprog_cnt; i++) {
		if (!bpf_subprog_is_global(env, i))
			continue;

		sub_aux = subprog_aux(env, i);
		for (context = 0; context < ARRAY_SIZE(sub_aux->called); context++) {
			if (sub_aux->called[context] == sub_aux->verified[context])
				continue;

			env->insn_idx = env->subprog_info[i].start;
			WARN_ON_ONCE(env->insn_idx == 0);
			ret = do_check_common(env, i, context);
			if (ret)
				return ret;
			if (env->log.level & BPF_LOG_LEVEL)
				verbose(env, "Func#%d ('%s') is safe for any args "
					"that match its prototype\n",
					i, bpf_subprog_name(env, i));

			sub_aux->verified[context] = sub_aux->called[context];
			new_cnt++;
		}
	}

	/*
	 * We can't loop forever as each pass verifies at least one new context,
	 * and there are only three contexts per global subprog.
	 */
	if (new_cnt)
		goto again;

	return 0;
}

static int do_check_main(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = &env->subprog_info[env->mains[env->pass_main].subprog];
	struct bpf_prog_aux *aux = env->prog->aux;
	int ret;

	enter_main(env, env->pass_main);
	env->mains[env->pass_main].cancelled_retval = bpf_cancelled_retval(env);
	env->insn_idx = sub->start;
	ret = do_check_common(env, sub - env->subprog_info, env->prog->sleepable) ?:
	      do_check_subprogs(env);
	enter_main(env, 0);
	if (env->main_cnt > 1) {
		/* these come from insns that have the ctx */
		swap(sub->max_ctx_offset, aux->max_ctx_offset);
		swap(sub->max_tp_access, aux->max_tp_access);
	}
	if (!ret)
		aux->stack_depth = env->subprog_info[0].stack_depth;
	return ret;
}

/* What a pass writes outside of the states */
struct bpf_snapshot {
	struct bpf_env_per_pass env;
	struct bpf_prog_aux aux;
	struct bpf_insn_fixups *insns;
	struct bpf_pads_moved *pads;	/* both: per insn of the pass */
	struct bpf_subprog_info *subprogs;
	struct bpf_func_info_aux *funcs;
	size_t bytes;
	struct bpf_prog prog;
};

static void copy_snapshot(struct bpf_verifier_env *env, struct bpf_snapshot *snapshot, bool save)
{
	bool has_callchain_buf = env->prog->has_callchain_buf;
	struct bpf_prog_aux *aux = env->prog->aux;
	struct bpf_insn_fixups *insns = snapshot->insns;
	struct bpf_subprog_info *sub;
	int i;

#define COPY(kept, live)	(save ? ((kept) = (live)) : ((live) = (kept)))
#define COPY_AUX(field)		COPY(snapshot->aux.field, aux->field)
	COPY(snapshot->env, env->per_pass);
	COPY(snapshot->prog, *env->prog);
	/* it is taken once */
	env->prog->has_callchain_buf = has_callchain_buf;
	COPY_AUX(max_ctx_offset);
	COPY_AUX(max_pkt_offset);
	COPY_AUX(max_tp_access);
	COPY_AUX(max_rdonly_access);
	COPY_AUX(max_rdwr_access);
	COPY_AUX(min_rdwr_write);
	COPY_AUX(max_rdwr_write);
	COPY_AUX(stack_depth);
	COPY_AUX(tail_call_reachable);
	COPY_AUX(jits_use_priv_stack);
	COPY_AUX(kprobe_write_ctx);
	bpf_for_each_pass_insn(env, i)
		COPY(*insns++, env->insn_aux_data[i].fixups);
	bpf_pads_move(env, snapshot->pads, save);
	for (i = 0, sub = env->subprog_info; i < env->subprog_cnt; i++, sub++) {
		/* the sum over all passes */
		snapshot->subprogs[i].insns_total = sub->insns_total;
		snapshot->subprogs[i].insns_self = sub->insns_self;
		COPY(snapshot->subprogs[i], *sub);
	}
	for (i = 0; aux->func_info_aux && i < aux->func_info_cnt; i++)
		COPY(snapshot->funcs[i], aux->func_info_aux[i]);
#undef COPY_AUX
#undef COPY
	bpf_add_cost(env, max(env->pass_len, env->subprog_cnt), BPF_COST_XREG);
}

static struct bpf_snapshot *save_snapshot(struct bpf_verifier_env *env,
					  struct bpf_snapshot *snapshot)
{
	size_t insns = array_size(env->pass_len, sizeof(*snapshot->insns));
	size_t pads = array_size(env->pass_len, sizeof(*snapshot->pads));
	size_t subprogs = env->subprog_cnt * sizeof(*snapshot->subprogs);

	if (!snapshot) {
		snapshot = kvmalloc(size_add(sizeof(*snapshot) + subprogs +
					     env->prog->aux->func_info_cnt *
					     sizeof(*snapshot->funcs), size_add(insns, pads)),
				    BPF_VERIFIER_GFP);
		if (!snapshot)
			return NULL;
		env->mem += snapshot->bytes = insns + pads + subprogs;
		snapshot->insns = (void *)(snapshot + 1);
		snapshot->pads = (void *)snapshot->insns + insns;
		memset(snapshot->pads, 0, pads);
		snapshot->subprogs = (void *)snapshot->pads + pads;
		snapshot->funcs = (void *)snapshot->subprogs + subprogs;
	}
	copy_snapshot(env, snapshot, true);
	return snapshot;
}

static void free_snapshot(struct bpf_verifier_env *env, struct bpf_snapshot *snapshot)
{
	if (!snapshot)
		return;
	env->mem -= snapshot->bytes + bpf_pads_free_moved(snapshot->pads, env->pass_len);
	kvfree(snapshot);
}

static void restore_snapshot(struct bpf_verifier_env *env, struct bpf_snapshot *snapshot)
{
	copy_snapshot(env, snapshot, false);
}

/*
 * The prologue takes the context from R1, and it can clobber R2-R5. An
 * extension gets the arguments of the function that it replaces.
 */
static int check_ext_takes_prologue(struct bpf_verifier_env *env)
{
	const struct bpf_subprog_info *sub = &env->subprog_info[0];
	int i, cnt = min_t(int, sub->arg_slot_cnt, MAX_BPF_FUNC_REG_ARGS);
	struct bpf_prog *prog = env->prog;

	if (prog->type != BPF_PROG_TYPE_EXT || !env->ops->gen_prologue ||
	    !env->ops->gen_prologue(env->insn_buf, env->seen_direct_write, prog))
		return 0;
	for (i = 0; i < cnt; i++)
		if (sub->args[i].arg_type != (i ? ARG_SCALAR : ARG_PTR_TO_CTX))
			break;
	if (!cnt || i < cnt) {
		verbose(env, "Extension writing packet data must take ctx and scalars only\n");
		return -EINVAL;
	}
	if (bpf_check_ext_prologue(&env->log, prog->aux->dst_prog, prog->aux->attach_btf_id))
		return -EINVAL;
	return 0;
}

/* What the pass found about functions and about the program has to be consistent */
static int check_after_pass(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	u16 outgoing;
	int i, err;

	if (env->main_cnt > 1 && (env->prog->tstamp_type_access || env->prog->kprobe_override ||
				  env->prog->aux->kprobe_write_ctx)) {
		verbose(env, "programs that read tstamp_type or change pt_regs cannot have entries\n");
		return -EOPNOTSUPP;
	}
	err = check_max_stack_depth(env) ?: check_ext_takes_prologue(env);
	if (err)
		return err;
	for (i = 0; i < env->subprog_cnt; i++, sub++) {
		/* the caller would get r12 of the callee back */
		if (env->uses_arena_sp && (sub->main || sub->arena_stack_entry) && sub->is_called) {
			verbose(env, "%s() uses R%d and is both called and a callback\n",
				bpf_subprog_name(env, i), BPF_REG_ARENA_SP);
			return -EINVAL;
		}
		outgoing = sub->stack_arg_cnt - bpf_in_stack_arg_cnt(sub);
		if (sub->max_out_stack_arg_cnt > outgoing) {
			verbose(env,
				"func#%d writes %u stack arg slots, but calls only require %u\n",
				i, sub->max_out_stack_arg_cnt, outgoing);
			return -EINVAL;
		}
	}
	return 0;
}

/*
 * A state left a global subprog with unwind_exit or cancel_exit, and the callers did not know. If
 * the subprog still leaves that way after the pass, as bpf_insert_sites() will see it, did_unwind
 * and did_cancel go to the next pass, in which the callers expect it.
 */
static int settle_late_unwinds(struct bpf_verifier_env *env, const struct bpf_snapshot *initial)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	bool unwinds, cancels, late = false;
	int s, err;

	bpf_flow_drop_guards(env);
	err = bpf_mark_subprogs_that_unwind(env, true);
	for (s = 0; s < env->subprog_cnt; s++, sub++) {
		unwinds = sub->can_unwind;
		cancels = sub->can_cancel;
		sub->can_unwind = initial->subprogs[s].can_unwind;
		sub->can_cancel = initial->subprogs[s].can_cancel;
		/* The walk did not finish: keep what the states of the pass found. */
		if (err || !env->calls.marks[s])
			continue;
		/* A main program is marked as well, and has no caller that expects anything. */
		late |= !sub->main && bpf_subprog_is_global(env, s) &&
			((unwinds && !initial->subprogs[s].did_unwind) ||
			 (cancels && !initial->subprogs[s].did_cancel));
		sub->did_unwind = unwinds;
		sub->did_cancel = cancels;
	}
	if (err)
		return err;
	env->pads_late = late;
	return late ? mark_unwind_above(env) : 0;
}

/*
 * The pass has no error so far. Mark the sites that the program keeps, as bpf_insert_sites() will
 * see them: a loop that turned out to have a trip count has no may_goto, and a call is no site if
 * its callees leave at no site. can_unwind and can_cancel are restored afterwards.
 */
static int mark_used_sites(struct bpf_verifier_env *env, const struct bpf_snapshot *initial)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	int s, err;

	bpf_flow_drop_guards(env);
	err = bpf_mark_subprogs_that_unwind(env, true);
	bpf_pads_mark_used(env);
	for (s = 0; s < env->subprog_cnt; s++, sub++) {
		sub->leaves_unexpected = (sub->can_unwind && sub->call_skips_unwind) ||
					 (sub->can_cancel && sub->call_skips_cancel);
		sub->can_unwind = initial->subprogs[s].can_unwind;
		sub->can_cancel = initial->subprogs[s].can_cancel;
	}
	return err;
}

/* The next main prog adds to the records. See if they can be settled, and put them back. */
static int try_pads_settle(struct bpf_verifier_env *env)
{
	struct bpf_snapshot *unsettled = save_snapshot(env, NULL);
	int err;

	env->no_mem |= !unsettled;
	if (!unsettled)
		return -ENOMEM;
	restore_snapshot(env, unsettled);
	bpf_pads_keep(env, unsettled->pads);
	err = bpf_check_limits(env) ?: bpf_pads_settle(env);
	if (!err && !pass_needs_restart(env))
		restore_snapshot(env, unsettled);
	free_snapshot(env, unsettled);
	return err;
}

/* Returns the first error */
static int check_funcs(struct bpf_verifier_env *env, struct bpf_snapshot *initial)
{
	u32 level = env->log.level;
	int i, ret, err;

	for (i = 1; i < env->subprog_cnt; i++) {
		/* did_unwind and did_cancel of a global subprog go to the next pass. */
		if (bpf_subprog_is_global(env, i)) {
			initial->subprogs[i].did_unwind |= env->subprog_info[i].did_unwind;
			initial->subprogs[i].did_cancel |= env->subprog_info[i].did_cancel;
		}
		/*
		 * A repeated run starts with bail_unwinds as subprog_cannot_unwind() left it. Any
		 * other run starts from the first value: it may not get to the call that clears it.
		 */
		if (!env->pass_again)
			initial->subprogs[i].bail_unwinds =
				initial->subprogs[i].bail_unwinds_at_first;
		else if (env->faults_late)
			initial->subprogs[i].bail_unwinds &= env->subprog_info[i].bail_unwinds;
		/*
		 * 'stuck' is kept for every later run. A function with the mark behaves as it does
		 * without cancellation, and a run that misses the call that sets it could fail.
		 */
		if (env->subprog_info[i].stuck && !initial->subprogs[i].stuck) {
			initial->subprogs[i].stuck = true;
			initial->subprogs[i].stuck_by = env->subprog_info[i].stuck_by;
			initial->subprogs[i].stuck_insn = env->subprog_info[i].stuck_insn;
		}
		/* releases_args adds up. asks_args is that of the last pass with an error. */
		initial->subprogs[i].releases_args |= env->subprog_info[i].releases_args;
		initial->subprogs[i].asks_args = env->subprog_info[i].asks_args;
	}
	env->pass_again = false;
	restore_snapshot(env, initial);
	kvfree(env->callx_index.slots);
	env->callx_index = (struct bpf_index){};
	bpf_flow_new_pass(env);
	bpf_pads_keep(env, initial->pads);
	ret = do_check_main(env) ?: bpf_check_limits(env);
	if (env->pads_late) {
		err = settle_late_unwinds(env, initial);
		ret = ret ?: err;
	}
	env->log.level = level;
	env->pass_max_cost = U64_MAX;
	return ret == -EINTR ? ret : env->err ?: ret;
}

static int check_pass(struct bpf_verifier_env *env, struct bpf_snapshot *initial)
{
	bool last = env->pass_main + 1 == env->main_cnt;
	int ret;

	if (env->pass && (env->log.level & BPF_LOG_LEVEL2))
		verbose(env, "pass %u\n", env->pass);
	bpf_precision_new_pass(env);
	ret = check_funcs(env, initial);
	/* Record why callees were cancelled, so that the next pass can keep their calls apart. */
	if (ret && env->err)
		bpf_pads_note_causes(env);
	if (ret || pass_needs_restart(env))
		return ret;
	/*
	 * Only the sites that the program keeps count. Hidden slots add to the stack of a
	 * function, so the landing pads are settled before the stack is checked.
	 */
	ret = mark_used_sites(env, initial) ?: last ? bpf_pads_settle(env) : try_pads_settle(env);
	/* The limit on cost or a signal is no error of the program, see do_check_all(). */
	if (ret == -EINTR || (ret && env->over_limit))
		return ret;
	/* bpf_pads_settle() found what a pass has to know from its start: repeat the pass. */
	if (!ret && pass_needs_restart(env))
		return 0;
	/* the call graph is checked once */
	if (!ret && !last)
		return 0;
	ret = ret ?: check_after_pass(env);
	if (ret) {
		bpf_find_unproven_after_pass(env);
		bpf_pads_note_causes(env);
	} else {
		bpf_pads_log(env);
	}
	env->err = ret;
	return ret;
}

/*
 * If the error of a pass is real, do_check_all() limits the next passes and logs a path to it.
 * To see if it is real, reproduce it with no joins. Check one path after another, depth first
 * from the entry of the function, until the check of an insn in err_insns fails:
 * - there are no joins, a call stays in the instance of its caller, each trip is peeled
 * - a state is dropped if a state with the same values in the deps was at the insn
 * - only a loop that is found to be infinite gets may_goto, see failing_path_trip()
 * That path is the failing path. The run accepts nothing. It is not the verdict: a path has
 * ranges too, and a check can fail on it where the joined state is proven.
 * run_has_guess: the run made a guess, on any of its paths. Then the failing path can be false,
 * see fast_forward_trips() and check_loop_guard().
 * @repeat: see log_failing_path()
 * Returns the error on the path, 0 if there is none.
 */
static int run_path_sensitive(struct bpf_verifier_env *env, struct bpf_snapshot *initial,
			      bool repeat)
{
	u64 budget = env->failing_path_budget;
	int ret;

	env->path_sensitive = true;
	env->run_has_guess = false;
	env->err = 0;
	ret = bpf_failing_path_prepare(env, repeat) ?: check_funcs(env, initial);
	env->path_sensitive = false;
	/* for the repeat */
	if (env->err)
		env->failing_path_budget = budget;
	if (env->err && env->run_has_guess)
		verbose(env, "this path has a guess, its values can be wrong\n");
	return ret == -EINTR ? ret : env->err;
}

/*
 * The path-sensitive runs, in their order:
 *
 *	trips of a loop without a trip count	1, any number, 3, 7, ...
 *	which edge goes first			the shortest path; if over budget, the fall-through
 *
 * A function gets half of the budget that is left. @last: the budget is twice the cost so far.
 */
static int find_failing_path(struct bpf_verifier_env *env, struct bpf_snapshot *initial, bool last)
{
	u32 trips;
	u64 start;
	int ret;

	if (env->log.level & BPF_LOG_LEVEL2)
		verbose(env, "path-sensitive run after pass %u\n", env->pass);
	env->failing_path_budget_shift = last ? 20 : min(env->pass + 3, 20);
	env->failing_path_budget = last ? 2 * env->cost : bpf_precision_budget(env) / 4;
	env->failing_path_max_trips = trips = 1;
	env->fallthrough_first = false;
	for (;;) {
		start = env->cost;
		ret = run_path_sensitive(env, initial, false);
		if (ret || env->over_limit || env->bug ||
		    env->cost - start >= env->failing_path_budget)
			return ret;
		env->failing_path_budget -= env->cost - start;
		env->fallthrough_first = !env->fallthrough_first && env->run_over_budget;
		if (env->fallthrough_first)
			continue;
		if (env->no_mem || (!env->run_over_budget && !env->too_deep))
			return 0;
		if (env->failing_path_max_trips == 1)
			env->failing_path_max_trips = U32_MAX;
		else
			env->failing_path_max_trips = trips = 2 * trips + 1;
	}
}

/* Level 2 has the log of all passes. Else the log has one pass, or the failing path. */
struct pass_log {
	u32 level, len_max;
	u64 pos;
};

static void restart_log(struct bpf_verifier_env *env, struct pass_log *log)
{
	env->log.level = log->level;
	/* the log is dropped when a function is found to be safe */
	log->pos = min(log->pos, env->log.end_pos);
	if (log->level & BPF_LOG_LEVEL2)
		return;
	bpf_vlog_reset(&env->log, log->pos);
	env->log.len_max = log->len_max;
}

/* Repeat the last run. The verdict does not depend on the log, so it has no cost. */
static int log_failing_path(struct bpf_verifier_env *env, struct bpf_snapshot *initial,
			    struct pass_log *log)
{
	u32 insns = env->insn_processed, states = env->total_states;
	u64 cost = env->cost;
	int i, ret;

	restart_log(env, log);
	ret = run_path_sensitive(env, initial, true);
	env->log.level = 0;
	env->cost = cost;
	env->insn_processed = insns;
	env->total_states = states;
	/* @initial has the sums from before the run, see copy_snapshot() */
	for (i = 0; i < env->subprog_cnt; i++) {
		env->subprog_info[i].insns_total = initial->subprogs[i].insns_total;
		env->subprog_info[i].insns_self = initial->subprogs[i].insns_self;
	}
	return ret;
}

/*
 * A function asks for an argument ('asks_args', see note_causes() in pads.c) if it releases a
 * reference that its caller holds and the last pass with an error failed at the landing pad of its
 * call. From the next pass on the function owns that reference from its entry, see
 * hand_over_refs(). A hand-over can cost a location, where the caller has one for the pointer and
 * the callee has none, so try_more() can take it back. Returns true if a function owns more than
 * before.
 */
static bool hand_over_more(struct bpf_verifier_env *env, struct bpf_snapshot *initial)
{
	bool more = false;
	u8 args;
	int s;

	for (s = 1; s < env->subprog_cnt; s++) {
		if (initial->subprogs[s].proven)
			continue;
		args = env->subprog_info[s].asks_args & ~initial->subprogs[s].owns_args;
		initial->subprogs[s].owns_args |= args;
		more |= args;
		if (env->log.level & BPF_LOG_LEVEL2)
			bpf_pad_log_handed_over(env, s, args);
	}
	return more;
}

/* Step 2 of try_more() */
static bool take_refs(struct bpf_verifier_env *env)
{
	if (!env->ref_conflict || !env->could_take_refs || env->takes_refs)
		return false;
	env->takes_refs = true;
	if (env->log.level & BPF_LOG_LEVEL2)
		verbose(env, "calls clear the hidden slots of what their callees release\n");
	return true;
}

/*
 * The load would end in a reject. Try three steps, each when the one before it has nothing more to
 * give. Returns true if the passes are to continue.
 *   1. Calls hand over what the last pass with an error asks for, see hand_over_more().
 *   2. Calls clear the hidden slot of a reference that their callee releases, see
 *      took_ref_of_caller() in pads.c. These are stores on the normal path, so they come second.
 *   3. What was handed over is taken back, once: a callee that owns a reference can be what stands
 *      in the way. Calls then hand over again what the following passes ask for.
 * Steps 2 and 3 happen once per load. They need a callee that released a reference which its call
 * had in a register ('could_take_refs'), and a last pass with an error that failed at a landing
 * pad because of a reference ('ref_conflict').
 */
static bool try_more(struct bpf_verifier_env *env, struct bpf_snapshot *initial)
{
	bool owned = false;
	int s;

	if (hand_over_more(env, initial) || take_refs(env))
		return true;
	if (!env->ref_conflict || env->handed_back)
		return false;
	env->handed_back = true;
	for (s = 1; s < env->subprog_cnt; s++) {
		if (initial->subprogs[s].proven)
			continue;
		owned |= initial->subprogs[s].owns_args;
		initial->subprogs[s].owns_args = 0;
	}
	if (owned && (env->log.level & BPF_LOG_LEVEL2))
		verbose(env, "no call hands a reference over\n");
	return owned;
}

/*
 *          pass 0: join all numbers
 *                    |
 *    +---------> run a pass
 *    |               |
 *    |            error ? --- no ---> pessimized ? --- no ---> ACCEPT
 *    |               | yes                 | yes
 *    |               v                     v
 *    |       good pass before ?      save the good pass,
 *    |          | no      | yes      partition, cut the budget
 *    |          |         v                |
 *    |          |   ACCEPT, use that pass  +---> run a pass
 *    |          v
 *    |      partition
 *    |          |
 *    |  failing path ? --- yes ---> log it; if no guess, cut the budget
 *    |          | no                       |
 *    |          +<-------------------------+
 *    |          v
 *    +- yes - is more kept apart ? --- no ---> REJECT
 *
 * Each pass starts from the snapshot @initial. The good pass is in the snapshot @good_pass.
 * The path-sensitive run needs the deps, so it comes after the partition.
 * There is no more precision when the budget is used up, or when no state was imprecise.
 *
 * A pass assumes what stops each loop, and checks it, see pass_needs_restart(). If the
 * assumption is wrong, the pass starts again. It also starts again when a global subprog turns
 * out to unwind and its callers did not know, see settle_late_unwinds().
 *
 * The log has the failing path. If there is none, or if it has a guess and the error of a pass
 * is real, the log has the basic block of an error. Below level 2 the later passes and the
 * path-sensitive runs write no log. The one that gives the log runs once more.
 *
 * After an error at a landing pad calls hand references over to their callees, or clear hidden
 * slots for what their callees release. That comes before the partition. Before the answer is
 * REJECT, try_more() also takes the hand-over back. The passes continue with what is kept apart.
 */
static int do_check_all(struct bpf_verifier_env *env)
{
	bool offload = bpf_prog_is_offloaded(env->prog->aux), limit = false, last, replay;
	struct pass_log log = { env->log.level, env->log.len_max, env->log.end_pos };
	bool quiet = log.level && !(log.level & BPF_LOG_LEVEL2), logged = false, replayed = false;
	struct bpf_snapshot *initial, *good_pass = NULL;
	int ret, more, path_err = 0, err = 0;
	bool guess = false, real;
	u64 max_cost = 0, load_max_cost = env->max_cost;

	initial = save_snapshot(env, NULL);
	if (!initial || bpf_precision_init(env)) {
		bpf_precision_free(env);
		free_snapshot(env, initial);
		return -ENOMEM;
	}
	env->max_mem = min(env->max_mem, env->mem + BPF_PASS_MEM_BASE +
			   (u64)BPF_PASS_MEM_PER_INSN * env->prog->len);
	for (env->pass = 0;; env->pass += !env->for_log) {
		if (!env->pass || !quiet)
			restart_log(env, &log);
		ret = check_pass(env, initial);
		if (quiet)
			env->log.level = 0;
		replay = env->replay;
		env->replay = false;
		if (ret == -EINTR || env->bug || env->no_mem) {
			err = ret;
			break;
		}
		/*
		 * The pass has an error, and it found late what a pass has to know from its start,
		 * mostly that a function cannot be cancelled, see check_arena_site(). The error can
		 * be false, so repeat the pass.
		 */
		if (ret && env->faults_late && !env->over_limit) {
			/* Drop the log of that error. */
			restart_log(env, &log);
			env->pass_again = true;
			continue;
		}
		more = bpf_undo_precision(env);
		if (more > 0)
			continue;
		if (more == -ENOMEM && !good_pass) {
			err = more;
			break;
		}
		if (ret && good_pass) {
			restore_snapshot(env, good_pass);
			err = 0;
			if (!offload)
				break;
			bpf_restore_precision(env);
		} else if (!ret) {
			bpf_flow_note_guards(env);
			if (pass_needs_restart(env)) {
				env->pass_again = true;
				continue;
			}
			if (env->for_log && (!offload || replay))
				break;
			max_cost = good_pass ? max_cost : env->max_cost;
			if (!replayed && !env->for_log && bpf_partition_for_pessimized(env) > 0) {
				env->max_cost = min(env->max_cost, env->cost + BPF_MIN_BUDGET);
				good_pass = save_snapshot(env, good_pass);
				if (good_pass)
					continue;
			}
			if (!offload || replay) {
				err = 0;
				break;
			}
		}
		if (!ret || good_pass) {
			/* The driver sees a pass without errors. It can refuse an insn. */
			free_snapshot(env, good_pass);
			good_pass = NULL;
			env->max_cost = max_cost;
			env->replay = replayed = true;
			ret = bpf_prog_offload_verifier_prep(env->prog);
			if (!ret)
				continue;
			err = ret;
			break;
		}
		if (env->for_log)
			break;
		err = path_err ?: ret;
		limit = !env->err;
		if (limit)
			goto reject;
		/* No precision gives a pad a location that the caller does not have. */
		if (!env->handed_back && (hand_over_more(env, initial) || take_refs(env)))
			continue;
		/* a valid program that no precision can prove must not use up the limit */
		env->max_cost = min(env->max_cost, max(2 * env->cost, BPF_PARTITION_BUDGET));
		last = real = !env->imprecise;
		more = bpf_partition_more(env);
		if (more < 0 && more != -E2BIG)
			err = more;
		limit = more < 0;
		last |= more != 1;
		if (!limit && !path_err && (last || bpf_failing_path_is_due(env))) {
			path_err = find_failing_path(env, initial, last);
			if (path_err) {
				err = path_err;
				guess = env->run_has_guess;
				logged = quiet && log_failing_path(env, initial, &log) == err;
			}
			if (path_err && !guess)
				env->max_cost = min(env->max_cost, env->cost +
						    2 * bpf_precision_first_budget(env));
		}
		if (real && guess && err == path_err && err != -EINTR) {
			err = ret;
			logged = false;
		}
		if (err == -EINTR || env->bug)
			break;
		if (!last)
			continue;
reject:
		/* There is more to try: the passes continue, with the limit of the load. */
		if (!limit && try_more(env, initial)) {
			path_err = 0;
			guess = logged = false;
			env->max_cost = load_max_cost;
			continue;
		}
		if (logged || !quiet || (limit && !env->pass))
			break;
		/* Run a pass with an error once more, for the log. It has a limit of its own. */
		env->for_log = true;
		quiet = false;
		env->max_cost = 2 * env->cost;
	}
	env->log.level = log.level;
	/* after an abort the error and the log can be wrong */
	if (err && env->aborted)
		err = -EINTR;
	if (env->bug)
		err = -EFAULT;
	if (!err)
		restart_log(env, &log);
	if (err && (!path_err || guess) && (limit || (env->for_log && !env->err)))
		verbose(env, "the limit on cost or memory ended pass %u\n", env->pass);
	bpf_precision_free(env);
	free_snapshot(env, initial);
	free_snapshot(env, good_pass);
	return err;
}

/*
 * A main prog that is proven is not checked again. The ones after it must not add a site that its
 * states went past, or take away a site at which they were cancelled.
 */
static int check_proven_mains(struct bpf_verifier_env *env)
{
	struct bpf_insn_aux_data *aux = env->insn_aux_data;
	struct bpf_subprog_info *sub = env->subprog_info;
	int i;

	/* the pads of the callers pass on the value that a shared function leaves with */
	if (env->has_throw &&
	    env->mains[env->pass_main].cancelled_retval != env->mains[0].cancelled_retval) {
		verbose(env, "programs with bpf_throw return different values when cancelled\n");
		return -EINVAL;
	}
	bpf_for_each_pass_insn(env, i) {
		if (aux[i].needs_guard && aux[i].no_guard_edges) {
			verbose(env, "loop at insn %d needs may_goto for some programs only\n", i);
			return -EINVAL;
		}
		if (aux[i].fault_empty && bpf_pad_plan(&aux[i], BPF_SITE_FAULT)) {
			verbose(env, "insn %d needs a landing pad for some programs only\n", i);
			return -EINVAL;
		}
	}
	for (i = 0; i < env->subprog_cnt; i++, sub++) {
		if (sub->leaves_unexpected || (sub->stuck && sub->soft_unwinds) ||
		    (sub->proven && sub->bail_unwinds != sub->bail_unwinds_at_first)) {
			verbose(env, "%s() can be cancelled for some programs only\n",
				bpf_subprog_name(env, i));
			return -EINVAL;
		}
		sub->bail_unwinds_at_first = sub->bail_unwinds;
		sub->proven = aux[sub->start].seen;
	}
	return 0;
}

/*
 * The passes of a main prog need only the functions that it gets to. The graph has no edges of
 * callx and of dead code, so add what they can get to. The last main prog looks at all functions:
 * what is settled after it is for all.
 */
static void mark_pass_subprogs(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	bool last = env->pass_main + 1 == env->main_cnt;
	u16 *marks = env->calls.marks;
	int s;

	for (s = 0; s < env->subprog_cnt; s++)
		marks[s] = last || s == env->mains[env->pass_main].subprog ||
			   sub[s].addr_taken || sub[s].recursive;
	bpf_call_graph_mark_callees(&env->calls, SUBPROG_IN_PASS);
	for (s = 0, env->pass_len = 0; s < env->subprog_cnt; s++, sub++)
		env->pass_len += marks[s] ? sub[1].start - sub->start : 0;
}

/* Is the insn valid for this main prog, if it is valid for another one? */
static bool valid_for_main(struct bpf_verifier_env *env, int idx)
{
	struct bpf_insn *insn = &env->prog->insnsi[idx];
	const struct bpf_func_proto *fn;

	/* the value is the result of the main prog */
	if (env->has_throw && (bpf_is_throw_kfunc(insn) || bpf_is_unwind_exit(insn)))
		return false;
	if (bpf_pseudo_kfunc_call(insn))
		return btf_kfunc_is_allowed(find_kfunc_desc_btf_cached(env, insn->off), insn->imm,
					    env->prog);
	if (bpf_helper_call(insn))
		return !bpf_get_helper_proto(env, insn->imm, &fn) &&
		       fn == env->ops->get_func_proto(insn->imm, env->prog) &&
		       (!fn->allowed || fn->allowed(env->prog));
	if (env->prog->sleepable && bpf_is_ldimm64(insn) &&
	    (insn->src_reg == BPF_PSEUDO_MAP_FD || insn->src_reg == BPF_PSEUDO_MAP_IDX))
		return map_needs_no_rcu(env->used_maps[env->insn_aux_data[idx].map_index]);
	return true;
}

/*
 * A global subprog is checked once. Check it again for this main prog when it has the ctx, or gets
 * to an insn that depends on the attach point. Where ctx accesses are converted it's one for all.
 */
static void mark_check_again(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *sub = env->subprog_info;
	u16 *marks = env->calls.marks;
	int s, i;

	if (!env->pass_main || env->ops->convert_ctx_access)
		return;
	bpf_add_cost(env, env->pass_len, BPF_COST_SCAN);
	enter_main(env, env->pass_main);
	for (s = 0; s < env->subprog_cnt; s++)
		for (i = sub[s].start; i < sub[s + 1].start && marks[s] == SUBPROG_IN_PASS; i++)
			if (env->insn_aux_data[i].seen && !valid_for_main(env, i))
				marks[s] |= SUBPROG_CHECK_AGAIN;
	enter_main(env, 0);
	bpf_call_graph_mark_callers(&env->calls, SUBPROG_CHECK_AGAIN, 0);
	for (s = 0; s < env->subprog_cnt; s++) {
		for (i = 0; i < sub[s].arg_slot_cnt; i++)
			if (sub[s].args[i].arg_type == ARG_PTR_TO_CTX)
				marks[s] |= SUBPROG_CHECK_AGAIN;
		if (!(marks[s] & SUBPROG_IN_PASS))
			marks[s] = 0;
	}
}

/* Each main prog has passes of its own. They start from what the progs before it wrote. */
static int do_check_mains(struct bpf_verifier_env *env)
{
	u64 cost = env->cost, max_cost = env->max_cost, max_mem = env->max_mem;
	int err = 0;

	for (; env->pass_main < env->main_cnt && !err; env->pass_main++) {
		env->cost = cost;
		env->max_cost = max_cost;
		env->max_mem = max_mem;
		mark_pass_subprogs(env);
		mark_check_again(env);
		bpf_flow_new_main(env);
		env->handed_back = false;
		err = do_check_all(env);
		if (!err && env->main_cnt > 1)
			err = check_proven_mains(env);
	}
	if (!err && env->sleepable_async_cb)
		mark_sleepable_async_cb(env);
	return err;
}

/*
 * What it took to verify a static subprog on its own is not in insns_total of its callers.
 * Add it, once per caller. The main prog and global subprogs have all of it already.
 */
static void add_insns_of_callees(struct bpf_verifier_env *env)
{
	struct bpf_subprog_info *si = env->subprog_info;
	struct bpf_insn *insn = env->prog->insnsi;
	int *added, i, j, s, c;

	added = kvcalloc(env->subprog_cnt, sizeof(*added), BPF_VERIFIER_GFP);
	if (!added)
		return;
	/* callees first */
	for (i = 0; i < env->subprog_cnt; i++) {
		s = env->subprog_topo_order[i];
		if (si[s].main || bpf_subprog_is_global(env, s))
			continue;
		for (j = si[s].start; j < si[s + 1].start; j++) {
			if (!bpf_pseudo_call(&insn[j]))
				continue;
			c = bpf_find_subprog(env, j + insn[j].imm + 1);
			if (c <= 0 || c == s || !si[c].on_its_own || added[c] == s)
				continue;
			added[c] = s;
			si[s].insns_total += si[c].insns_total;
		}
	}
	kvfree(added);
}

static void print_verification_stats(struct bpf_verifier_env *env)
{
	int i, subprog_cnt = env->subprog_cnt;

	if (env->log.level & BPF_LOG_STATS) {
		verbose(env, "verification time %lld usec\n",
			div_u64(env->verification_time, 1000));
		verbose(env, "stack depth max %d\n", env->max_stack_depth);
		for (i = 0; i < subprog_cnt; i++) {
			const char *name = env->subprog_info[i].name;
			const char *kind;

			if (!name || !name[0])
				name = "<unknown>";
			kind = bpf_subprog_is_main(env, i) ? "main" :
			       bpf_subprog_is_global(env, i) ? "global" : "static";
			verbose(env, "subprog %d (%s) %s insns_self %d insns_total %d stack %d\n",
				i, name, kind, env->subprog_info[i].insns_self,
				env->subprog_info[i].insns_total,
				env->subprog_info[i].stack_depth);
		}
	}
	/* user space parses this line. There is no limit and there are no read marks. */
	verbose(env, "processed %d insns (limit 0) max_states_per_insn %d "
		"total_states %d peak_states %d mark_read 0\n",
		env->insn_processed,
		env->max_states_per_insn, env->total_states,
		env->peak_states);
}

int bpf_prog_ctx_arg_info_init(struct bpf_prog *prog,
			       const struct bpf_ctx_arg_aux *info, u32 cnt)
{
	prog->aux->ctx_arg_info = kmemdup_array(info, cnt, sizeof(*info), BPF_VERIFIER_GFP);
	prog->aux->ctx_arg_info_size = cnt;

	return prog->aux->ctx_arg_info ? 0 : -ENOMEM;
}

static int check_struct_ops_btf_id(struct bpf_verifier_env *env)
{
	const struct btf_type *t, *func_proto;
	const struct bpf_struct_ops_desc *st_ops_desc;
	const struct bpf_struct_ops_arg_info *arg_info;
	const struct bpf_struct_ops *st_ops;
	const struct btf_member *member;
	struct bpf_prog *prog = env->prog;
	bool has_refcounted_arg = false;
	u32 btf_id, member_idx, member_off;
	struct btf *btf;
	const char *mname;
	int i, err;

	if (!prog->gpl_compatible) {
		verbose(env, "struct ops programs must have a GPL compatible license\n");
		return -EINVAL;
	}

	if (!prog->aux->attach_btf_id)
		return -ENOTSUPP;

	btf = prog->aux->attach_btf;
	if (btf_is_module(btf)) {
		/* Make sure st_ops is valid through the lifetime of env */
		env->attach_btf_mod = btf_try_get_module(btf);
		if (!env->attach_btf_mod) {
			verbose(env, "struct_ops module %s is not found\n",
				btf_get_name(btf));
			return -ENOTSUPP;
		}
	}

	btf_id = prog->aux->attach_btf_id;
	st_ops_desc = bpf_struct_ops_find(btf, btf_id);
	if (!st_ops_desc) {
		verbose(env, "attach_btf_id %u is not a supported struct\n",
			btf_id);
		return -ENOTSUPP;
	}
	st_ops = st_ops_desc->st_ops;

	t = st_ops_desc->type;
	member_idx = prog->expected_attach_type;
	if (member_idx >= btf_type_vlen(t)) {
		verbose(env, "attach to invalid member idx %u of struct %s\n",
			member_idx, st_ops->name);
		return -EINVAL;
	}

	member = &btf_type_member(t)[member_idx];
	mname = btf_name_by_offset(btf, member->name_off);
	func_proto = btf_type_resolve_func_ptr(btf, member->type,
					       NULL);
	if (!func_proto) {
		verbose(env, "attach to invalid member %s(@idx %u) of struct %s\n",
			mname, member_idx, st_ops->name);
		return -EINVAL;
	}

	member_off = __btf_member_bit_offset(t, member) / 8;
	err = bpf_struct_ops_supported(st_ops, member_off);
	if (err) {
		verbose(env, "attach to unsupported member %s of struct %s\n",
			mname, st_ops->name);
		return err;
	}

	if (st_ops->check_member) {
		err = st_ops->check_member(t, member, prog);

		if (err) {
			verbose(env, "attach to unsupported member %s of struct %s\n",
				mname, st_ops->name);
			return err;
		}
	} else if (prog->sleepable) {
		verbose(env, "member %s of struct %s cannot be sleepable\n",
			mname, st_ops->name);
		return -EINVAL;
	}

	if (prog->aux->priv_stack_requested && !bpf_jit_supports_private_stack()) {
		verbose(env, "Private stack not supported by jit\n");
		return -EACCES;
	}

	if (st_ops->direct_call) {
		if (!bpf_jit_has_native_args(&st_ops->func_models[member_idx])) {
			verbose(env, "JIT cannot pass arguments of member %s of struct %s\n",
				mname, st_ops->name);
			return -EOPNOTSUPP;
		}
		/* bpf_arena_stack_get() is called before the program loads them */
		if (env->uses_arena_sp && btf_proto_slots(btf, func_proto) > MAX_BPF_FUNC_REG_ARGS) {
			verbose(env, "program with more than %d arguments cannot use R%d\n",
				MAX_BPF_FUNC_REG_ARGS, BPF_REG_ARENA_SP);
			return -EOPNOTSUPP;
		}
		prog->jit_required = 1;
	}

	arg_info = &st_ops_desc->arg_info[member_idx];
	for (i = 0; i < arg_info->cnt; i++) {
		const struct bpf_ctx_arg_aux *info = &arg_info->info[i];

		if (info->refcounted)
			has_refcounted_arg = true;
		if (base_type(info->reg_type) == PTR_TO_ARENA) {
			if (!bpf_jit_supports_arena_args()) {
				verbose(env, "JIT does not support arena arguments\n");
				return -ENOTSUPP;
			}
			if (!prog->aux->arena) {
				verbose(env,
					"arena argument of %s requires a program with an associated arena\n",
					mname);
				return -EINVAL;
			}
		}
	}

	/* Tail call is not allowed for programs with refcounted arguments since we
	 * cannot guarantee that valid refcounted kptrs will be passed to the callee.
	 */
	for (i = 0; i < env->subprog_cnt; i++) {
		if (has_refcounted_arg && env->subprog_info[i].has_tail_call) {
			verbose(env, "program with __ref argument cannot tail call\n");
			return -EINVAL;
		}
	}

	/* A run that gets no stack in arena is skipped. Nobody would release the argument. */
	if (has_refcounted_arg && env->uses_arena_sp) {
		verbose(env, "program with __ref argument cannot use R%d\n", BPF_REG_ARENA_SP);
		return -EINVAL;
	}

	prog->aux->st_ops = st_ops;
	prog->aux->attach_st_ops_member_off = member_off;
	/*
	 * The program holds the module of its struct_ops for as long as it lives: an async callback
	 * of the program can run when no struct_ops map holds the module any more.
	 */
	if (env->attach_btf_mod) {
		__module_get(env->attach_btf_mod);
		prog->aux->mod = env->attach_btf_mod;
	}

	prog->aux->attach_func_proto = func_proto;
	prog->aux->attach_func_name = mname;
	env->ops = st_ops->verifier_ops;

	return bpf_prog_ctx_arg_info_init(prog, arg_info->info, arg_info->cnt);
}
#define SECURITY_PREFIX "security_"

#ifdef CONFIG_FUNCTION_ERROR_INJECTION

/* list of non-sleepable functions that are otherwise on
 * ALLOW_ERROR_INJECTION list
 */
BTF_SET_START(btf_non_sleepable_error_inject)
/* Three functions below can be called from sleepable and non-sleepable context.
 * Assume non-sleepable from bpf safety point of view.
 */
BTF_ID(func, __filemap_add_folio)
#ifdef CONFIG_FAIL_PAGE_ALLOC
BTF_ID(func, should_fail_alloc_page)
#endif
#ifdef CONFIG_FAILSLAB
BTF_ID(func, should_failslab)
#endif
BTF_SET_END(btf_non_sleepable_error_inject)

static int check_non_sleepable_error_inject(u32 btf_id)
{
	return btf_id_set_contains(&btf_non_sleepable_error_inject, btf_id);
}

static int check_attach_sleepable(u32 btf_id, unsigned long addr, const char *func_name)
{
	/* fentry/fexit/fmod_ret progs can be sleepable if they are
	 * attached to ALLOW_ERROR_INJECTION and are not in denylist.
	 */
	if (!check_non_sleepable_error_inject(btf_id) &&
	    within_error_injection_list(addr))
		return 0;

	return -EINVAL;
}

static int check_attach_modify_return(unsigned long addr, const char *func_name)
{
	if (within_error_injection_list(addr) ||
	    !strncmp(SECURITY_PREFIX, func_name, sizeof(SECURITY_PREFIX) - 1))
		return 0;

	return -EINVAL;
}

#else

/* Unfortunately, the arch-specific prefixes are hard-coded in arch syscall code
 * so we need to hard-code them, too. Ftrace has arch_syscall_match_sym_name()
 * but that just compares two concrete function names.
 */
static bool has_arch_syscall_prefix(const char *func_name)
{
#if defined(__x86_64__)
	return !strncmp(func_name, "__x64_", 6);
#elif defined(__i386__)
	return !strncmp(func_name, "__ia32_", 7);
#elif defined(__s390x__)
	return !strncmp(func_name, "__s390x_", 8);
#elif defined(__aarch64__)
	return !strncmp(func_name, "__arm64_", 8);
#elif defined(__riscv)
	return !strncmp(func_name, "__riscv_", 8);
#elif defined(__powerpc__) || defined(__powerpc64__)
	return !strncmp(func_name, "sys_", 4);
#elif defined(__loongarch__)
	return !strncmp(func_name, "sys_", 4);
#else
	return false;
#endif
}

/* Without error injection, allow sleepable and fmod_ret progs on syscalls. */

static int check_attach_sleepable(u32 btf_id, unsigned long addr, const char *func_name)
{
	if (has_arch_syscall_prefix(func_name))
		return 0;

	return -EINVAL;
}

static int check_attach_modify_return(unsigned long addr, const char *func_name)
{
	if (has_arch_syscall_prefix(func_name) ||
	    !strncmp(SECURITY_PREFIX, func_name, sizeof(SECURITY_PREFIX) - 1))
		return 0;

	return -EINVAL;
}

#endif /* CONFIG_FUNCTION_ERROR_INJECTION */

static bool is_tracing_multi_id(const struct bpf_prog *prog, u32 btf_id)
{
	return is_tracing_multi(prog->expected_attach_type) && bpf_multi_func_btf_id[0] == btf_id;
}

static int btf_id_allow_sleepable(u32 btf_id, unsigned long addr, const struct bpf_prog *prog,
				  const struct btf *btf)
{
	const struct btf_type *t;
	const char *tname;

	if (!btf_is_kernel(btf))
		return -EINVAL;

	switch (prog->type) {
	case BPF_PROG_TYPE_TRACING:
		t = btf_type_by_id(btf, btf_id);
		if (!t)
			return -EINVAL;
		tname = btf_name_by_offset(btf, t->name_off);
		if (!tname)
			return -EINVAL;

		/*
		 * *.multi sleepable programs will pass initial sleepable check,
		 * the actual attached btf ids are checked later during the link
		 * attachment.
		 */
		if (is_tracing_multi_id(prog, btf_id))
			return 0;
		if (!check_attach_sleepable(btf_id, addr, tname))
			return 0;
		/*
		 * fentry/fexit/fmod_ret progs can also be sleepable if they are
		 * in the fmodret id set with the KF_SLEEPABLE flag.
		 */
		else {
			u32 *flags = btf_kfunc_is_modify_return(btf, btf_id, prog);

			if (flags && (*flags & KF_SLEEPABLE))
				return 0;
		}
		break;
	case BPF_PROG_TYPE_LSM:
		/*
		 * LSM progs check that they are attached to bpf_lsm_*() funcs.
		 * Only some of them are sleepable.
		 */
		if (bpf_lsm_is_sleepable_hook(btf_id))
			return 0;
		break;
	default:
		break;
	}
	return -EINVAL;
}

/*
 * Resolve the prototype describing a trace target's real ABI. A
 * KF_IMPLICIT_ARGS kfunc has its injected args stripped from the public
 * prototype, so use the _impl prototype; other targets use their own.
 */
static const struct btf_type *
btf_attach_func_proto(struct bpf_verifier_log *log, struct btf *btf, u32 func_id)
{
	const struct btf_type *func;
	struct module *mod = NULL;
	const char *name;
	int implicit;

	func = btf_type_by_id(btf, func_id);
	if (!func)
		return NULL;
	if (!btf_type_is_func(func)) {
		bpf_log(log, "Type of id %u is not function.\n", func_id);
		return NULL;
	}
	name = btf_name_by_offset(btf, func->name_off);

	/*
	 * btf_kfunc_check_flag() reads kfunc_set_tab, which for a module is
	 * stable only once it is live; hold a module ref across the read to
	 * exclude a concurrent module load.
	 */
	if (btf_is_module(btf)) {
		mod = btf_try_get_module(btf);
		if (!mod)
			return NULL;
	}
	implicit = btf_kfunc_check_flag(btf, func_id, KF_IMPLICIT_ARGS);
	module_put(mod);

	if (implicit == -EINVAL) {
		bpf_log(log, "kfunc %s has inconsistent KF_IMPLICIT_ARGS\n", name);
		return NULL;
	}
	if (implicit > 0)
		return find_kfunc_impl_proto(log, btf, name);

	return btf_type_by_id(btf, func->type);
}

static bool attach_uses_trampoline_retval(enum bpf_attach_type type)
{
	switch (type) {
	case BPF_MODIFY_RETURN:
	case BPF_TRACE_FEXIT:
	case BPF_TRACE_FEXIT_MULTI:
	case BPF_TRACE_FSESSION:
	case BPF_TRACE_FSESSION_MULTI:
		return true;
	default:
		return false;
	}
}

/*
 * BPF code passes argument slot N where the kernel convention passes its Nth
 * u64 argument, so describe a BPF function to its trampoline as one u64 per
 * slot, and every arch places its arguments right.
 */
static int flatten_bpf_func_model(struct bpf_verifier_log *log, const char *tname,
				  struct btf_func_model *m)
{
	u32 i, nslots = 0;

	for (i = 0; i < m->nr_args; i++)
		nslots += btf_func_model_arg_slots(m, i);
	if (nslots > MAX_BPF_FUNC_ARGS) {
		bpf_log(log, "The function %s has %u argument slots. Too many.\n",
			tname, nslots);
		return -EINVAL;
	}

	for (i = 0; i < nslots; i++) {
		m->arg_size[i] = sizeof(u64);
		m->arg_flags[i] = 0;
	}
	m->nr_args = nslots;
	return 0;
}

/* Functions may share a type id. The first of them is attached to. */
static int find_tgt_subprog(const struct bpf_prog *tgt_prog, u32 btf_id)
{
	const struct bpf_prog_aux *aux = tgt_prog->aux;
	int i;

	for (i = 0; i < aux->func_info_cnt; i++)
		if (aux->func_info[i].type_id == btf_id)
			return i;

	return -1;
}

/*
 * The prologue of an extension gives a cloned skb a new head, unless the
 * prologue of the target program has done that. The callers of the function
 * that it replaces must not hold on to the old head.
 */
int bpf_check_ext_prologue(struct bpf_verifier_log *log,
			   const struct bpf_prog *tgt_prog, u32 btf_id)
{
	const struct bpf_prog_aux *aux = tgt_prog->aux;
	int subprog = find_tgt_subprog(tgt_prog, btf_id);

	if (aux->has_prologue)
		return 0;

	if (subprog >= 0 && !aux->func_info_aux[subprog].called_with_pkt_ptrs)
		return 0;

	bpf_log(log,
		"Extension writing packet data cannot replace a function whose callers keep packet pointers\n");
	return -EINVAL;
}

/*
 * An extension is verified as a program that runs under the RCU read lock. Does
 * the function that it is to replace?
 */
static bool func_has_rcu_read_lock(const struct bpf_prog *prog, int subprog)
{
	const struct bpf_func_info_aux *sub_aux = &prog->aux->func_info_aux[subprog];

	if (!subprog)
		return !prog->sleepable;

	return !sub_aux->called[BPF_FUNC_CTX_SLEEPABLE] &&
	       !sub_aux->called[BPF_FUNC_CTX_NO_RCU_LOCK];
}

/*
 * The callers of a global function are checked against the arguments that its
 * BTF describes, and an extension is verified with those of its own BTF. It
 * must not expect more than the callers of the function provide.
 *
 * While an extension is loaded, bpf_check_attach_target() runs before its
 * arguments are known. check_attach_btf_id() does the check when they are.
 */
static int check_ext_args(struct bpf_verifier_log *log, const struct bpf_prog *prog,
			  const struct bpf_prog *tgt_prog, int subprog)
{
	const struct bpf_subprog_arg_info *tgt = tgt_prog->aux->func_info_aux[subprog].args;
	const struct bpf_subprog_arg_info *ext = prog->aux->func_info_aux[0].args;
	int i;

	for (i = 0; i < MAX_BPF_FUNC_REG_ARGS && ext[i].arg_type != ARG_UNUSED; i++) {
		/* An extension may accept NULL where the callers never pass it. */
		if ((ext[i].arg_type == tgt[i].arg_type ||
		     ext[i].arg_type == (tgt[i].arg_type | PTR_MAYBE_NULL)) &&
		    (base_type(ext[i].arg_type) == ARG_PTR_TO_MEM ?
		     ext[i].mem_size <= tgt[i].mem_size : ext[i].btf_id == tgt[i].btf_id))
			continue;

		bpf_log(log, "Extension program's argument in R%d is incompatible with original\n",
			i + 1);
		return -EINVAL;
	}

	return 0;
}

static bool func_model_returns_void(const struct btf_func_model *m)
{
	return !m->ret_size;
}

int bpf_check_attach_target(struct bpf_verifier_log *log,
			    const struct bpf_prog *prog,
			    const struct bpf_prog *tgt_prog,
			    u32 btf_id,
			    struct bpf_attach_target_info *tgt_info)
{
	bool prog_extension = prog->type == BPF_PROG_TYPE_EXT;
	bool prog_tracing = prog->type == BPF_PROG_TYPE_TRACING;
	char trace_symbol[KSYM_SYMBOL_LEN];
	const char prefix[] = "btf_trace_";
	struct bpf_raw_event_map *btp;
	int ret = 0, subprog = -1;
	const struct btf_type *t;
	bool conservative = true;
	const char *tname, *fname;
	struct btf *btf;
	long addr = 0;
	struct module *mod = NULL;

	if (!btf_id) {
		bpf_log(log, "Tracing programs must provide btf_id\n");
		return -EINVAL;
	}
	btf = tgt_prog ? tgt_prog->aux->btf : prog->aux->attach_btf;
	if (!btf) {
		bpf_log(log,
			"Tracing program can only be attached to another program annotated with BTF\n");
		return -EINVAL;
	}
	t = btf_type_by_id(btf, btf_id);
	if (!t) {
		bpf_log(log, "attach_btf_id %u is invalid\n", btf_id);
		return -EINVAL;
	}
	tname = btf_name_by_offset(btf, t->name_off);
	if (!tname) {
		bpf_log(log, "attach_btf_id %u doesn't have a name\n", btf_id);
		return -EINVAL;
	}
	if (tgt_prog) {
		struct bpf_prog_aux *aux = tgt_prog->aux;
		enum bpf_cgroup_storage_type stype;
		bool tgt_changes_pkt_data;
		bool tgt_might_sleep;
		bool tgt_can_unwind;

		if (bpf_prog_is_dev_bound(prog->aux) &&
		    !bpf_prog_dev_bound_match(prog, tgt_prog)) {
			bpf_log(log, "Target program bound device mismatch\n");
			return -EINVAL;
		}

		subprog = find_tgt_subprog(tgt_prog, btf_id);
		if (subprog == -1) {
			bpf_log(log, "Subprog %s doesn't exist\n", tname);
			return -EINVAL;
		}
		/*
		 * A struct_ops indirect trampoline converts arena arguments
		 * before invoking its program. A tracing or extension program
		 * attached to the main program would see the converted offset as a
		 * regular BTF pointer.
		 */
		if (subprog == 0 && bpf_prog_has_arena_ctx_arg(tgt_prog)) {
			bpf_log(log, "Cannot attach to a target with arena context arguments\n");
			return -EOPNOTSUPP;
		}
		/* x86: the trampoline and the extension don't preserve BPF_REG_ARENA_SP */
		if (subprog && aux->arena_stack_size) {
			bpf_log(log, "Cannot attach to a subprog of a program that uses R%d\n",
				BPF_REG_ARENA_SP);
			return -EOPNOTSUPP;
		}
		/* x86: the extension doesn't preserve the register with the state of may_goto */
		if (subprog && aux->has_may_goto && prog_extension) {
			bpf_log(log, "Cannot replace a subprog of a program with may_goto\n");
			return -EOPNOTSUPP;
		}
		if (aux->entry_cnt && (!subprog || aux->func[subprog]->aux->is_entry)) {
			bpf_log(log, "%s is a program of its own\n", tname);
			return -EINVAL;
		}
		/* The extension is checked for one main prog */
		if (aux->entry_cnt && prog_extension) {
			bpf_log(log, "Cannot replace a function of a program with entries\n");
			return -EOPNOTSUPP;
		}
		if (subprog && subprog == aux->exception_callback_subprog) {
			bpf_log(log,
				"%s programs cannot attach to exception callback\n",
				prog_extension ? "Extension" : "Tracing");
			return -EINVAL;
		}
		tgt_can_unwind = aux->func ? aux->func[subprog]->aux->can_unwind : aux->can_unwind;
		/*
		 * unwind_exit or cancel_exit would return to the trampoline that called the target.
		 * The main program leaves with exit. An extension ends in its own main program and
		 * never unwinds into its caller, so it replaces no function that can unwind.
		 */
		if (tgt_can_unwind && (subprog || prog_extension) &&
		    prog->expected_attach_type != BPF_TRACE_FENTRY) {
			bpf_log(log, "Only fentry can attach to %s, which can unwind\n", tname);
			return -EINVAL;
		}
		/* What it takes of the stack is not counted, see bpf_insert_recursion_checks() */
		if (aux->func && aux->func[subprog]->aux->in_recursion) {
			bpf_log(log, "Cannot attach to %s, which is called in a recursion\n", tname);
			return -EINVAL;
		}
		conservative = aux->func_info_aux[subprog].unreliable;
		if (prog_extension) {
			if (aux->func_info_aux[subprog].linkage != BTF_FUNC_GLOBAL ||
			    conservative) {
				bpf_log(log,
					"Cannot replace static functions\n");
				return -EINVAL;
			}
			if (!prog->jit_requested) {
				bpf_log(log,
					"Extension programs should be JITed\n");
				return -EINVAL;
			}
			/* bpf_get_local_storage() returns the storage of the target */
			for_each_cgroup_storage_type(stype) {
				struct bpf_map *storage = prog->aux->cgroup_storage[stype];

				if (storage && storage != aux->cgroup_storage[stype]) {
					bpf_log(log,
						"Extension program has another cgroup storage than original\n");
					return -EINVAL;
				}
			}
			/*
			 * How much of the buffer of the tracepoint is used
			 * is checked for the program that is attached to it.
			 */
			if (tgt_prog->type == BPF_PROG_TYPE_RAW_TRACEPOINT_WRITABLE) {
				bpf_log(log,
					"Cannot extend a writable raw tracepoint program\n");
				return -EINVAL;
			}
			if (!func_has_rcu_read_lock(tgt_prog, subprog)) {
				bpf_log(log,
					"Cannot extend a function that runs without RCU read lock\n");
				return -EINVAL;
			}
			tgt_changes_pkt_data = aux->func
					       ? aux->func[subprog]->aux->changes_pkt_data
					       : aux->changes_pkt_data;
			if (prog->aux->changes_pkt_data && !tgt_changes_pkt_data) {
				bpf_log(log,
					"Extension program changes packet data, while original does not\n");
				return -EINVAL;
			}
			if (prog->aux->has_prologue &&
			    bpf_check_ext_prologue(log, tgt_prog, btf_id))
				return -EINVAL;

			tgt_might_sleep = aux->func
					  ? aux->func[subprog]->aux->might_sleep
					  : aux->might_sleep;
			if (prog->aux->might_sleep && !tgt_might_sleep) {
				bpf_log(log,
					"Extension program may sleep, while original does not\n");
				return -EINVAL;
			}
		}
		if (!tgt_prog->jited) {
			bpf_log(log, "Can attach to only JITed progs\n");
			return -EINVAL;
		}
		if (prog_tracing) {
			if (aux->attach_tracing_prog) {
				/*
				 * Target program is an fentry/fexit which is already attached
				 * to another tracing program. More levels of nesting
				 * attachment are not allowed.
				 */
				bpf_log(log, "Cannot nest tracing program attach more than once\n");
				return -EINVAL;
			}
		} else if (tgt_prog->type == prog->type) {
			/*
			 * To avoid potential call chain cycles, prevent attaching of a
			 * program extension to another extension. It's ok to attach
			 * fentry/fexit to extension program.
			 */
			bpf_log(log, "Cannot recursively attach\n");
			return -EINVAL;
		}
		if (prog_extension &&
		    (tgt_prog->type == BPF_PROG_TYPE_TRACING ||
		     tgt_prog->type == BPF_PROG_TYPE_LSM ||
		     tgt_prog->type == BPF_PROG_TYPE_STRUCT_OPS)) {
			/*
			 * These types are checked against the BTF of their hook,
			 * and an extension has the BTF of its target instead.
			 * There is one more reason for fentry/fexit.
			 * The fentry/fexit programs are used for performance
			 * analysis, stats and can be attached to any program
			 * type. When extension program is replacing XDP function
			 * it is necessary to allow performance analysis of all
			 * functions. Both original XDP program and its program
			 * extension. Hence attaching fentry/fexit to
			 * BPF_PROG_TYPE_EXT is allowed. If extending of
			 * fentry/fexit was allowed it would be possible to create
			 * long call chain fentry->extension->fentry->extension
			 * beyond reasonable stack size. Hence extending fentry
			 * is not allowed.
			 */
			bpf_log(log, "Cannot extend tracing, LSM and struct_ops programs\n");
			return -EINVAL;
		}
	} else {
		if (prog_extension) {
			bpf_log(log, "Cannot replace kernel functions\n");
			return -EINVAL;
		}
	}

	switch (prog->expected_attach_type) {
	case BPF_TRACE_RAW_TP:
		if (tgt_prog) {
			bpf_log(log,
				"Only FENTRY/FEXIT/FSESSION progs are attachable to another BPF prog\n");
			return -EINVAL;
		}
		if (!btf_type_is_typedef(t)) {
			bpf_log(log, "attach_btf_id %u is not a typedef\n",
				btf_id);
			return -EINVAL;
		}
		if (strncmp(prefix, tname, sizeof(prefix) - 1)) {
			bpf_log(log, "attach_btf_id %u points to wrong type name %s\n",
				btf_id, tname);
			return -EINVAL;
		}
		tname += sizeof(prefix) - 1;

		/* The func_proto of "btf_trace_##tname" is generated from typedef without argument
		 * names. Thus using bpf_raw_event_map to get argument names.
		 */
		btp = bpf_get_raw_tracepoint(tname);
		if (!btp)
			return -EINVAL;
		if (prog->sleepable && !tracepoint_is_faultable(btp->tp)) {
			bpf_log(log, "Sleepable program cannot attach to non-faultable tracepoint %s\n",
				tname);
			bpf_put_raw_tracepoint(btp);
			return -EINVAL;
		}
		fname = kallsyms_lookup((unsigned long)btp->bpf_func, NULL, NULL, NULL,
					trace_symbol);
		bpf_put_raw_tracepoint(btp);

		if (fname)
			ret = btf_find_by_name_kind(btf, fname, BTF_KIND_FUNC);

		if (!fname || ret < 0) {
			bpf_log(log, "Cannot find btf of tracepoint template, fall back to %s%s.\n",
				prefix, tname);
			t = btf_type_by_id(btf, t->type);
			if (!btf_type_is_ptr(t))
				/* should never happen in valid vmlinux build */
				return -EINVAL;
		} else {
			t = btf_type_by_id(btf, ret);
			if (!btf_type_is_func(t))
				/* should never happen in valid vmlinux build */
				return -EINVAL;
		}

		t = btf_type_by_id(btf, t->type);
		if (!btf_type_is_func_proto(t))
			/* should never happen in valid vmlinux build */
			return -EINVAL;

		break;
	case BPF_TRACE_ITER:
		if (!btf_type_is_func(t)) {
			bpf_log(log, "attach_btf_id %u is not a function\n",
				btf_id);
			return -EINVAL;
		}
		t = btf_type_by_id(btf, t->type);
		if (!btf_type_is_func_proto(t))
			return -EINVAL;
		ret = btf_distill_func_proto(log, btf, t, tname, &tgt_info->fmodel);
		if (ret)
			return ret;
		break;
	default:
		if (!prog_extension)
			return -EINVAL;
		fallthrough;
	case BPF_MODIFY_RETURN:
	case BPF_LSM_MAC:
	case BPF_LSM_CGROUP:
	case BPF_TRACE_FENTRY:
	case BPF_TRACE_FEXIT:
	case BPF_TRACE_FSESSION:
	case BPF_TRACE_FSESSION_MULTI:
	case BPF_TRACE_FENTRY_MULTI:
	case BPF_TRACE_FEXIT_MULTI:
		if ((prog->expected_attach_type == BPF_TRACE_FSESSION ||
		    prog->expected_attach_type == BPF_TRACE_FSESSION_MULTI) &&
		    !bpf_jit_supports_fsession()) {
			bpf_log(log, "JIT does not support fsession\n");
			return -EOPNOTSUPP;
		}
		if (!btf_type_is_func(t)) {
			bpf_log(log, "attach_btf_id %u is not a function\n",
				btf_id);
			return -EINVAL;
		}
		if (prog_extension &&
		    (btf_check_type_match(log, prog, btf, t) ||
		     check_ext_args(log, prog, tgt_prog, subprog)))
			return -EINVAL;
		t = btf_attach_func_proto(log, btf, btf_id);
		if (!t || !btf_type_is_func_proto(t))
			return -EINVAL;

		if ((prog->aux->saved_dst_prog_type || prog->aux->saved_dst_attach_type) &&
		    (!tgt_prog || prog->aux->saved_dst_prog_type != tgt_prog->type ||
		     prog->aux->saved_dst_attach_type != tgt_prog->expected_attach_type)) {
			bpf_log(log, "Target differs in type from the target at load time\n");
			return -EINVAL;
		}

		if (tgt_prog && conservative) {
			/*
			 * The verifier lets a static function use the stack arguments that
			 * its code loads, whatever its BTF says. The trampoline is given
			 * MAX_BPF_FUNC_REG_ARGS u64 arguments and would lose them.
			 */
			if (tgt_prog->aux->func_info_aux[subprog].stack_args) {
				bpf_log(log,
					"Cannot attach to static function %s: unreliable BTF and stack arguments\n",
					tname);
				return -EINVAL;
			}
			t = NULL;
		}

		ret = btf_distill_func_proto(log, btf, t, tname, &tgt_info->fmodel);
		if (ret < 0)
			return ret;
		if (tgt_prog) {
			ret = flatten_bpf_func_model(log, tname, &tgt_info->fmodel);
			if (ret < 0)
				return ret;
		}

		/* The model for unreliable BTF has a u64. The function still returns R0:R2. */
		if ((tgt_info->fmodel.ret_size > 8 ||
		     (tgt_prog && tgt_prog->aux->func_info_aux[subprog].ret_reg_pair)) &&
		    attach_uses_trampoline_retval(prog->expected_attach_type)) {
			bpf_log(log,
				"Attach to function %s with a >8 byte return value is not supported for this attach type\n",
				tname);
			return -EOPNOTSUPP;
		}

		if (prog->expected_attach_type == BPF_MODIFY_RETURN &&
		    func_model_returns_void(&tgt_info->fmodel)) {
			bpf_log(log, "%s() returns void and is not modifiable\n", tname);
			return -EINVAL;
		}

		/*
		 * *.multi programs don't need an address during program
		 * verification, we just take the module ref if needed.
		 */
		if (is_tracing_multi_id(prog, btf_id)) {
			if (btf_is_module(btf)) {
				mod = btf_try_get_module(btf);
				if (!mod)
					return -ENOENT;
			}
			addr = 0;
		} else if (tgt_prog) {
			if (subprog == 0)
				addr = (long) tgt_prog->bpf_func;
			else
				addr = (long) tgt_prog->aux->func[subprog]->bpf_func;
		} else {
			if (btf_is_module(btf)) {
				mod = btf_try_get_module(btf);
				if (mod)
					addr = find_kallsyms_symbol_value(mod, tname);
				else
					addr = 0;
			} else {
				addr = kallsyms_lookup_name(tname);
			}
			if (!addr) {
				module_put(mod);
				bpf_log(log,
					"The address of function %s cannot be found\n",
					tname);
				return -ENOENT;
			}
		}

		if (prog->sleepable) {
			ret = btf_id_allow_sleepable(btf_id, addr, prog, btf);
			if (ret) {
				module_put(mod);
				bpf_log(log, "%s is not sleepable\n", tname);
				return ret;
			}
		} else if (prog->expected_attach_type == BPF_MODIFY_RETURN) {
			if (tgt_prog) {
				module_put(mod);
				bpf_log(log, "can't modify return codes of BPF programs\n");
				return -EINVAL;
			}
			ret = -EINVAL;
			if (btf_kfunc_is_modify_return(btf, btf_id, prog) ||
			    !check_attach_modify_return(addr, tname))
				ret = 0;
			if (ret) {
				/* Nobody declared it as a target. Has the build tagged it? */
				tgt_info->fmodret_retvals =
					btf_find_func_tag_value(btf, btf_id, "bpf_fmodret_retval:");
				if (tgt_info->fmodret_retvals)
					ret = 0;
			}
			if (ret) {
				module_put(mod);
				bpf_log(log, "%s() is not modifiable\n", tname);
				return ret;
			}
		}

		break;
	}
	tgt_info->tgt_addr = addr;
	tgt_info->tgt_name = tname;
	tgt_info->tgt_type = t;
	tgt_info->tgt_mod = mod;
	return 0;
}

BTF_SET_START(btf_id_deny)
BTF_ID_UNUSED
#ifdef CONFIG_SMP
BTF_ID(func, ___migrate_enable)
BTF_ID(func, migrate_disable)
BTF_ID(func, migrate_enable)
#endif
#if !defined CONFIG_PREEMPT_RCU && !defined CONFIG_TINY_RCU
BTF_ID(func, rcu_read_unlock_strict)
#endif
#if defined(CONFIG_DEBUG_PREEMPT) || defined(CONFIG_TRACE_PREEMPT_TOGGLE)
BTF_ID(func, preempt_count_add)
BTF_ID(func, preempt_count_sub)
#endif
#ifdef CONFIG_PREEMPT_RCU
BTF_ID(func, __rcu_read_lock)
BTF_ID(func, __rcu_read_unlock)
#endif
BTF_SET_END(btf_id_deny)

/* fexit and fmod_ret can't be used to attach to __noreturn functions.
 * Currently, we must manually list all __noreturn functions here. Once a more
 * robust solution is implemented, this workaround can be removed.
 */
BTF_SET_START(noreturn_deny)
#ifdef CONFIG_IA32_EMULATION
BTF_ID(func, __ia32_sys_exit)
BTF_ID(func, __ia32_sys_exit_group)
#endif
#ifdef CONFIG_KUNIT
BTF_ID(func, __kunit_abort)
BTF_ID(func, kunit_try_catch_throw)
#endif
#ifdef CONFIG_MODULES
BTF_ID(func, __module_put_and_kthread_exit)
#endif
#ifdef CONFIG_X86_64
BTF_ID(func, __x64_sys_exit)
BTF_ID(func, __x64_sys_exit_group)
#endif
BTF_ID(func, do_exit)
BTF_ID(func, do_group_exit)
BTF_ID(func, kthread_complete_and_exit)
BTF_ID(func, make_task_dead)
BTF_SET_END(noreturn_deny)

static bool can_be_sleepable(struct bpf_prog *prog)
{
	if (prog->type == BPF_PROG_TYPE_TRACING) {
		switch (prog->expected_attach_type) {
		case BPF_TRACE_FENTRY:
		case BPF_TRACE_FEXIT:
		case BPF_MODIFY_RETURN:
		case BPF_TRACE_ITER:
		case BPF_TRACE_FSESSION:
		case BPF_TRACE_RAW_TP:
		case BPF_TRACE_FENTRY_MULTI:
		case BPF_TRACE_FEXIT_MULTI:
		case BPF_TRACE_FSESSION_MULTI:
			return true;
		default:
			return false;
		}
	}
	if (prog->type == BPF_PROG_TYPE_LSM)
		return prog->expected_attach_type != BPF_LSM_CGROUP;

	return prog->type == BPF_PROG_TYPE_KPROBE /* only for uprobes */ ||
	       prog->type == BPF_PROG_TYPE_STRUCT_OPS ||
	       prog->type == BPF_PROG_TYPE_RAW_TRACEPOINT ||
	       prog->type == BPF_PROG_TYPE_TRACEPOINT;
}

static int check_attach_btf_id(struct bpf_verifier_env *env)
{
	struct bpf_prog *prog = env->prog;
	struct bpf_prog *tgt_prog = prog->aux->dst_prog;
	struct bpf_attach_target_info tgt_info = {};
	u32 btf_id = prog->aux->attach_btf_id;
	struct bpf_trampoline *tr;
	int ret;
	u64 key;

	if (prog->type == BPF_PROG_TYPE_SYSCALL) {
		if (prog->sleepable)
			/* attach_btf_id checked to be zero already */
			return 0;
		verbose(env, "Syscall programs can only be sleepable\n");
		return -EINVAL;
	}

	if (prog->sleepable && !can_be_sleepable(prog)) {
		verbose(env, "Program of this type cannot be sleepable\n");
		return -EINVAL;
	}

	if (prog->type == BPF_PROG_TYPE_STRUCT_OPS)
		return check_struct_ops_btf_id(env);

	if (prog->type != BPF_PROG_TYPE_TRACING &&
	    prog->type != BPF_PROG_TYPE_LSM &&
	    prog->type != BPF_PROG_TYPE_EXT)
		return 0;

	ret = bpf_check_attach_target(&env->log, prog, tgt_prog, btf_id, &tgt_info);
	if (ret)
		return ret;

	if (tgt_prog && prog->type == BPF_PROG_TYPE_EXT) {
		/* to make freplace equivalent to their targets, they need to
		 * inherit env->ops and expected_attach_type for the rest of the
		 * verification
		 */
		env->ops = bpf_verifier_ops[tgt_prog->type];
		prog->expected_attach_type = tgt_prog->expected_attach_type;

		/* only now it is known what the arguments of prog stand for */
		ret = btf_prepare_func_args(env, 0);
		if (ret)
			return ret;
		ret = check_ext_args(&env->log, prog, tgt_prog,
				     find_tgt_subprog(tgt_prog, btf_id));
		if (ret)
			return ret;
	}

	/* store info about the attachment target that will be used later */
	prog->aux->attach_func_proto = tgt_info.tgt_type;
	prog->aux->attach_func_name = tgt_info.tgt_name;
	prog->aux->mod = tgt_info.tgt_mod;

	if (tgt_prog) {
		prog->aux->saved_dst_prog_type = tgt_prog->type;
		prog->aux->saved_dst_attach_type = tgt_prog->expected_attach_type;
	}

	/* An extension has expected_attach_type of its target, it can be any value */
	if (prog->type != BPF_PROG_TYPE_EXT &&
	    prog->expected_attach_type == BPF_TRACE_RAW_TP) {
		prog->aux->attach_btf_trace = true;
		return 0;
	} else if (prog->type != BPF_PROG_TYPE_EXT &&
		   prog->expected_attach_type == BPF_TRACE_ITER) {
		return bpf_iter_prog_supported(prog);
	}

	if (prog->type == BPF_PROG_TYPE_LSM) {
		ret = bpf_lsm_verify_prog(&env->log, prog);
		if (ret < 0)
			return ret;
	} else if (prog->type == BPF_PROG_TYPE_TRACING &&
		   btf_id_set_contains(&btf_id_deny, btf_id)) {
		verbose(env, "Attaching tracing programs to function '%s' is rejected.\n",
			tgt_info.tgt_name);
		return -EINVAL;
	} else if ((prog->expected_attach_type == BPF_TRACE_FEXIT ||
		   prog->expected_attach_type == BPF_TRACE_FSESSION ||
		   prog->expected_attach_type == BPF_TRACE_FSESSION_MULTI ||
		   prog->expected_attach_type == BPF_MODIFY_RETURN) &&
		   btf_id_set_contains(&noreturn_deny, btf_id)) {
		verbose(env, "Attaching fexit/fsession/fmod_ret to __noreturn function '%s' is rejected.\n",
			tgt_info.tgt_name);
		return -EINVAL;
	}

	env->fmodret_retvals = tgt_info.fmodret_retvals;
	/* The interpreter returns only 32 bits */
	if (prog->expected_attach_type == BPF_MODIFY_RETURN &&
	    tgt_info.fmodel.ret_size == 8)
		prog->jit_required = 1;

	/*
	 * We don't get trampoline for tracing_multi programs at this point,
	 * it's done when tracing_multi link is created.
	 */
	if (prog->type == BPF_PROG_TYPE_TRACING &&
	    is_tracing_multi(prog->expected_attach_type))
		return 0;

	key = bpf_trampoline_compute_key(tgt_prog, prog->aux->attach_btf, btf_id);
	tr = bpf_trampoline_get(key, &tgt_info);
	if (!tr)
		return -ENOMEM;

	if (tgt_prog && tgt_prog->aux->tail_call_reachable)
		bpf_trampoline_set_flags(tr, BPF_TRAMP_F_TAIL_CALL_CTX);

	prog->aux->dst_trampoline = tr;
	return 0;
}

static bool can_share_subprogs(struct bpf_verifier_env *env, const struct bpf_main_prog *main)
{
	const struct bpf_prog *prog = env->prog, *entry = main->prog;

	if (entry->type != prog->type)
		return false;
	if (entry->type == BPF_PROG_TYPE_STRUCT_OPS)
		return entry->aux->st_ops == prog->aux->st_ops;
	return entry->expected_attach_type == prog->expected_attach_type &&
	       entry->sleepable == prog->sleepable;
}

static int check_attach_entry(struct bpf_verifier_env *env, struct bpf_main_prog *main)
{
	struct bpf_prog_aux *aux = main->prog->aux;
	const struct bpf_verifier_ops *ops = env->ops;
	struct module *mod = env->attach_btf_mod;
	struct bpf_prog *prog = env->prog;
	int err;

	aux->arena = prog->aux->arena;

	env->attach_btf_mod = NULL;
	env->prog = main->prog;
	err = check_attach_btf_id(env);
	env->prog = prog;
	env->ops = ops;
	if (!err && !can_share_subprogs(env, main)) {
		verbose(env, "entry %s: type, attach type or flags are not those of %s\n",
			aux->name, prog->aux->name);
		err = -EINVAL;
	}
	/* it's one struct for all */
	swap(env->attach_btf_mod, mod);
	module_put(mod);
	return err;
}

static int check_attach_entries(struct bpf_verifier_env *env)
{
	int m, err = 0;

	for (m = 0; m < env->prog->aux->entry_cnt && !err; m++) {
		/* it gets a copy, see finish_entry() */
		env->mem += env->used_map_cnt * sizeof(*env->used_maps);
		err = bpf_check_limits(env) ?: check_attach_entry(env, &env->mains[m]);
	}
	return err;
}

/* An entry is a prog of one function. The code belongs to @prog. */
static int finish_entry(struct bpf_verifier_env *env, int s)
{
	struct bpf_subprog_info *sub = &env->subprog_info[s];
	struct bpf_prog *prog = env->prog, *entry, *func = prog->aux->func[s];
	struct bpf_prog_aux *aux, *from = prog->aux;
	u32 i, start = func->aux->subprog_start;

	if (bpf_must_abort())
		return -EINTR;
	entry = bpf_prog_realloc(from->entries[sub->main - 1], bpf_prog_size(func->len),
				 GFP_USER | BPF_GFP_MAYFAIL);
	if (!entry)
		return -ENOMEM;
	from->entries[sub->main - 1] = entry;
	(s ? func->aux : from)->entry = entry;
	aux = entry->aux;

	entry->len = func->len;
	memcpy(entry->insnsi, prog->insnsi + start, bpf_prog_insn_size(entry));
	entry->jited = entry->jit_requested = entry->jit_required = 1;
	entry->blinded = prog->blinded;
	entry->bpf_func = func->bpf_func;
	entry->jited_len = func->jited_len;
	memcpy(entry->digest, prog->digest, sizeof(prog->digest));
	/* of all main progs, but for what is known of each one */
	entry->cb_access = prog->cb_access;
	entry->dst_needed = prog->dst_needed;
	entry->call_get_func_ip = prog->call_get_func_ip;
	entry->call_session_cookie = prog->call_session_cookie;
	entry->call_get_stack = prog->call_get_stack;
	entry->percpu_state = prog->percpu_state;
	entry->enforce_expected_attach_type = prog->enforce_expected_attach_type;
	memcpy(aux_fields(aux, max_ctx_offset), aux_fields(from, max_ctx_offset),
	       aux_fields_size(max_ctx_offset, cgroup_storage));
	aux->max_ctx_offset = sub->max_ctx_offset;
	aux->max_tp_access = sub->max_tp_access;
	aux->changes_pkt_data = sub->changes_pkt_data;
	aux->might_sleep = sub->might_sleep;
	aux->can_unwind = func->aux->can_unwind;
	aux->stack_depth = sub->stack_depth;
	aux->verified_insns = sub->insns_total;
	aux->subprog_start = start;

	btf_get(from->btf);
	aux->btf = from->btf;
	aux->func_info = kmemdup(&from->func_info[s], sizeof(*aux->func_info), BPF_VERIFIER_GFP);
	aux->func_info_aux = kmemdup(&from->func_info_aux[s], sizeof(*aux->func_info_aux),
				     BPF_VERIFIER_GFP);
	if (!aux->func_info || !aux->func_info_aux)
		return -ENOMEM;
	aux->func_info->insn_off = 0;
	aux->func_info_cnt = 1;

	for (i = sub->linfo_idx; i < from->nr_linfo; i++, aux->nr_linfo++)
		if (from->linfo[i].insn_off >= start + func->len)
			break;
	if (aux->nr_linfo) {
		aux->linfo = kvmemdup(&from->linfo[sub->linfo_idx],
				      aux->nr_linfo * sizeof(*aux->linfo), BPF_VERIFIER_GFP);
		aux->jited_linfo = kvmemdup(&from->jited_linfo[sub->linfo_idx],
					    aux->nr_linfo * sizeof(void *), BPF_VERIFIER_GFP);
		if (!aux->linfo || !aux->jited_linfo)
			return -ENOMEM;
		for (i = 0; i < aux->nr_linfo; i++)
			aux->linfo[i].insn_off -= start;
	}

	if (from->used_map_cnt) {
		aux->used_maps = kvmemdup(from->used_maps, from->used_map_cnt * sizeof(void *),
					  BPF_VERIFIER_GFP);
		if (!aux->used_maps)
			return -ENOMEM;
	}
	for (; aux->used_map_cnt < from->used_map_cnt; aux->used_map_cnt++) {
		if (bpf_prog_runs_sleepable(entry))
			atomic64_inc(&aux->used_maps[aux->used_map_cnt]->sleepable_refcnt);
		bpf_map_inc(aux->used_maps[aux->used_map_cnt]);
	}

	/* Maps of progs were compared with the owner. Nothing here does tail calls. */
	return bpf_prog_lock_ro(entry);
}

int bpf_check_attach_btf_id_multi(struct bpf_verifier_log *log, struct btf *btf,
				  struct bpf_prog *prog, u32 btf_id,
				  struct bpf_attach_target_info *tgt_info)
{
	const struct btf_type *t;
	unsigned long addr;
	const char *tname;
	int err;

	if (!btf_id || !btf)
		return -EINVAL;

	/* Check noreturn attachment. */
	if ((prog->expected_attach_type == BPF_TRACE_FEXIT_MULTI ||
	     prog->expected_attach_type == BPF_TRACE_FSESSION_MULTI) &&
	     btf_id_set_contains(&noreturn_deny, btf_id)) {
		bpf_log(log,
			"Cannot attach fexit/fsession_multi prog to noreturn btf id %u.\n",
			btf_id);
		return -EINVAL;
	}
	/* Check denied attachment. */
	if (btf_id_set_contains(&btf_id_deny, btf_id)) {
		bpf_log(log, "Cannot attach to denylist btf id %u.\n", btf_id);
		return -EINVAL;
	}

	/* Check and get function target data. */
	t = btf_type_by_id(btf, btf_id);
	if (!t) {
		bpf_log(log, "Cannot resolve type of btf id %u.\n", btf_id);
		return -EINVAL;
	}
	tname = btf_name_by_offset(btf, t->name_off);
	if (!tname)
		return -EINVAL;
	t = btf_attach_func_proto(log, btf, btf_id);
	if (!t || !btf_type_is_func_proto(t))
		return -EINVAL;
	err = btf_distill_func_proto(log, btf, t, tname, &tgt_info->fmodel);
	if (err < 0)
		return err;
	if (tgt_info->fmodel.ret_size > 8 &&
	    attach_uses_trampoline_retval(prog->expected_attach_type)) {
		bpf_log(log,
			"Attach to target %u:%s with a >8 byte return value is not supported for this attach type.\n",
			btf_id, tname);
		return -EOPNOTSUPP;
	}
	if (btf_is_module(btf)) {
		/* The bpf program already holds reference to module. */
		if (WARN_ON_ONCE(!prog->aux->mod))
			return -EINVAL;
		addr = find_kallsyms_symbol_value(prog->aux->mod, tname);
	} else {
		addr = kallsyms_lookup_name(tname);
	}
	if (!addr) {
		bpf_log(log, "Cannot resolve address of target %u:%s.\n", btf_id, tname);
		return -ENOENT;
	}
	if (!ftrace_location(addr)) {
		bpf_log(log, "Target %u:%s is not ftrace attachable.\n", btf_id, tname);
		return -ENOENT;
	}

	/* Check sleepable program attachment. */
	if (prog->sleepable) {
		err = btf_id_allow_sleepable(btf_id, addr, prog, btf);
		if (err) {
			bpf_log(log, "Target %u:%s is not sleepable.\n", btf_id, tname);
			return err;
		}
	}
	tgt_info->tgt_addr = addr;
	return 0;
}

struct btf *bpf_get_btf_vmlinux(void)
{
	/* Pairs with the smp_store_release() on the parse path below. */
	struct btf *btf = smp_load_acquire(&btf_vmlinux);

	if (!btf && IS_ENABLED(CONFIG_DEBUG_INFO_BTF)) {
		mutex_lock(&btf_vmlinux_lock);
		btf = btf_vmlinux;
		if (!btf) {
			btf = btf_parse_vmlinux();
			/*
			 * Order the parsed BTF contents and the globals the
			 * parse populated (e.g. bpf_ctx_convert.t) before
			 * the pointer publication. Pairs with the acquire
			 * on the lockless fast path above.
			 */
			smp_store_release(&btf_vmlinux, btf);
		}
		mutex_unlock(&btf_vmlinux_lock);
	}
	return btf;
}

/*
 * The add_fd_from_fd_array() is executed only if fd_array_cnt is non-zero. In
 * this case expect that every file descriptor in the array is either a map or
 * a BTF. Everything else is considered to be trash.
 */
static int add_fd_from_fd_array(struct bpf_verifier_env *env, u32 idx, int fd)
{
	struct bpf_map *map;
	struct btf *btf;
	CLASS(fd, f)(fd);
	int err;

	map = __bpf_map_get(f);
	if (!IS_ERR(map)) {
		err = __add_used_map(env, map);
		if (err < 0)
			return err;
		fd_slot_set_map(&env->fd_array[idx], map);
		return 0;
	}

	btf = __btf_get_by_fd(f);
	if (!IS_ERR(btf)) {
		btf_get(btf);
		err = __add_used_btf(env, btf);
		if (err < 0)
			return err;
		fd_slot_set_btf(&env->fd_array[idx], btf);
		return 0;
	}

	verbose(env, "fd %d is not pointing to valid bpf_map or btf\n", fd);
	return PTR_ERR(map);
}

/* A continuous fd_array is resolved into an in-memory cache with one slot per entry. */
static int process_fd_array_continuous(struct bpf_verifier_env *env,
				       bpfptr_t fd_array, u32 cnt)
{
	int fd, ret;
	u32 i;

	if (!env->bpf_capable && cnt > BPF_MAXINSNS) {
		verbose(env, "fd_array has too many entries (%u, max %u)\n", cnt, BPF_MAXINSNS);
		return -E2BIG;
	}

	for (i = 0; i < cnt; i++) {
		if (bpf_must_abort())
			return -EINTR;
		if (copy_from_bpfptr_offset(&fd, fd_array,
					    (size_t)i * sizeof(fd), sizeof(fd)))
			return -EFAULT;
		if (!bpf_table_next(env->fd_array, i))
			return -ENOMEM;
		ret = add_fd_from_fd_array(env, i, fd);
		if (ret)
			return ret;
	}
	env->fd_array_cnt = cnt;
	return 0;
}

static int process_fd_array(struct bpf_verifier_env *env,
			    union bpf_attr *attr, bpfptr_t uattr)
{
	bpfptr_t fd_array = make_bpfptr(attr->fd_array, uattr.is_kernel);

	if (bpfptr_is_null(fd_array)) {
		if (attr->fd_array_cnt) {
			verbose(env, "fd_array_cnt %u without fd_array is invalid\n",
				attr->fd_array_cnt);
			return -EINVAL;
		}
		return 0;
	}
	/*
	 * New API: the caller passes fd_array_cnt and a continuous array that
	 * is resolved and bound up front. Legacy API (no fd_array_cnt): keep
	 * the caller's array and resolve entries on the spot at each reference.
	 */
	if (attr->fd_array_cnt)
		return process_fd_array_continuous(env, fd_array,
						   attr->fd_array_cnt);
	env->fd_array_raw = fd_array;
	return 0;
}

/* replace a generic kfunc with a specialized version if necessary */
static int specialize_kfunc(struct bpf_verifier_env *env, struct bpf_kfunc_desc *desc, int insn_idx)
{
	struct bpf_prog *prog = env->prog;
	bool seen_direct_write;
	void *xdp_kfunc;
	bool is_rdonly;
	u32 func_id = desc->func_id;
	u16 offset = desc->offset;
	unsigned long addr = desc->addr;

	if (offset) /* return if module BTF is used */
		return 0;

	if (bpf_dev_bound_kfunc_id(func_id)) {
		xdp_kfunc = bpf_dev_bound_resolve_kfunc(prog, func_id);
		if (xdp_kfunc)
			addr = (unsigned long)xdp_kfunc;
		/* fallback to default kfunc when not supported by netdev */
	} else if (func_id == special_kfunc_list[KF_bpf_dynptr_from_skb]) {
		seen_direct_write = env->seen_direct_write;
		is_rdonly = !may_access_direct_pkt_data(env, NULL, BPF_WRITE);

		if (is_rdonly)
			addr = (unsigned long)bpf_dynptr_from_skb_rdonly;

		/* restore env->seen_direct_write to its original value, since
		 * may_access_direct_pkt_data mutates it
		 */
		env->seen_direct_write = seen_direct_write;
	} else if (func_id == special_kfunc_list[KF_bpf_set_dentry_xattr]) {
		if (bpf_lsm_has_d_inode_locked(prog))
			addr = (unsigned long)bpf_set_dentry_xattr_locked;
	} else if (func_id == special_kfunc_list[KF_bpf_remove_dentry_xattr]) {
		if (bpf_lsm_has_d_inode_locked(prog))
			addr = (unsigned long)bpf_remove_dentry_xattr_locked;
	} else if (func_id == special_kfunc_list[KF_bpf_dynptr_from_file]) {
		if (!env->insn_aux_data[insn_idx].non_sleepable)
			addr = (unsigned long)bpf_dynptr_from_file_sleepable;
	} else if (func_id == special_kfunc_list[KF_bpf_arena_alloc_pages]) {
		if (env->insn_aux_data[insn_idx].non_sleepable)
			addr = (unsigned long)bpf_arena_alloc_pages_non_sleepable;
	} else if (func_id == special_kfunc_list[KF_bpf_arena_free_pages]) {
		if (env->insn_aux_data[insn_idx].non_sleepable)
			addr = (unsigned long)bpf_arena_free_pages_non_sleepable;
	}
	desc->addr = addr;
	return 0;
}

/* A kfunc has at most one specialized target. Returns the index of its descriptor. */
static int add_specialized_kfunc(struct bpf_verifier_env *env, const struct bpf_kfunc_desc *desc)
{
	struct bpf_kfunc_desc_tab *tab = env->prog->aux->kfunc_tab;
	u64 key = kfunc_key(desc->func_id, desc->offset, true);
	int i = bpf_index_find(&env->kfunc_index, key);

	if (i >= 0)
		return verifier_bug_if(tab->descs[i].addr != desc->addr, env,
				       "two targets of kfunc %u", desc->func_id) ? -EFAULT : i;
	if (!bpf_table_next(tab->descs, tab->nr_descs) ||
	    bpf_index_add(&env->kfunc_index, key, tab->nr_descs))
		return -ENOMEM;
	tab->descs[tab->nr_descs] = *desc;
	return tab->nr_descs++;
}

static void __fixup_collection_insert_kfunc(struct bpf_insn_aux_data *insn_aux,
					    u16 struct_meta_reg,
					    u16 node_offset_reg,
					    struct bpf_insn *insn,
					    struct bpf_insn *insn_buf,
					    int *cnt)
{
	struct btf_struct_meta *kptr_struct_meta = insn_aux->kptr_struct_meta;
	struct bpf_insn addr[2] = { BPF_LD_IMM64(struct_meta_reg, (long)kptr_struct_meta) };

	insn_buf[0] = addr[0];
	insn_buf[1] = addr[1];
	insn_buf[2] = BPF_MOV64_IMM(node_offset_reg, insn_aux->insert_off);
	insn_buf[3] = *insn;
	*cnt = 4;
}

int bpf_fixup_kfunc_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
		     struct bpf_insn *insn_buf, int insn_idx, int *cnt)
{
	struct bpf_kfunc_desc desc_copy;
	struct bpf_kfunc_desc *desc;
	unsigned long call_imm;
	int err, desc_idx;
	bool near_call;

	*cnt = 0;

	/* insn->imm has the btf func_id. Replace it with an offset relative to
	 * __bpf_call_base, unless the JIT needs to call functions that are
	 * further than 32 bits away (bpf_jit_supports_far_kfunc_call()).
	 */
	desc = find_kfunc_desc(env, insn->imm, insn->off);
	if (!desc) {
		verifier_bug(env, "kernel function descriptor not found for func_id %u",
			     insn->imm);
		return -EFAULT;
	}
	desc_idx = desc - env->prog->aux->kfunc_tab->descs;

	near_call = !bpf_jit_supports_far_kfunc_call();
	desc_copy = *desc;
	desc = &desc_copy;

	err = specialize_kfunc(env, desc, insn_idx);
	if (err)
		return err;

	if (near_call) {
		call_imm = BPF_CALL_IMM(desc->addr);
		if ((unsigned long)(s32)call_imm != call_imm) {
			verbose(env, "address of kernel func_id %u is out of range\n",
				desc->func_id);
			return -EINVAL;
		}
		insn->imm = call_imm;
	}

	if (desc->addr != env->prog->aux->kfunc_tab->descs[desc_idx].addr)
		desc_idx = add_specialized_kfunc(env, desc);
	if (desc_idx < 0)
		return desc_idx;
	/* JITs find the descriptor by insn->off */
	if (desc_idx > U16_MAX) {
		verbose(env, "too many different kernel function calls\n");
		return -E2BIG;
	}
	insn->off = desc_idx;

	if (is_bpf_obj_new_kfunc(desc->func_id) || is_bpf_percpu_obj_new_kfunc(desc->func_id)) {
		struct btf_struct_meta *kptr_struct_meta = env->insn_aux_data[insn_idx].kptr_struct_meta;
		struct bpf_insn addr[2] = { BPF_LD_IMM64(BPF_REG_2, (long)kptr_struct_meta) };
		u64 obj_new_size = env->insn_aux_data[insn_idx].obj_new_size;

		if (is_bpf_percpu_obj_new_kfunc(desc->func_id) && kptr_struct_meta) {
			verifier_bug(env, "NULL kptr_struct_meta expected at insn_idx %d",
				     insn_idx);
			return -EFAULT;
		}

		insn_buf[0] = BPF_MOV64_IMM(BPF_REG_1, obj_new_size);
		insn_buf[1] = addr[0];
		insn_buf[2] = addr[1];
		insn_buf[3] = *insn;
		*cnt = 4;
	} else if (is_bpf_obj_drop_kfunc(desc->func_id) ||
		   is_bpf_percpu_obj_drop_kfunc(desc->func_id) ||
		   is_bpf_refcount_acquire_kfunc(desc->func_id)) {
		struct btf_struct_meta *kptr_struct_meta = env->insn_aux_data[insn_idx].kptr_struct_meta;
		struct bpf_insn addr[2] = { BPF_LD_IMM64(BPF_REG_2, (long)kptr_struct_meta) };

		if (is_bpf_percpu_obj_drop_kfunc(desc->func_id) && kptr_struct_meta) {
			verifier_bug(env, "NULL kptr_struct_meta expected at insn_idx %d",
				     insn_idx);
			return -EFAULT;
		}

		if (is_bpf_refcount_acquire_kfunc(desc->func_id) && !kptr_struct_meta) {
			verifier_bug(env, "kptr_struct_meta expected at insn_idx %d",
				     insn_idx);
			return -EFAULT;
		}

		insn_buf[0] = addr[0];
		insn_buf[1] = addr[1];
		insn_buf[2] = *insn;
		*cnt = 3;
	} else if (is_bpf_list_push_kfunc(desc->func_id) ||
		   is_bpf_rbtree_add_kfunc(desc->func_id)) {
		struct btf_struct_meta *kptr_struct_meta = env->insn_aux_data[insn_idx].kptr_struct_meta;
		int struct_meta_reg = BPF_REG_3;
		int node_offset_reg = BPF_REG_4;

		/* list_add/rbtree_add have an extra arg (prev/less),
		 * so args-to-fixup are in diff regs.
		 */
		if (desc->func_id == special_kfunc_list[KF_bpf_list_add] ||
		    is_bpf_rbtree_add_kfunc(desc->func_id)) {
			struct_meta_reg = BPF_REG_4;
			node_offset_reg = BPF_REG_5;
		}

		if (!kptr_struct_meta) {
			verifier_bug(env, "kptr_struct_meta expected at insn_idx %d",
				     insn_idx);
			return -EFAULT;
		}

		__fixup_collection_insert_kfunc(&env->insn_aux_data[insn_idx], struct_meta_reg,
						node_offset_reg, insn, insn_buf, cnt);
	} else if (desc->func_id == special_kfunc_list[KF_bpf_cast_to_kern_ctx] ||
		   desc->func_id == special_kfunc_list[KF_bpf_rdonly_cast]) {
		insn_buf[0] = BPF_MOV64_REG(BPF_REG_0, BPF_REG_1);
		*cnt = 1;
	} else if (desc->func_id == special_kfunc_list[KF_bpf_session_is_return] &&
		   (env->prog->expected_attach_type == BPF_TRACE_FSESSION ||
		    env->prog->expected_attach_type == BPF_TRACE_FSESSION_MULTI)) {

		/*
		 * inline the bpf_session_is_return() for fsession:
		 *   bool bpf_session_is_return(void *ctx)
		 *   {
		 *       return (((u64 *)ctx)[-1] >> BPF_TRAMP_IS_RETURN_SHIFT) & 1;
		 *   }
		 */
		insn_buf[0] = BPF_LDX_MEM(BPF_DW, BPF_REG_0, BPF_REG_1, -8);
		insn_buf[1] = BPF_ALU64_IMM(BPF_RSH, BPF_REG_0, BPF_TRAMP_IS_RETURN_SHIFT);
		insn_buf[2] = BPF_ALU64_IMM(BPF_AND, BPF_REG_0, 1);
		*cnt = 3;
	} else if (desc->func_id == special_kfunc_list[KF_bpf_session_cookie] &&
		   (env->prog->expected_attach_type == BPF_TRACE_FSESSION ||
		    env->prog->expected_attach_type == BPF_TRACE_FSESSION_MULTI)) {
		/*
		 * inline bpf_session_cookie() for fsession:
		 *   __u64 *bpf_session_cookie(void *ctx)
		 *   {
		 *       u64 off = (((u64 *)ctx)[-1] >> BPF_TRAMP_COOKIE_INDEX_SHIFT) & 0xFF;
		 *       return &((u64 *)ctx)[-off];
		 *   }
		 */
		insn_buf[0] = BPF_LDX_MEM(BPF_DW, BPF_REG_0, BPF_REG_1, -8);
		insn_buf[1] = BPF_ALU64_IMM(BPF_RSH, BPF_REG_0, BPF_TRAMP_COOKIE_INDEX_SHIFT);
		insn_buf[2] = BPF_ALU64_IMM(BPF_AND, BPF_REG_0, 0xFF);
		insn_buf[3] = BPF_ALU64_IMM(BPF_LSH, BPF_REG_0, 3);
		insn_buf[4] = BPF_ALU64_REG(BPF_SUB, BPF_REG_0, BPF_REG_1);
		insn_buf[5] = BPF_ALU64_IMM(BPF_NEG, BPF_REG_0, 0);
		*cnt = 6;
	} else if (desc->func_id == special_kfunc_list[KF_bpf_iter_num_new]) {
		/* inline bpf_iter_num_new(&it, start, end); R1=&it, R2=start, R3=end */
		int i = 0;

		/* if (start > end) goto einval; */
		insn_buf[i++] = BPF_JMP32_REG(BPF_JSGT, BPF_REG_2, BPF_REG_3, 8);
		/* r0 = (u32)end - (u32)start; if (r0 > BPF_MAX_LOOPS) goto e2big; */
		insn_buf[i++] = BPF_MOV32_REG(BPF_REG_0, BPF_REG_3);
		insn_buf[i++] = BPF_ALU32_REG(BPF_SUB, BPF_REG_0, BPF_REG_2);
		insn_buf[i++] = BPF_JMP_IMM(BPF_JGT, BPF_REG_0, BPF_MAX_LOOPS, 8);
		/* s->cur = start - 1; s->end = end; return 0; */
		insn_buf[i++] = BPF_ALU32_IMM(BPF_ADD, BPF_REG_2, -1);
		insn_buf[i++] = BPF_STX_MEM(BPF_W, BPF_REG_1, BPF_REG_2, 0);
		insn_buf[i++] = BPF_STX_MEM(BPF_W, BPF_REG_1, BPF_REG_3, 4);
		insn_buf[i++] = BPF_MOV64_IMM(BPF_REG_0, 0);
		insn_buf[i++] = BPF_JMP_A(5);
		/* einval: s->cur = s->end = 0; return -EINVAL; */
		insn_buf[i++] = BPF_ST_MEM(BPF_DW, BPF_REG_1, 0, 0);
		insn_buf[i++] = BPF_MOV64_IMM(BPF_REG_0, -EINVAL);
		insn_buf[i++] = BPF_JMP_A(2);
		/* e2big: s->cur = s->end = 0; return -E2BIG; */
		insn_buf[i++] = BPF_ST_MEM(BPF_DW, BPF_REG_1, 0, 0);
		insn_buf[i++] = BPF_MOV64_IMM(BPF_REG_0, -E2BIG);
		*cnt = i;
	} else if (desc->func_id == special_kfunc_list[KF_bpf_iter_num_next]) {
		/* inline bpf_iter_num_next(&it); R1=&it, returns &s->cur or NULL */
		int i = 0;

		/* r0 = s->cur + 1; if ((s32)r0 >= s->end) goto done; */
		insn_buf[i++] = BPF_LDX_MEM(BPF_W, BPF_REG_0, BPF_REG_1, 0);
		insn_buf[i++] = BPF_ALU32_IMM(BPF_ADD, BPF_REG_0, 1);
		insn_buf[i++] = BPF_LDX_MEM(BPF_W, BPF_REG_2, BPF_REG_1, 4);
		insn_buf[i++] = BPF_JMP32_REG(BPF_JSGE, BPF_REG_0, BPF_REG_2, 3);
		/* s->cur = r0; return &s->cur; */
		insn_buf[i++] = BPF_STX_MEM(BPF_W, BPF_REG_1, BPF_REG_0, 0);
		insn_buf[i++] = BPF_MOV64_REG(BPF_REG_0, BPF_REG_1);
		insn_buf[i++] = BPF_JMP_A(2);
		/* done: s->cur = s->end = 0; return NULL; */
		insn_buf[i++] = BPF_ST_MEM(BPF_DW, BPF_REG_1, 0, 0);
		insn_buf[i++] = BPF_MOV64_IMM(BPF_REG_0, 0);
		*cnt = i;
	} else if (desc->func_id == special_kfunc_list[KF_bpf_iter_num_destroy]) {
		/* bpf_iter_num_destroy() is a no-op; emit a nop to drop the call */
		insn_buf[0] = BPF_JMP_A(0);
		*cnt = 1;
	}

	if (env->insn_aux_data[insn_idx].arg_prog) {
		u32 regno = env->insn_aux_data[insn_idx].arg_prog;
		struct bpf_insn ld_addrs[2] = { BPF_LD_IMM64(regno, (long)env->prog->aux) };
		int idx = *cnt;

		insn_buf[idx++] = ld_addrs[0];
		insn_buf[idx++] = ld_addrs[1];
		insn_buf[idx++] = *insn;
		*cnt = idx;
	}
	return 0;
}

/*
 * Upper bound on the PKCS#7 signature blob passed with a program. Comfortably
 * above the largest signature the kernel can verify, and far below anything
 * that would make rejecting a load expensive. Deliberately a fixed number so
 * that what the syscall accepts does not depend on PAGE_SIZE.
 */
#define BPF_PROG_MAX_SIGNATURE_SIZE	(64 * 1024)

static enum bpf_sig_keyring bpf_classify_keyring(s32 keyring_id)
{
	switch (keyring_id) {
	case 0:
		return BPF_SIG_KEYRING_BUILTIN;
	case (s32)(unsigned long)VERIFY_USE_SECONDARY_KEYRING:
		return BPF_SIG_KEYRING_SECONDARY;
	case (s32)(unsigned long)VERIFY_USE_PLATFORM_KEYRING:
		return BPF_SIG_KEYRING_PLATFORM;
	case KEY_SPEC_BPF_KEYRING:
		return BPF_SIG_KEYRING_BPF;
	default:
		return BPF_SIG_KEYRING_USER;
	}
}

/*
 * Verify the PKCS#7 signature of a loaded program. Called from bpf_check()
 * once the program's metadata maps have been resolved into used_maps, so
 * the exact maps folded into the signature are the ones the program binds.
 *
 * The signature covers the instructions followed by the frozen contents of
 * each map, in @maps order: insns || map_0 || map_1 || [...]. On success the
 * verdict and keyring info are recorded on prog->aux.
 */
static int bpf_prog_verify_signature(struct bpf_verifier_env *env,
				     union bpf_attr *attr, bool is_kernel)
{
	bpfptr_t usig = make_bpfptr(attr->signature, is_kernel);
	struct bpf_dynptr_kern sig_ptr, data_ptr;
	struct bpf_prog *prog = env->prog;
	struct bpf_map **maps = env->used_maps;
	struct bpf_key *key = NULL;
	void *sig, *data = NULL;
	u32 map_cnt = env->used_map_cnt;
	u32 i, off, insns_sz;
	u64 data_sz;
	int err = 0;

	/*
	 * The signature covers the insns as submitted. CO-RE relocations would
	 * have the kernel rewrite them afterwards, with values the loader picks
	 * through the BTF it supplies, see bpf_check_core_relo().
	 */
	if (attr->core_relo_cnt) {
		verbose(env, "signed program cannot carry CO-RE relocations\n");
		return -EACCES;
	}
	if (!attr->signature_size ||
	    attr->signature_size > BPF_PROG_MAX_SIGNATURE_SIZE)
		return -EINVAL;

	if (system_keyring_id_check(attr->keyring_id) == 0) {
		key = bpf_lookup_system_key(attr->keyring_id);
	} else if (attr->keyring_id == KEY_SPEC_BPF_KEYRING) {
		key = bpf_lookup_keyring();
	} else if (bpf_keyring_enforced()) {
		verbose(env, "caller-supplied keyring refused, use bpf keyring\n");
		return -EPERM;
	} else {
		key = bpf_lookup_user_key(attr->keyring_id, 0);
	}
	if (!key) {
		if (attr->keyring_id == KEY_SPEC_BPF_KEYRING) {
			verbose(env, "the bpf keyring is empty or has not been restricted\n");
			return -ENOKEY;
		}
		verbose(env, "cannot resolve signing keyring with keyring_id %d\n",
			attr->keyring_id);
		return -EINVAL;
	}

	sig = kvmemdup_bpfptr(usig, attr->signature_size);
	if (IS_ERR(sig)) {
		bpf_key_put(key);
		return PTR_ERR(sig);
	}

	insns_sz = prog->len * sizeof(struct bpf_insn);
	data_sz = insns_sz;
	for (i = 0; i < map_cnt; i++) {
		struct bpf_map *map = maps[i];

		if (map->map_type != BPF_MAP_TYPE_ARRAY ||
		    !map->ops->map_direct_value_addr) {
			verbose(env, "signed program metadata map '%s' must be an array\n",
				map->name);
			err = -EINVAL;
			goto out;
		}
		if (!READ_ONCE(map->frozen)) {
			verbose(env, "signed program metadata map '%s' must be frozen\n",
				map->name);
			err = -EPERM;
			goto out;
		}
		if (bpf_map_write_active(map)) {
			verbose(env, "signed program metadata map '%s' has active writers\n",
				map->name);
			err = -EBUSY;
			goto out;
		}
		if (!map->excl_prog_sha) {
			verbose(env, "signed program metadata map '%s' must be exclusive\n",
				map->name);
			err = -EPERM;
			goto out;
		}
		/* The freeze is not final for it, see bpf_map_mmap() */
		if ((map->map_flags & BPF_F_MMAPABLE) && !(map->map_flags & BPF_F_RDONLY_PROG)) {
			verbose(env, "signed program metadata map '%s' must not be mmapable\n",
				map->name);
			err = -EPERM;
			goto out;
		}
		data_sz += map->value_size;
	}
	if (bpf_dynptr_check_size(data_sz)) {
		verbose(env, "signed payload too large: %llu bytes\n", data_sz);
		err = -E2BIG;
		goto out;
	}
	data = kvmalloc(data_sz, BPF_VERIFIER_GFP | __GFP_ZERO);
	if (!data) {
		err = -ENOMEM;
		goto out;
	}
	memcpy(data, prog->insnsi, insns_sz);
	off = insns_sz;
	for (i = 0; i < map_cnt; i++) {
		struct bpf_map *map = maps[i];
		u64 addr;

		err = map->ops->map_direct_value_addr(map, &addr, 0);
		if (err) {
			verbose(env, "failed to read signed metadata map '%s': %d\n",
				map->name, err);
			goto out;
		}
		memcpy(data + off, (void *)(unsigned long)addr,
		       map->value_size);
		off += map->value_size;
	}

	bpf_dynptr_init(&data_ptr, data, BPF_DYNPTR_TYPE_LOCAL, 0, data_sz);
	bpf_dynptr_init(&sig_ptr, sig, BPF_DYNPTR_TYPE_LOCAL, 0,
			attr->signature_size);

	err = bpf_verify_pkcs7_signature((struct bpf_dynptr *)&data_ptr,
					 (struct bpf_dynptr *)&sig_ptr, key);
	if (err) {
		verbose(env, "signature verification failed: %d\n", err);
	} else {
		verbose(env, "signature verification passed\n");
		prog->aux->sig.keyring_serial = bpf_key_serial(key);
		prog->aux->sig.keyring_type = bpf_classify_keyring(attr->keyring_id);
		prog->aux->sig.verdict = BPF_SIG_VERIFIED;
	}
out:
	kvfree(data);
	bpf_key_put(key);
	kvfree(sig);
	return err;
}

/*
 * bpf_clone_redirect() transmits from inside the program, so a tc egress or
 * lwt_xmit program that redirects to its own device runs again on top of its
 * own frame, and again from there, until the datapath's recursion limit drops
 * the packet: ten frames deep. Ten MAX_BPF_STACK frames fit the kernel stack
 * as they always did; ten MAX_BPF_STACK_JIT frames would not, so a program
 * calling it keeps the smaller budget. The redirect helpers that transmit
 * after the program has returned leave no frame behind.
 */
static bool bpf_prog_reenters_datapath(const struct bpf_prog *prog)
{
	const struct bpf_insn *insn = prog->insnsi;
	int i;

	for (i = 0; i < prog->len; i++, insn++)
		if (bpf_helper_call(insn) && insn->imm == BPF_FUNC_clone_redirect)
			return true;
	return false;
}

/* Various log level 2 information about the program */
static void log_program(struct bpf_verifier_env *env)
{
	struct bpf_insn_aux_data *insn_aux = env->insn_aux_data;
	struct bpf_insn *insns = env->prog->insnsi;
	u32 insn_cnt = env->prog->len;
	u64 pos, insn_pos;
	u32 i, j;

	verbose(env, "Program dump (loop_header? idom insn#: live_regs_before):\n");
	for (i = 0; i < insn_cnt; ++i) {
		verbose_linfo(env, i, "    ; ");
		if (env->insn_aux_data[i].loop_header >= 0)
			verbose(env, "%3d ", env->insn_aux_data[i].loop_header);
		else
			verbose(env, "    ");
		verbose(env, "%3d ", env->idoms[i]);
		verbose(env, "%3d: ", i);
		for (j = BPF_REG_0; j < BPF_REG_10; ++j)
			if (insn_aux[i].live_regs_before & BIT(j))
				verbose(env, "%d", j);
			else
				verbose(env, ".");
		verbose(env, " ");
		pos = env->log.end_pos;
		bpf_verbose_insn(env, &insns[i]);
		insn_pos = env->log.end_pos;
		if (insn_aux[i].zext_dst)
			verbose(env, "%*c; zext", bpf_vlog_alignment(insn_pos - pos), ' ');
		verbose(env, "\n");
		if (bpf_is_ldimm64(&insns[i]))
			i++;
	}
}

int bpf_check(struct bpf_prog **prog, union bpf_attr *attr, bpfptr_t uattr,
	      struct bpf_log_attr *attr_log)
{
	u64 start_time = ktime_get_ns();
	struct bpf_verifier_env *env;
	int i, len, ret = -EINVAL, err;
	bool is_priv;

	BTF_TYPE_EMIT(enum bpf_features);

	/* no program is valid */
	if (ARRAY_SIZE(bpf_verifier_ops) == 0)
		return -EINVAL;

	/* 'struct bpf_verifier_env' can be global, but since it's not small,
	 * allocate/free it every time bpf_check() is called
	 */
	env = kvzalloc_obj(struct bpf_verifier_env, BPF_VERIFIER_GFP);
	if (!env)
		return -ENOMEM;

	env->prog = *prog;
	env->ops = bpf_verifier_ops[env->prog->type];
	env->stack_limit = bpf_prog_stack_limit(env->prog);
	if (bpf_prog_reenters_datapath(env->prog))
		env->stack_limit = MAX_BPF_STACK;

	env->allow_ptr_leaks = bpf_allow_ptr_leaks(env->prog->aux->token);
	env->allow_uninit_stack = bpf_allow_uninit_stack(env->prog->aux->token);
	env->bypass_spec_v1 = bpf_bypass_spec_v1(env->prog->aux->token);
	env->bypass_spec_v4 = bpf_bypass_spec_v4(env->prog->aux->token);
	env->bpf_capable = is_priv = bpf_token_capable(env->prog->aux->token, CAP_BPF);
	env->max_cost = BPF_MAX_COST >> (is_priv ? 0 : BPF_LIMITS_SHIFT_UNPRIV);
	env->pass_max_cost = U64_MAX;
	env->max_mem = BPF_MAX_MEM >> (is_priv ? 0 : BPF_LIMITS_SHIFT_UNPRIV);
	env->hash_seed = get_random_u64();
	env->signature = attr->signature;

	/* user could have requested verbose verifier output
	 * and supplied buffer to store the verification trace
	 */
	ret = bpf_vlog_init(&env->log, attr_log->level, attr_log->ubuf, attr_log->size);
	env->log_level = env->log.level;
	if (ret)
		goto err_free_env;
	ret = bpf_diag_init(env);
	if (ret)
		goto err_prep;
	if (env->prog->insnsi[env->prog->len - 1].code == (BPF_LD | BPF_IMM | BPF_DW)) {
		verbose(env, "invalid bpf_ld_imm64 insn\n");
		ret = -EINVAL;
		goto err_prep;
	}

	ret = process_fd_array(env, attr, uattr);
	if (ret)
		goto err_prep;

	if (env->signature) {
		ret = bpf_prog_verify_signature(env, attr, uattr.is_kernel);
		if (ret)
			goto err_prep;
	}

	ret = security_bpf_prog_load(env->prog, attr, env->prog->aux->token,
				     uattr.is_kernel);
	if (ret)
		goto err_prep;

	ret = bpf_prog_alloc_entries(env->prog, attr, uattr);
	if (ret)
		goto err_prep;

	bpf_get_btf_vmlinux();

	/* Serialize verification of unprivileged programs. */
	if (!is_priv)
		mutex_lock(&bpf_verifier_lock);
	ret = -EINTR;
	if (bpf_must_abort())
		goto skip_full_check;

	len = env->insn_aux_data_len = env->prog->len;
	env->insn_aux_data =
		__vmalloc(array_size(sizeof(struct bpf_insn_aux_data), len),
			  BPF_VERIFIER_GFP | __GFP_ZERO);
	ret = -ENOMEM;
	if (!env->insn_aux_data)
		goto skip_full_check;
	env->mem = len * sizeof(struct bpf_insn_aux_data);
	/* the analyses that look at an insn once */
	bpf_add_cost(env, len, BPF_COST_INSN);
	for (i = 0; i < len; i++)
		env->insn_aux_data[i].orig_idx = i;
	env->succ = bpf_iarray_realloc(NULL, 2);
	if (!env->succ)
		goto skip_full_check;

	mark_verifier_state_clean(env);

	if (IS_ERR(btf_vmlinux)) {
		/* Either gcc or pahole or kernel are broken. */
		verbose(env, "in-kernel BTF is malformed\n");
		ret = PTR_ERR(btf_vmlinux);
		goto skip_full_check;
	}

	env->strict_alignment = !!(attr->prog_flags & BPF_F_STRICT_ALIGNMENT);
	if (!IS_ENABLED(CONFIG_HAVE_EFFICIENT_UNALIGNED_ACCESS))
		env->strict_alignment = true;
	if (attr->prog_flags & BPF_F_ANY_ALIGNMENT)
		env->strict_alignment = false;

	env->test_reg_invariants = attr->prog_flags & BPF_F_TEST_REG_INVARIANTS;

	/* Prepare BTF and func_info needed to discover all subprograms. */
	ret = bpf_prepare_btf_info(env, attr, uattr);
	if (ret < 0)
		goto skip_full_check;

	/* Apply CO-RE before validating the program's instruction layout. */
	ret = bpf_check_core_relo(env, attr, uattr);
	if (ret < 0)
		goto skip_full_check;

	/* Discover all subprograms and collect the properties needed by BTF validation. */
	ret = add_subprogs(env);
	if (ret < 0)
		goto skip_full_check;

	find_subprog_properties(env, false);

	/* Validate BTF before reporting subprogram layout errors. */
	ret = bpf_check_btf_info(env, attr, uattr);
	if (ret < 0)
		goto skip_full_check;

	ret = check_subprogs(env);
	if (ret < 0)
		goto skip_full_check;

	ret = add_entries(env);
	if (ret < 0)
		goto skip_full_check;

	/* Validate instructions and resolve the program's referenced resources. */
	ret = check_and_resolve_insns(env);
	if (ret < 0)
		goto skip_full_check;

	ret = check_arena_stack(env);
	if (ret < 0)
		goto skip_full_check;

	/* Find pointers to functions in the read-only maps of the program. */
	ret = resolve_func_ptrs(env);
	if (ret < 0)
		goto skip_full_check;

	/* Build kfunc prototypes after resolving program resources. */
	ret = add_kfuncs(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_check_cfg(env);
	if (ret < 0)
		goto skip_full_check;

	ret = check_unwind_insns(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_compute_postorder(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_stack_liveness_init(env);
	if (ret)
		goto skip_full_check;

	ret = check_attach_btf_id(env) ?: check_attach_entries(env);
	if (ret)
		goto skip_full_check;

	ret = bpf_compute_const_regs(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_prune_dead_branches(env);
	if (ret < 0)
		goto skip_full_check;

	ret = sort_subprogs_topo(env);
	if (ret < 0)
		goto skip_full_check;

	/* what no JIT can run is reported first */
	ret = mark_recursive_subprogs(env);
	if (ret < 0)
		goto skip_full_check;

	/* must precede the first bpf_ret_reg_pair() user below */
	ret = bpf_compute_subprog_ret_regs(env);
	if (ret < 0)
		goto skip_full_check;

	prepare_subprog_args(env);

	ret = bpf_compute_idoms(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_compute_loops(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_flow_place_guards(env);
	if (ret < 0)
		goto skip_full_check;

	bpf_mark_may_goto_nops(env);
	ret = expect_may_goto_unwinds(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_compute_live_registers(env);
	if (ret < 0)
		goto skip_full_check;

	if (env->log.level & BPF_LOG_LEVEL2)
		log_program(env);

	ret = bpf_equation_env_init(env);
	if (ret < 0)
		goto skip_full_check;

	ret = bpf_flow_prepare(env);
	if (ret < 0)
		goto skip_full_check;

	/* the device runs the insns that the driver was given */
	ret = bpf_prog_is_offloaded(env->prog->aux) ? 0 : mark_fastcall_patterns(env);
	if (ret < 0)
		goto skip_full_check;

	ret = do_check_mains(env);
	bpf_free_subprog_jts(env);
	/* while the calls are what they are in the program */
	if (env->log.level & BPF_LOG_STATS)
		add_insns_of_callees(env);

	/* the driver numbers the insns like the program that it was given */
	if (ret == 0 && bpf_prog_is_offloaded(env->prog->aux))
		ret = bpf_prog_offload_finalize(env);

skip_full_check:
	if (ret && env->has_callx && env->main_cnt > 1)
		verbose(env, "programs with entries have no tables of functions\n");

	/* instruction rewrites happen after this point */
	if (ret == 0)
		ret = bpf_remove_fastcall_spills_fills(env);

	if (ret == 0)
		ret = bpf_insert_sites(env);

	if (ret == 0)
		ret = bpf_optimize_bpf_loop(env);

	if (ret == 0)
		ret = bpf_insert_recursion_checks(env);

	if (ret == 0)
		bpf_lower_cast_mov(env);

	if (is_priv) {
		if (ret == 0)
			bpf_opt_hard_wire_dead_code_branches(env);
		if (ret == 0)
			ret = bpf_opt_remove_dead_code(env);
		if (ret == 0)
			ret = bpf_opt_remove_nops(env);
	} else {
		if (ret == 0)
			sanitize_dead_code(env);
	}

	if (ret == 0)
		ret = bpf_insert_arena_stack(env);

	if (ret == 0)
		/* program is valid, convert *(u32*)(ctx + off) accesses */
		ret = bpf_convert_ctx_accesses(env);

	if (ret == 0)
		ret = bpf_do_misc_fixups(env);

	/* do 32-bit optimization after insn patching has done so those patched
	 * insns could be handled correctly.
	 */
	if (ret == 0 && !bpf_prog_is_offloaded(env->prog->aux)) {
		ret = bpf_opt_subreg_zext_lo32_rnd_hi32(env, attr);
		env->prog->aux->verifier_zext = bpf_jit_needs_zext() ? !ret
								     : false;
	}

	if (ret == 0)
		ret = bpf_check_unwind_gotos(env);

	if (ret == 0)
		ret = bpf_fixup_call_args(env);

	env->verification_time = ktime_get_ns() - start_time;
	print_verification_stats(env);
	env->prog->aux->verified_insns = env->insn_processed;

	if (ret)
		goto err_release_maps;

	/* if program passed verifier, it gets the tables */
	env->prog->aux->used_maps = env->used_maps;
	env->prog->aux->used_map_cnt = env->used_map_cnt;
	env->prog->aux->used_btfs = env->used_btfs;
	env->prog->aux->used_btf_cnt = env->used_btf_cnt;
	if (env->used_map_cnt || env->used_btf_cnt) {
		/* program is valid. Convert pseudo bpf_ld_imm64 into generic
		 * bpf_ld_imm64 instructions
		 */
		convert_pseudo_ld_imm64(env);
	}

	adjust_btf_func(env);

	/* extension progs temporarily inherit the attach_type of their targets
	   for verification purposes, so set it back to zero before returning
	 */
	if (env->prog->type == BPF_PROG_TYPE_EXT)
		env->prog->expected_attach_type = 0;

	env->prog = __bpf_prog_select_runtime(env, env->prog, &ret);

	for (i = 0; i < env->subprog_cnt && env->main_cnt > 1 && !ret; i++)
		if (bpf_subprog_is_main(env, i))
			ret = finish_entry(env, i);

err_release_maps:
	/*
	 * Finalize the log after the runtime is selected, which blinds the
	 * constants of a prog of one function and can log an error. Preserve
	 * the original error even if log finalization is successful.
	 */
	err = bpf_log_attr_finalize(attr_log, &env->log);
	if (err)
		ret = err;
	if (ret)
		release_insn_arrays(env);
	if (!env->prog->aux->used_maps)
		/* if we didn't copy map pointers into bpf_prog_info, release
		 * them now. Otherwise free_used_maps() will release them.
		 */
		release_maps(env);
	if (!env->prog->aux->used_btfs)
		release_btfs(env);

	*prog = env->prog;

	module_put(env->attach_btf_mod);
	if (!is_priv)
		mutex_unlock(&bpf_verifier_lock);
	goto err_free_env;
err_prep:
	err = bpf_log_attr_finalize(attr_log, &env->log);
	if (err)
		ret = err;
	release_insn_arrays(env);
	release_maps(env);
	release_btfs(env);
err_free_env:
	bpf_free_subprog_jts(env);
	if (env->insn_aux_data)
		bpf_clear_insn_aux_data(env, 0, env->insn_aux_data_len);
	vfree(env->insn_aux_data);
	bpf_patch_list_free(env);
	kvfree(env->fd_array);
	kvfree(env->used_index.slots);
	kvfree(env->kfunc_index.slots);
	kvfree(env->insn_array_maps);
	bpf_equation_env_free(env);
	bpf_flow_free(env);
	bpf_stack_liveness_free(env);
	kvfree(env->cfg.postorder_nums);
	kvfree(env->cfg.insn_postorder);
	kvfree(env->succ);
	kvfree(env->gotox_tmp_buf);
	kvfree(env->pkt_pairs);
	kvfree(env->callx_edges);
	kvfree(env->callx_index.slots);
	kvfree(env->func_ptrs);
	for (i = 0; i < env->func_set_cnt; i++)
		kvfree(env->func_sets[i]);
	kvfree(env->func_sets);
	kvfree(env->func_set_index.slots);
	bpf_diag_free(env);
	kvfree(env->idoms);
	kvfree(env->subprog_info);
	kvfree(env->subprog_topo_order);
	bpf_call_graph_free(&env->calls);
	kvfree(env->mains);
	kvfree(env);
	return ret;
}
