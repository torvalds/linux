/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2011-2014 PLUMgrid, http://plumgrid.com
 */
#ifndef _LINUX_BPF_VERIFIER_H
#define _LINUX_BPF_VERIFIER_H 1

#include <linux/bpf.h> /* for enum bpf_reg_type */
#include <linux/btf.h> /* for struct btf and btf_id() */
#include <linux/filter.h> /* for MAX_BPF_STACK */
#include <linux/tnum.h>
#include <linux/cnum.h>
#include <linux/math64.h> /* for div_s64_rem() */
#include <linux/freezer.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>

/* No memory fails the load. It does not wake up the OOM killer. */
#define BPF_GFP_MAYFAIL (__GFP_RETRY_MAYFAIL | __GFP_NOWARN)
#define BPF_VERIFIER_GFP (GFP_KERNEL_ACCOUNT | BPF_GFP_MAYFAIL)

/*
 * For each loop that can run long. The caller returns -EINTR.
 *   killed          the task dies
 *   freezer waits   the task freezes, then bpf() starts again
 *   other signals   wait for the end of the load
 */
static inline bool bpf_must_abort(void)
{
	cond_resched_tasks_rcu_qs();
	return task_sigpending(current) &&
	       (__fatal_signal_pending(current) || freezing(current) ||
		(READ_ONCE(current->jobctl) & JOBCTL_TRAP_FREEZE));
}

/*
 * Mathematical modulo, the residue of 'v' modulo 'step', normalized to [0, step).
 * This differs from C's '%' operator, which truncates the quotient toward zero
 * and so returns a remainder with the sign of the dividend (e.g. -1 % 3 == -1, not 2).
 */
static inline u16 imod(s64 v, u16 step)
{
	s32 rem;

	div_s64_rem(v, step, &rem);
	return rem < 0 ? rem + step : rem;
}

/* Maximum variable offset umax_value permitted when resolving memory accesses.
 * In practice this is far bigger than any realistic pointer offset; this limit
 * ensures that umax_value + (int)off + (int)size cannot overflow a u64.
 */
#define BPF_MAX_VAR_OFF	(1 << 29)
/* Maximum variable size permitted for ARG_MEM_SIZE[_OR_ZERO].  This ensures
 * that converting umax_value to int cannot overflow.
 */
#define BPF_MAX_VAR_SIZ	(1 << 29)
/*
 * size of tmp_str_buf in bpf_verifier.
 * The longest text is the list of stack slots of fmt_spis_mask(),
 * which cuts what does not fit.
 */
#define TMP_STR_BUF_LEN 1408
/* Patch buffer size */
#define INSN_BUF_SIZE 32

#define ITER_PREFIX "bpf_iter_"

enum bpf_iter_state {
	BPF_ITER_STATE_INVALID, /* for non-first slot */
	BPF_ITER_STATE_ACTIVE,
	BPF_ITER_STATE_DRAINED,
};

/* Bytes [off, off + size) of the stack of frame frameno. Nothing when size is 0. */
struct bpf_stack_range {
	u32 frameno;
	s32 off;
	u32 size;
};

/*
 * What is known about a 64-bit value: the reduced product of known bits, a range, a range of the
 * low 32 bits and a congruence. The value is in each of the four. scalar_bounds_sync() is the
 * reduction: what one of them knows refines the others.
 */
struct scalar {
	struct tnum var_off;
	struct cnum64 r64; /* 64-bit range as circular number */
	struct cnum32 r32; /* 32-bit range as circular number */
	/*
	 * The value, interpreted as s64, lies on a line described by a linear
	 * equation base + step * k.
	 * Invariant: base < step.
	 */
	u16 base;
	u16 step;
	/* Not a part of the value: it grew once at a loop header, see join_range() */
	bool grew_once;
	/* The value comes from an unproven insn (its check failed), see skip_unproven_insn() */
	bool from_unproven;
};

/* The struct scalar that is an anonymous member of *@p */
#define scalar_of(p) container_of_const(&(p)->var_off, struct scalar, var_off)

struct bpf_reg_state {
	enum bpf_reg_type type;
	/*
	 * For PTR_TO_PACKET, used to find other pointers with the same variable
	 * offset, so they can share range knowledge.
	 * For PTR_TO_MAP_VALUE_OR_NULL this is used to share which map value we
	 * came from, when one is tested for != NULL.
	 * For PTR_TO_MEM_OR_NULL this is used to identify memory allocation
	 * for the purpose of tracking that it's freed.
	 * For PTR_TO_SOCKET this is used to share which pointers retain the
	 * same reference to the socket, to determine proper reference freeing.
	 * For stack slots that are dynptrs, this is used to track references to
	 * the dynptr to determine proper reference freeing.
	 * Similarly to dynptrs, we use ID to track "belonging" of a reference
	 * to a specific instance of bpf_iter.
	 * A scalar has no id, see struct bpf_equations.
	 */
	u32 id;
	union {
		/* valid when type == PTR_TO_PACKET */
		struct {
			int range;
			int pkt_min_len;	/* see pkt_min_len() */
		};
		/*
		 * Valid when type == PTR_TO_STACK. Inside the callee two registers
		 * can be both PTR_TO_STACK like R1=fp-8 and R2=fp-8, but one of them
		 * points to this function stack while another to the caller's stack.
		 * To differentiate them 'frameno' is used which is an index in
		 * bpf_verifier_state->frame[] array pointing to bpf_func_state.
		 */
		u8 frameno;

		/*
		 * For CONST_PTR_TO_MAP, PTR_TO_MAP_KEY, PTR_TO_MAP_VALUE and
		 * PTR_TO_INSN.
		 */
		struct bpf_map *map_ptr;

		/* for PTR_TO_BTF_ID */
		struct {
			struct btf *btf;
			u32 btf_id;
		};

		struct { /* for PTR_TO_MEM | PTR_TO_MEM_OR_NULL */
			u32 mem_size;
			/*
			 * bpf_dynptr_slice() and bpf_dynptr_slice_rdwr() return the
			 * buffer when the data is not contiguous: the register may
			 * point to this part of the stack.
			 */
			struct bpf_stack_range buf;
		};

		/* For dynptr stack slots */
		struct {
			enum bpf_dynptr_type type;
			/* A dynptr is 16 bytes so it takes up 2 stack slots.
			 * We need to track which slot is the first slot
			 * to protect against cases where the user may try to
			 * pass in an address starting at the second slot of the
			 * dynptr.
			 */
			bool first_slot;
		} dynptr;

		/* For bpf_iter stack slots */
		struct {
			/* BTF container and BTF type ID describing
			 * struct bpf_iter_<type> of an iterator state
			 */
			struct btf *btf;
			u32 btf_id;
			/* packing following two fields to fit iter state into 16 bytes */
			enum bpf_iter_state state:2;
			/*
			 * The number of loops, in all frames, that the program was in
			 * when it made the iterator, see iter_stops_loops().
			 */
			u32 loops:30;
		} iter;

		/* For irq stack slots */
		struct {
			enum {
				IRQ_NATIVE_KFUNC,
				IRQ_LOCK_KFUNC,
			} kfunc_class;
		} irq;

		/* Max size from any of the above. */
		struct {
			u64 raw1;
			u64 raw2;
		} raw;

		struct { /* for PTR_TO_FUNC */
			u32 subprogno;
			/* if not 0: one of env->func_sets[func_set - 1], subprogno is 0 */
			u32 func_set;
		};
	};
	/*
	 * Tracks the parent object this register was derived from.
	 * Used for cascading invalidation: when the parent object is
	 * released or invalidated, all registers with matching parent_id
	 * are also invalidated. For example, a slice from bpf_dynptr_data()
	 * gets parent_id set to the dynptr's id.
	 */
	u32 parent_id;
	/*
	 * Distinguishes inner-map lookups and their keys and values. Zero for
	 * other registers. Kept outside the metadata union for ID remapping
	 * during state comparisons.
	 */
	u32 map_uid;
	/*
	 * For scalar types (SCALAR_VALUE), this represents our knowledge of
	 * the actual value.
	 * For pointer types, this represents the variable part of the offset
	 * from the pointed-to object, and is shared with all bpf_reg_states
	 * with the same id as us. It is used to determine if any memory access
	 * using this register will result in a bad access.
	 * The last member: its padding is at the end of the register.
	 */
	struct scalar;
};

/* reg->raw stands for the union where it is compared, hashed, copied or cleared */
static_assert(offsetofend(struct bpf_reg_state, raw) == offsetof(struct bpf_reg_state, parent_id));

static inline bool scalar_equal(const struct scalar *a, const struct scalar *b)
{
	return a->r64.base == b->r64.base && a->r64.size == b->r64.size &&
	       a->r32.base == b->r32.base && a->r32.size == b->r32.size &&
	       a->var_off.value == b->var_off.value && a->var_off.mask == b->var_off.mask &&
	       a->base == b->base && a->step == b->step;
}

/* The type and what goes with it: the object that a pointer points to */
static inline bool reg_fixed_part_equal(const struct bpf_reg_state *ra,
					const struct bpf_reg_state *rb)
{
	return ra->type == rb->type && !memcmp(&ra->raw, &rb->raw, sizeof(ra->raw));
}

/* That and the ids, see bpf_renumber_ids() */
static inline bool reg_object_equal(const struct bpf_reg_state *ra, const struct bpf_reg_state *rb)
{
	return !memcmp(ra, rb, offsetof(struct bpf_reg_state, var_off));
}

/* All but the ids */
static inline bool reg_value_equal(const struct bpf_reg_state *ra, const struct bpf_reg_state *rb)
{
	return reg_fixed_part_equal(ra, rb) && scalar_equal(scalar_of(ra), scalar_of(rb));
}

static inline s64 reg_smin(const struct bpf_reg_state *reg)
{
	return cnum64_smin(reg->r64);
}

static inline s64 reg_smax(const struct bpf_reg_state *reg)
{
	return cnum64_smax(reg->r64);
}

static inline u64 reg_umin(const struct bpf_reg_state *reg)
{
	return cnum64_umin(reg->r64);
}

static inline u64 reg_umax(const struct bpf_reg_state *reg)
{
	return cnum64_umax(reg->r64);
}

static inline s32 reg_s32_min(const struct bpf_reg_state *reg)
{
	return cnum32_smin(reg->r32);
}

static inline s32 reg_s32_max(const struct bpf_reg_state *reg)
{
	return cnum32_smax(reg->r32);
}

static inline u32 reg_u32_min(const struct bpf_reg_state *reg)
{
	return cnum32_umin(reg->r32);
}

static inline u32 reg_u32_max(const struct bpf_reg_state *reg)
{
	return cnum32_umax(reg->r32);
}

static inline void reg_set_srange32(struct bpf_reg_state *reg, s32 smin, s32 smax)
{
	reg->r32 = cnum32_from_srange(smin, smax);
}

static inline void reg_set_urange32(struct bpf_reg_state *reg, u32 umin, u32 umax)
{
	reg->r32 = cnum32_from_urange(umin, umax);
}

static inline void reg_set_srange64(struct bpf_reg_state *reg, s64 smin, s64 smax)
{
	reg->r64 = cnum64_from_srange(smin, smax);
}

static inline void reg_set_urange64(struct bpf_reg_state *reg, u64 umin, u64 umax)
{
	reg->r64 = cnum64_from_urange(umin, umax);
}

enum bpf_stack_slot_type {
	STACK_INVALID,    /* nothing was stored in this stack slot */
	STACK_SPILL,      /* register spilled into stack */
	STACK_MISC,	  /* BPF program wrote some data into this slot */
	STACK_ZERO,	  /* BPF program wrote constant zero */
	/* A dynptr is stored in this stack slot. The type of dynptr
	 * is stored in bpf_stack_state->spilled_ptr.dynptr.type
	 */
	STACK_DYNPTR,
	STACK_ITER,
	STACK_IRQ_FLAG,
	STACK_POISON,
};

#define BPF_REG_SIZE 8	/* size of eBPF register in bytes */

/*
 * Largest number of BPF_REG_SIZE stack slots a single frame can have, sized
 * for the largest stack budget any JIT supports. A frame may use any part of
 * its program's budget; check_max_stack_depth() enforces the budget on the
 * combined depth of frames sharing the kernel stack and on each frame using
 * a private stack.
 */
#define MAX_BPF_STACK_SLOTS	(MAX_BPF_STACK_JIT / BPF_REG_SIZE)

/* 4-byte stack slot granularity for liveness analysis */
#define BPF_HALF_REG_SIZE	4
#define STACK_SLOT_SZ		4

#define BPF_MAIN_FUNC (-1)

#define BPF_DYNPTR_SIZE		sizeof(struct bpf_dynptr_kern)
#define BPF_DYNPTR_NR_SLOTS		(BPF_DYNPTR_SIZE / BPF_REG_SIZE)

struct bpf_stack_state {
	struct bpf_reg_state spilled_ptr;
	u8 slot_type[BPF_REG_SIZE];
};

struct bpf_reference_state {
	/* Each reference object has a type. Ensure REF_TYPE_PTR is zero to
	 * default to pointer reference on zero initialization of a state.
	 */
	enum ref_state_type {
		REF_TYPE_PTR		= (1 << 1),
		REF_TYPE_IRQ		= (1 << 2),
		REF_TYPE_LOCK		= (1 << 3),
		REF_TYPE_RES_LOCK 	= (1 << 4),
		REF_TYPE_RES_LOCK_IRQ	= (1 << 5),
		REF_TYPE_LOCK_MASK	= REF_TYPE_LOCK | REF_TYPE_RES_LOCK | REF_TYPE_RES_LOCK_IRQ,
	} type;
	/* Track each reference created with a unique id, even if the same
	 * instruction creates the reference multiple times (eg, via CALL).
	 */
	int id;
	/*
	 * Instruction where the allocation of this reference occurred. It is reported with a
	 * reference leak, and it tells a landing pad which function releases the reference.
	 */
	int insn_idx;
	u32 diag_id;	/* finds the acquire in the report of a leak, it is not renumbered */
	/* the insn that brought it into its frame: insn_idx, or a call that returned with it */
	int origin;
	union {
		/* For REF_TYPE_PTR. Compared and hashed as 8 bytes, see same_refs(): no holes. */
		struct {
			int parent_id;
			u16 ctx_arg;	/* it came with that __ref argument, the first is 1 */
			/*
			 * A function that is verified separately found the pointer to be NULL,
			 * and its caller holds the reference, see ref_of_caller()
			 */
			u16 found_null;
		};
		/* Use to keep track of the source object of a lock, to ensure
		 * it matches on unlock.
		 */
		void *ptr;
	};
};

struct bpf_retval_range {
	s32 minval;
	s32 maxval;
	u32 return_32bit;	/* no padding, see bpf_same_join_key() */
};

/*
 * An xreg is a register or a stack slot of a frame:
 *
 *	0 .. 10		11 .. 13		MAX_BPF_EXT_REG ..
 *	r0 .. r10	hidden registers	fp-8, fp-16, ...
 *
 * A state has no value for a hidden register. No mask of xregs has its bit.
 */
#define MAX_BPF_XREG (MAX_BPF_EXT_REG + MAX_BPF_STACK_SLOTS)

static inline bool bpf_xreg_is_slot(u32 xregno)
{
	return xregno >= MAX_BPF_EXT_REG;
}

static inline u32 bpf_spi_to_xreg(u32 spi)
{
	return MAX_BPF_EXT_REG + spi;
}

static inline u32 bpf_xreg_to_spi(u32 xregno)
{
	return xregno - MAX_BPF_EXT_REG;
}

/* The trip index of a loop is an xreg too. The loops of a frame come after its slots. */
#define BPF_XREG_TRIP MAX_BPF_XREG
/* A loop that can make more trips gets may_goto */
#define BPF_MAX_TRIPS BIT_ULL(32)

static inline u64 bpf_xreg(u32 frameno, u32 xregno)
{
	return (u64)frameno << 32 | xregno;
}

/*
 * A state in a loop, see bpf_flow_loop_enter()
 *
 * entry -> [0] -> [1] -> ... -> [d-1] -> +----------+ <--+
 *          peeled trips, kept apart      | LEFTOVER |    |
 *                                        |  widened |----+
 *                                        +----------+
 */
/* Landing pads that the verifier generates, see the head comment of kernel/bpf/pads.c */

/*
 * The kinds of site. An insn has at most one site of a kind. At BPF_SITE_CALL the frame is on the
 * way of the program's own unwinding. At every other kind the kernel cancels the frame, see
 * bpf_site_is_cancel(). A call can be a site of both kinds, with a landing pad for each.
 */
enum bpf_site_kind {
	BPF_SITE_GUARD,		/* a may_goto that the verifier adds before the insn */
	BPF_SITE_RECURSION,	/* the stack check at the first insn of a recursive subprog */
	/* a call without unwind_goto whose callee left with unwind_exit */
	BPF_SITE_CALL,
	BPF_SITE_FAULT,		/* an access to arena that faults */
	BPF_SITE_THROW,		/* a call of bpf_throw() */
	BPF_SITE_MAY_GOTO,	/* a may_goto of the program, see check_may_goto_site() */
	/* a call whose callee was cancelled, with or without an unwind_goto of the program */
	BPF_SITE_CANCEL_CALL,
};

/* The site is a call whose callee did not return: it left with unwind_exit or was cancelled */
static inline bool bpf_site_is_call(enum bpf_site_kind kind)
{
	return kind == BPF_SITE_CALL || kind == BPF_SITE_CANCEL_CALL;
}

/* The kernel cancels the frame at a site of @kind */
static inline bool bpf_site_is_cancel(enum bpf_site_kind kind)
{
	return kind != BPF_SITE_CALL;
}

/* The classes of resources that a landing pad releases */
enum bpf_pad_class {
	/* Sections. A state only counts them. */
	BPF_PAD_RCU,		/* bpf_rcu_read_lock() */
	BPF_PAD_PREEMPT,	/* bpf_preempt_disable() */
	BPF_PAD_NR_SECTIONS,
	/* Each of the others is an entry of refs[], and its release takes a pointer */
	BPF_PAD_IRQ = BPF_PAD_NR_SECTIONS, /* bpf_local_irq_save() */
	BPF_PAD_RES_LOCK,	/* bpf_res_spin_lock() */
	BPF_PAD_RES_LOCK_IRQ,	/* bpf_res_spin_lock_irqsave(): two of refs[], one release */
	BPF_PAD_SPIN_LOCK,	/* bpf_spin_lock() */
	BPF_PAD_REF,		/* a pointer that a helper or a kfunc returned, REF_TYPE_PTR */
	/* Objects in the stack, which are REF_TYPE_PTR too */
	BPF_PAD_ITER,		/* bpf_iter_<type>_new() */
	BPF_PAD_DYNPTR,		/* bpf_ringbuf_reserve_dynptr(), bpf_dynptr_from_file() */
};

/* Why the verifier cannot generate one landing pad for all states that reach a site */
enum bpf_pad_conflict {
	BPF_NO_CONFLICT,
	BPF_CONFLICT_SECTIONS_DIFFER,
	BPF_CONFLICT_TOO_MUCH,		/* one state holds more than a pad releases */
	BPF_CONFLICT_PLAN_FULL,		/* the states together hold more different things */
	BPF_CONFLICT_SLOTS_FULL,	/* the function has more hidden slots than a pad releases */
	BPF_CONFLICT_NO_RELEASE,
	BPF_CONFLICT_NOT_ALWAYS_HELD,
	BPF_CONFLICT_NO_PLACE,
	BPF_CONFLICT_ORDER_DIFFERS,
	BPF_CONFLICT_CANNOT_UNWIND,
	BPF_CONFLICT_NO_EXIT,
	BPF_CONFLICT_NO_PERFMON,
	BPF_CONFLICT_CALLER_SAVED,
	BPF_CONFLICT_NO_VALUE,
	BPF_CONFLICT_NO_ROOM,
};

/* How a subprog was found to be one that cannot be cancelled, see 'stuck' of bpf_subprog_info */
enum bpf_stuck_by {
	/* a call passes it to a helper or kfunc that cannot pass on a callback that unwinds */
	BPF_STUCK_NO_PAD = 1,
	BPF_STUCK_CALLED,	/* a frame that cannot be cancelled calls it */
	/* a frame of it that cannot be cancelled reached its own may_goto or access to arena */
	BPF_STUCK_AT_SITE,
	/* a cancelled state came back from it to a call in a frame that cannot be cancelled */
	BPF_STUCK_CAME_BACK,
};

/*
 * The limits of a landing pad. BPF_PAD_MAX_ENTS: a release has one bit for each other release, see
 * 'before' of struct bpf_pad_ent. BPF_PAD_MAX_INSNS: a release is two insns per argument, a test
 * and the call. The 8 are two insns that save the value, three that tell the struct_ops, two that
 * load the value, and 'r2 = 0'. emit_pad() adds the insn that leaves the frame, or the call of
 * the exception callback.
 */
#define BPF_PAD_MAX_SECTIONS	8
#define BPF_PAD_MAX_ENTS	64
#define BPF_PAD_MAX_ARGS	2
#define BPF_PAD_MAX_INSNS	(BPF_PAD_MAX_ENTS * (2 * BPF_PAD_MAX_ARGS + 2) + \
				 BPF_PAD_NR_SECTIONS * BPF_PAD_MAX_SECTIONS + 8)
#define BPF_PAD_MAX_CANDS	6
/*
 * The most insns that keep hidden slots up to date at one call: nine for each of at most
 * BPF_PAD_MAX_ENTS slots, five that compare and clear it and four that find a free one. Three per
 * group after the call of a subprog, a test of R0 and two for the pending word. And the call.
 */
#define BPF_PAD_MAX_SLOT_INSNS	(BPF_PAD_MAX_ENTS * 9 + 3 * BPF_PAD_NR_GROUPS + 1)

/* The kinds of location */
enum bpf_place_loc {
	BPF_PLACE_REG,		/* a register. R10: the pointer is an address in the stack */
	BPF_PLACE_SPILL,	/* 8 bytes of the stack of the frame */
	BPF_PLACE_MAP_VALUE,	/* the address of the only value of a map */
	BPF_PLACE_IMM,		/* not a pointer: the constant 'delta', the flags of a release */
};

/* A location: where a landing pad finds the pointer that a release takes */
struct bpf_pad_place {
	u8 loc;			/* enum bpf_place_loc */
	bool maybe_null:1;	/* a state that holds the resource has not tested the pointer yet */
	bool null:1;		/* it is 0 in all states that do not hold the resource */
	s16 at;			/* number of the register | offset from R10 | index in used_maps */
	s32 delta;		/* the location has the pointer plus 'delta' */
};

/* The registers and the stack slots of a frame that are 0 */
struct bpf_pad_nulls {
	u16 regs;
	DECLARE_BITMAP(slots, MAX_BPF_STACK_SLOTS);
};

/* One release of a landing pad: a resource of the frame, the call and where its arguments are */
struct bpf_pad_ent {
	u32 origin;		/* the lowest 'origin' of the references that it stands for */
	int ref;		/* its index in refs[] of the state that is being recorded, or -1 */
	struct bpf_insn release; /* the call that releases it */
	u64 before;		/* bits of the releases that it stands before, see put_before() */
	u32 obj_type;		/* the BTF id of the type, if it is an object of the program */
	u8 class;		/* enum bpf_pad_class */
	bool rcu:1;		/* an iterator that RCU protects: it is destroyed first */
	bool always:1;		/* all states hold it */
	/* per argument of the call: the locations that all states share. The pad uses the first. */
	u8 nr_cands[BPF_PAD_MAX_ARGS];
	struct bpf_pad_place cand[BPF_PAD_MAX_ARGS][BPF_PAD_MAX_CANDS];
};

#define bpf_pad_for_each_callee(plan, s)						\
	for (u32 __n = 0; __n < (plan)->nr_callees && ((s) = (plan)->callee[__n], true); __n++)

/*
 * The plan of a site: what a frame holds when it leaves there, and so what the landing pad
 * releases. bpf_pad_visit() records each state whose frame leaves at the site. One landing pad
 * has to be right for all of them, and 'conflict' says why the verifier cannot generate it.
 */
struct bpf_pad_plan {
	struct bpf_pad_plan *next;	/* of the same insn */
	u8 kind;			/* enum bpf_site_kind */
	u8 conflict;			/* enum bpf_pad_conflict */
	bool visited;
	bool used;			/* the program keeps the site, see bpf_pads_mark_used() */
	bool failed;			/* a state made the conflict an error of the pass */
	/*
	 * How many sections of each class the frame has entered since its call. Less than 0: it
	 * has left that many sections of its callers, and the pad enters them again.
	 */
	s8 sections[BPF_PAD_NR_SECTIONS];
	u8 sections_differ;		/* bit per class: the states differ in the number */
	/*
	 * A release of the pad may sleep while the frame is in that many sections of its callers.
	 * The pad leaves them too before it releases pointers, and enters them again afterwards.
	 */
	u8 outside[BPF_PAD_NR_SECTIONS];
	/* a state that set 'no_place' was where the pad cannot sleep, see pad_can_sleep() */
	bool no_place_atomic;
	/* enum bpf_pad_conflict: no location has a pointer. No error if a hidden slot has it. */
	u8 no_place;
	u8 no_irq_place;		/* the same for irq flags in the stack of a caller */
	u8 nr_ents;
	bool ordered;			/* see order_ents() */
	struct bpf_pad_ent *ents;	/* oldest first. The pad releases the last one first. */
	struct bpf_pad_nulls nulls;	/* in all states so far */
	/* the subprogs that came back to the call in the way of 'kind', in ascending order */
	u32 *callee;
	u32 nr_callees;
	/* the pad starts that many insns after the last insn of the subprog, once it is emitted */
	u32 pad;
	u32 bytes;			/* its part of env->mem, see charge_plan() */
};

/* The groups of classes. A function has hidden slots for all of a group or for none of it. */
enum bpf_pad_group {
	BPF_PAD_GROUP_RCU,	/* BPF_PAD_RCU */
	BPF_PAD_GROUP_PREEMPT,	/* BPF_PAD_PREEMPT */
	BPF_PAD_GROUP_LOCKS,	/* locks and irq flags, which are released in order */
	BPF_PAD_GROUP_REFS,	/* REF_TYPE_PTR: pointers, iterators, dynptrs */
	BPF_PAD_NR_GROUPS,
};

/* What the lower half of R0 is on a return of a subprog, see bpf_pad_note_return() */
enum {
	BPF_RET_ZERO	= BIT(0),
	BPF_RET_NONZERO	= BIT(1),
	BPF_RET_UNKNOWN	= BIT(2),
};

/* When a store after the call of a subprog runs, see bpf_pad_note_return() */
enum bpf_pad_cond {
	BPF_PAD_ALWAYS,
	BPF_PAD_IF_ZERO,	/* the lower half of R0 is 0 */
	BPF_PAD_IF_NONZERO,
};

/*
 * What the main pass records at an insn for the hidden slots of its function: what the insn
 * acquires or releases, and which register has the pointer. The stores are emitted from it, so it
 * has to hold for all states that reach the insn, or the function gets no slots for the group.
 * The call of a subprog acquires what the subprog returns with, see bpf_pad_note_return().
 */
struct bpf_pad_note {
	/* the call of a subprog has one note for each group that the subprog returns with */
	struct bpf_pad_note *next;
	/*
	 * The insn calls a subprog that returns with the resource, and the slot is filled after
	 * the call. For irq flags, 'src' is the argument that had their address at the call.
	 */
	bool by_callee;
	u8 cond;		/* enum bpf_pad_cond for that store, see subprog_take_slots() */
	/*
	 * In the first note of the call of a subprog, by group: BPF_RET_* of the returns with and
	 * without something of the group, and whether the subprog had released what the frame
	 * held of the group on some return (takes) and had not on some return (keeps).
	 */
	u8 hold_r0[BPF_PAD_NR_GROUPS];
	u8 nohold_r0[BPF_PAD_NR_GROUPS];
	u8 takes;
	u8 keeps;
	/* The insn acquires a resource, or it calls a subprog that returns with one */
	bool acquires;
	u8 src;			/* the register that is stored in the slot */
	u8 held;		/* the most that a frame holds of the group at the insn */
	struct bpf_pad_ent ent;	/* how a pad releases a slot of the insn, without the offset */
	u8 nr_slots;		/* see subprog_take_slots() */
	s16 off;		/* the first one, from R10. The others are below it. */
	/* The insn releases a resource that the frame acquired */
	bool releases;
	u8 group;		/* enum bpf_pad_group */
	u8 reg;			/* the register that has the pointer plus 'delta' */
	s16 delta;
	/*
	 * In the first note of the call of a subprog that released a reference of the frame: the
	 * register that had the pointer at the call, and BPF_RET_ZERO and BPF_RET_NONZERO of the
	 * returns on which it had released (take_r0) and had not (keep_r0).
	 */
	u8 take_arg: 3;
	u8 take_cond: 2;	/* enum bpf_pad_cond, see subprog_take_slots() */
	u8 take_r0: 2;
	u8 keep_r0: 2;
	/* The insn releases a reference of a caller of the frame, see took_ref_of_caller() */
	u8 for_caller: 1;
	/*
	 * A note of the first insn of a function: its call hands over the reference in R'src', and
	 * a store at the first insn fills the slot, see bpf_pad_note_entry()
	 */
	u8 entry: 1;
};

/* The plans and the notes of an insn in the snapshot of a pass, see bpf_pads_move() */
struct bpf_pads_moved {
	struct bpf_pad_plan *plans;
	struct bpf_pad_note *note;
};

struct loop_stack_entry {
	struct bpf_loop *loop;
	struct bpf_header_state *header_state;	/* see failing_path_trip() */
	/* How many times the state came back to the header. A join has the larger number. */
	u32 trip;
	/* The state that entered the loop. What comes back to the header is for that state. */
	u32 entry_id;
	u32 held_cnt;		/* when the state entered the loop */
	bool peeled;		/* in a peeled trip, not in the leftover */
	/* an xreg: how many times the program came back to the header */
	struct scalar trip_index;
	bool trip_widened;	/* it was moved to a threshold, or it does not grow */
	/*
	 * The trip index at which a jump that the state passed leaves the loop.
	 * Path-sensitive run: the bound that the jump on the iv saw.
	 */
	u64 exit_threshold;
	/* Path-sensitive run: the jump that tests the iv, the value it saw, the trips left */
	u32 iv_jump_idx;
	u64 iv_prev, trips_left;
};

/* The states of trip 0, 1, 2, 4, 8, ... are saved. A compare with them finds any period. */
static inline bool bpf_trip_is_saved(const struct loop_stack_entry *entry)
{
	return !(entry->trip & (entry->trip - 1));
}

#define LOOP_STACK_SIZE 16

/* state of the program:
 * type of all registers and stack info
 */
/* What an argument register had when a frame was called. All 0 if it is no such pointer. */
struct bpf_pad_arg {
	s16 off;
	u8 frame;
	bool stack;	/* a pointer to the stack of 'frame', at the constant offset 'off' */
};

struct bpf_func_state {
	struct bpf_reg_state regs[MAX_BPF_REG];
	/* equal in states that have a join, see bpf_same_join_key() */
	struct_group(join_key,
	/* index of call instruction that called into this func */
	int callsite;
	/* stack frame number of this function state from pov of
	 * enclosing bpf_verifier_state.
	 * 0 = main function, 1 = first callee.
	 */
	u32 frameno;
	/* subprog number == index within subprog_info
	 * zero == main subprog
	 */
	u32 subprogno;
	/*
	 * What was held at the entry of the frame and is still held. For references these are
	 * the first entry_refs of refs[]. What is released and acquired again does not count.
	 * This frame must release all the rest.
	 */
	u32 entry_refs;
	u32 entry_rcu_locks;
	u32 entry_preempt_locks;
	/* the sections of the state when the frame was called. A landing pad restores them. */
	u32 call_rcu_locks;
	u32 call_preempt_locks;
	struct bpf_retval_range callback_ret_range;
	bool in_callback_fn;
	bool in_async_callback_fn;
	bool in_exception_callback_fn;
	/*
	 * The helper invokes this callback under rcu_read_lock(), so the
	 * callback and its callees run in an RCU read-side critical section.
	 */
	bool in_rcu_callback_fn;
	/* parent_id of the args that are gone when this frame returns */
	u32 frame_id;
	/*
	 * Bit f: the frame, or a subprog that returned to it, released a lock or irq flags of
	 * frame f. If the frame returns, a store after its call clears the hidden slot. If not,
	 * the function of frame f gets no hidden slots for locks, see took_lock_of_caller().
	 */
	u32 took_locks;
	/*
	 * What R1-R5 had at the call of the frame, see bpf_pad_note_args(). irq_arg() finds here
	 * which argument had the address of irq flags that the frame returns with. The registers
	 * are dead by then and would not be compared, so this is in the join key.
	 */
	struct bpf_pad_arg call_args[MAX_BPF_FUNC_REG_ARGS];
	);
	bool no_stack_arg_load;
	/*
	 * A copy of the state was cancelled at an access to arena, and the frame has made no call
	 * and no store to the stack of a caller since, see check_arena_site()
	 */
	bool fault_edge;
	/*
	 * Per argument register: 1 + the index in refs[] of a reference of the caller that the
	 * call can hand over, see bpf_pad_handed_ref(). 0 if none. Not compared between states.
	 */
	u8 arg_refs[MAX_BPF_FUNC_REG_ARGS];
	/* bit per argument register: its pointer was not at offset 0, as a hidden slot has it */
	u8 args_off: 5;
	/*
	 * The argument register whose reference the frame, or a subprog that returned to it,
	 * released for its caller, 0 if none. Not compared either, see bpf_pad_states_meet().
	 */
	u8 took_arg: 3;
	/*
	 * Unique diagnostic identity for this function invocation. Frame depth is
	 * reused after returns, while this ID is preserved across state clones.
	 */
	u32 diag_frame_id;
	/* For callback calling functions that limit number of possible
	 * callback executions (e.g. bpf_loop) keeps track of current
	 * simulated iteration number.
	 * Value in frame N refers to number of times callback with frame
	 * N+1 was simulated, e.g. for the following call:
	 *
	 *   bpf_loop(..., fn, ...); | suppose current frame is N
	 *                           | fn would be simulated in frame N+1
	 *                           | number of simulations is tracked in frame N
	 */
	u32 callback_depth;
	/* Instructions processed in this frame and callees on the current path. */
	u32 insns_subtotal;
	/*
	 * Control-flow loop nesting at the current insn within this frame's
	 * subprogram (loops never cross subprogram boundaries).
	 */
	u32 loop_stack_cnt;

	/* The following fields should be last. See copy_func_state() */
	/* The state of the stack. Each element of the array describes BPF_REG_SIZE
	 * (i.e. 8) bytes worth of stack memory.
	 * stack[0] represents bytes [*(r10-8)..*(r10-1)]
	 * stack[1] represents bytes [*(r10-16)..*(r10-9)]
	 * ...
	 * stack[allocated_stack/8 - 1] represents [*(r10-allocated_stack)..*(r10-allocated_stack+7)]
	 */
	struct bpf_stack_state *stack;
	/* Size of the current stack, in bytes. The stack state is tracked below, in
	 * `stack`. allocated_stack is always a multiple of BPF_REG_SIZE.
	 */
	int allocated_stack;

	u16 out_stack_arg_cnt; /* Number of outgoing on-stack argument slots */
	struct bpf_reg_state *stack_arg_regs; /* Outgoing on-stack arguments */
	struct loop_stack_entry *loop_stack;
};

#define MAX_CALL_FRAMES 32
/* What the interpreter has stack for. A longer chain of calls requires the JIT. */
#define MAX_CALL_FRAMES_INTERP 16

/* Maximum number of bpf_reg_state objects that can exist at once */
#define MAX_STACK_ARG_SLOTS (MAX_BPF_STATIC_FUNC_ARGS - MAX_BPF_FUNC_REG_ARGS)
#define BPF_ID_MAP_SIZE ((MAX_BPF_REG + MAX_BPF_STACK_SLOTS + MAX_STACK_ARG_SLOTS) * \
			 MAX_CALL_FRAMES)

/* See equation.c */
struct bpf_equations {
	struct bpf_xreg_equation *xreg_equations;	/* the three tables are one allocation */
	struct bpf_sym_equation *sym_equations;
	struct scalar *syms;
	u32 xreg_equation_cnt, sym_equation_cnt, sym_cnt;
	u32 xreg_equation_cap, sym_equation_cap, sym_cap;
	bool normalized;	/* see normalize_equations() */
	bool infeasible;	/* the equations cannot hold: the program does not get here */
	bool needs_refine;	/* widened: the equations are not applied, see bpf_flow_next() */
	u32 clean_sym_cnt;	/* after the last bpf_equations_clean() */
};

/* 'unwound' of struct bpf_verifier_state: how the callee left when it did not return */
enum {
	/*
	 * With unwind_exit. The next insn is an unwind_goto, or the verifier adds one before it,
	 * see check_unwound_arrival().
	 */
	BPF_UNWOUND = 1,
	/* The same out of a callback. The next insn is the call of its helper once more. */
	BPF_UNWOUND_CB,
	/*
	 * It was cancelled and left with cancel_exit. The state takes no unwind_goto of the
	 * program: the verifier adds a cancel_goto, see check_unwound_arrival().
	 */
	BPF_CANCELLED,
	BPF_CANCELLED_CB,	/* the same out of a callback */
};

static inline bool bpf_unwound_cancelled(u8 unwound)
{
	return unwound == BPF_CANCELLED || unwound == BPF_CANCELLED_CB;
}

static inline bool bpf_unwound_cb(u8 unwound)
{
	return unwound == BPF_UNWOUND_CB || unwound == BPF_CANCELLED_CB;
}

/* The mark of a state whose callee was cancelled (@kernel) or left with unwind_exit */
static inline u8 bpf_unwound_mark(bool kernel, bool cb)
{
	if (kernel)
		return cb ? BPF_CANCELLED_CB : BPF_CANCELLED;
	return cb ? BPF_UNWOUND_CB : BPF_UNWOUND;
}

struct bpf_verifier_state {
	struct bpf_equations equations;
	/* call stack tracking */
	struct bpf_func_state *frame[MAX_CALL_FRAMES];
	/* Acquired reference states */
	struct bpf_reference_state *refs;
	u32 insn_idx;
	bool speculative;
	/*
	 * An xreg has no value: unreachable. Only a path-sensitive run drops such a state.
	 * The run also sets it when it is out of frames.
	 */
	bool infeasible;
	/* an error only in a leftover, see check_held_in_leftover() */
	bool holds_too_much;
	u32 max_held_cnt;	/* when it first held too much */
	/* the loops that made an xreg of data_deps imprecise, see bpf_loop.suspect_bit */
	u64 suspect_loops;

	/* equal in states that have a join, see bpf_same_join_key(). No holes. */
	struct_group(join_key,
	struct_group(held,
	void *active_lock_ptr;
	u32 acquired_refs;
	u32 active_locks;
	u32 active_preempt_locks;
	u32 active_rcu_locks;
	u32 active_irq_id;
	u32 active_lock_id;
	);
	u32 curframe;
	bool in_sleepable;
	u8 unwound;	/* BPF_UNWOUND, BPF_CANCELLED or a _CB form: the callee did not return */
	/*
	 * A function that is verified on its own changed packet data. Its callers
	 * and their packet pointers are not in the state, see bpf_flow_return().
	 */
	bool changed_pkt_data;
	/*
	 * The same for non-owning references: the function invalidated them while a lock stayed
	 * held, which may be a lock of its caller.
	 */
	bool invalidated_non_owning;
	);
	/* Not zero in a function that is verified on its own, see bpf_flow_call() */
	u32 instance_id;

	/* The insn that the state comes from, -1 if no instructions have been executed yet. */
	u32 last_insn_idx;
	/* its part of env->mem */
	u32 bytes;
};

/* Number of BPF_REG_SIZE stack slots tracked for the frame so far. */
static inline u32 bpf_stack_nr_slots(const struct bpf_func_state *frame)
{
	return frame->allocated_stack / BPF_REG_SIZE;
}

/*
 * Stack slot @spi of @frame, covering bytes [fp - (spi + 1) * 8, fp - spi * 8).
 * The caller must ensure spi < bpf_stack_nr_slots(frame), see grow_stack_state().
 */
static inline struct bpf_stack_state *bpf_stack_slot(const struct bpf_func_state *frame, u32 spi)
{
	return &frame->stack[spi];
}

/* The state in which a path started a trip, see failing_path_trip() */
struct bpf_header_state {
	struct bpf_verifier_state st;
	u32 refcnt;
};

static inline struct bpf_reg_state *
bpf_get_spilled_reg(int slot, struct bpf_func_state *frame, u32 mask)
{
	struct bpf_stack_state *ss;

	if (slot >= bpf_stack_nr_slots(frame))
		return NULL;
	ss = bpf_stack_slot(frame, slot);
	if ((1 << ss->slot_type[BPF_REG_SIZE - 1]) & mask)
		return &ss->spilled_ptr;
	return NULL;
}

static inline struct bpf_reg_state *
bpf_get_spilled_stack_arg(int slot, struct bpf_func_state *frame)
{
	if (slot < frame->out_stack_arg_cnt &&
	    frame->stack_arg_regs[slot].type != NOT_INIT)
		return &frame->stack_arg_regs[slot];
	return NULL;
}

/*
 * The function that is verified on its own has no caller to look at. Its incoming arguments
 * are in stack_arg_regs of frame 0 until it is done with loading them. Until then it has
 * no outgoing arguments.
 */
static inline bool bpf_stack_args_are_incoming(const struct bpf_func_state *frame)
{
	return !frame->frameno && !frame->no_stack_arg_load;
}

/* Stack argument @i of @frame to compare with @other or NULL: incoming ones are not outgoing */
static inline const struct bpf_reg_state *
bpf_stack_arg(const struct bpf_func_state *frame, const struct bpf_func_state *other, u32 i)
{
	if (i >= frame->out_stack_arg_cnt ||
	    (bpf_stack_args_are_incoming(frame) && !bpf_stack_args_are_incoming(other)))
		return NULL;
	return &frame->stack_arg_regs[i];
}

/* Iterate over 'frame', setting 'reg' to either NULL or a spilled register. */
#define bpf_for_each_spilled_reg(iter, frame, reg, mask)			\
	for (iter = 0, reg = bpf_get_spilled_reg(iter, frame, mask);		\
	     iter < bpf_stack_nr_slots(frame);				\
	     iter++, reg = bpf_get_spilled_reg(iter, frame, mask))

/* Iterate over 'frame', setting 'reg' to either NULL or a spilled stack arg. */
#define bpf_for_each_spilled_stack_arg(iter, frame, reg)               \
	for (iter = 0, reg = bpf_get_spilled_stack_arg(iter, frame);   \
	     iter < frame->out_stack_arg_cnt;                          \
	     iter++, reg = bpf_get_spilled_stack_arg(iter, frame))

#define bpf_for_each_reg_in_vstate_mask(__vst, __state, __reg, __stack, __mask, __expr)   \
	({                                                               \
		struct bpf_verifier_state *___vstate = __vst;            \
		int ___i, ___j;                                          \
		for (___i = 0; ___i <= ___vstate->curframe; ___i++) {    \
			struct bpf_reg_state *___regs;                   \
			__state = ___vstate->frame[___i];                \
			___regs = __state->regs;                         \
			__stack = NULL;                                  \
			for (___j = 0; ___j < MAX_BPF_REG; ___j++) {     \
				__reg = &___regs[___j];                  \
				(void)(__expr);                          \
			}                                                \
			bpf_for_each_spilled_reg(___j, __state, __reg, __mask) { \
				if (!__reg)                              \
					continue;                        \
				__stack = bpf_stack_slot(__state, ___j); \
				(void)(__expr);                          \
			}                                                \
			__stack = NULL;                                  \
			bpf_for_each_spilled_stack_arg(___j, __state, __reg) { \
				if (!__reg)                              \
					continue;                        \
				(void)(__expr);                          \
			}						 \
		}                                                        \
		(void)__stack;                                           \
	})

/* Invoke __expr over regsiters in __vst, setting __state and __reg */
#define bpf_for_each_reg_in_vstate(__vst, __state, __reg, __expr)		\
	({									\
		struct bpf_stack_state * ___stack;                        	\
		(void)___stack;							\
		bpf_for_each_reg_in_vstate_mask(__vst, __state, __reg, ___stack,\
						1 << STACK_SPILL, __expr);	\
	})

struct bpf_loop_inline_state {
	unsigned int initialized:1; /* set to true upon first entry */
	unsigned int fit_for_inline:1; /* true if callback function is the same
					* at each call and flags are always zero
					*/
	u32 callback_subprogno; /* valid when fit_for_inline is true */
};

/* pointer and state for maps */
struct bpf_map_ptr_state {
	struct bpf_map *map_ptr;
	bool poison;
	bool unpriv;
};

/* Possible states for alu_state member. */
#define BPF_ALU_SANITIZE_SRC		(1U << 0)
#define BPF_ALU_SANITIZE_DST		(1U << 1)
#define BPF_ALU_NEG_VALUE		(1U << 2)
#define BPF_ALU_NON_POINTER		(1U << 3)
#define BPF_ALU_IMMEDIATE		(1U << 4)
#define BPF_ALU_SANITIZE		(BPF_ALU_SANITIZE_SRC | \
					 BPF_ALU_SANITIZE_DST)

/*
 * An array of BPF instructions.
 * Primary usage: return value of bpf_insn_successors.
 */
struct bpf_iarray {
	int cnt;
	u32 items[];
};

/*
 * Make room for entry 'cnt' of a table that has 'cnt' entries, return the new entry.
 * The table doubles: 1, 2, 4, 8, ... It is not a stack: 'cnt' never goes down.
 */
#define bpf_table_next(tab, cnt)							\
	({										\
		typeof(tab) __tab = (tab);						\
		size_t __cap = 2 * (size_t)(cnt) ?: 1;					\
		if (!((cnt) & ((cnt) - 1)))						\
			__tab = kvrealloc(__tab, array_size(__cap, sizeof(*__tab)),	\
					  BPF_VERIFIER_GFP);				\
		__tab ? &((tab) = __tab)[cnt] : NULL;					\
	})

/* key -> number of an entry of a table */
struct bpf_index {
	struct bpf_index_slot {
		u64 key;
		u32 next_val;	/* value + 1, 0 if the slot is free */
	} *slots;
	u32 cnt;
	u8 bits;
};

int bpf_index_find(const struct bpf_index *index, u64 key);
int bpf_index_add(struct bpf_index *index, u64 key, u32 val);

/* A graph of calls. The nodes are subprogs, and behind them what stands for a set of subprogs. */
struct bpf_call_graph {
	u32 cnt;	/* nodes */
	u32 edge_cnt;
	u32 *callee;	/* node s calls callee[first[s]] .. callee[first[s + 1] - 1] */
	u32 *first;
	/* see bpf_call_graph_sort() */
	u32 *postorder;
	u32 *order;
	u32 *cycle;
	u16 *marks;	/* of the user of the graph */
	u32 next;	/* nodes that have 'first' */
};

#define bpf_for_each_callee(cg, s, j)							\
	for (u32 ___e = (cg)->first[s];							\
	     ___e < (cg)->first[(s) + 1] && ({ j = (cg)->callee[___e]; 1; }); ___e++)

int bpf_call_graph_init(struct bpf_call_graph *cg, u32 cnt);
int bpf_call_graph_add(struct bpf_call_graph *cg, u32 caller, u32 callee);
void bpf_call_graph_sort(struct bpf_call_graph *cg, u16 skip);
bool bpf_call_graph_recursive(const struct bpf_call_graph *cg, u32 s);
void bpf_call_graph_mark_callees(struct bpf_call_graph *cg, u16 mask);
void bpf_call_graph_mark_callers(struct bpf_call_graph *cg, u16 mask, u16 skip);
void bpf_call_graph_free(struct bpf_call_graph *cg);

#define iarray_for_each(item, arr)						\
	for (int ___idx = 0;							\
	     ___idx < (arr)->cnt && ({ item = (arr)->items[___idx]; 1; });	\
	     ___idx++)

#define MAX_BACKEDGES 16

struct bpf_backedge {
	int from;
	/* the nearest conditional jump of the loop that dominates 'from' and leaves it, or -1 */
	int latch;
};

/* Calls of a callback and recursive calls go around like the body of a loop does */
enum bpf_loop_kind {
	BPF_LOOP_JUMPS,
	BPF_LOOP_CALLBACK,	/* the header is the call of the helper */
	/* the header is the first insn of the first function of the cycle */
	BPF_LOOP_RECURSION,
};

/* What a pass finds about a loop */
struct bpf_loop_per_pass {
	bool needs_guard;	/* see bpf_flow_needs_guard() */
	bool no_guard_edges;	/* a state did not take the edges of may_goto */
	bool has_leftover;	/* the peeled trips were not enough */
	bool peel_pruned;	/* see flow_prune_peeled() */
	/* a check failed in a state that the loop kept apart, with no other suspect */
	bool has_unproven;
	bool starves, starved;	/* see charge_loops() */
	u32 last_peeled_trip;	/* see flow_keep_peeled() */
	u32 peeled_cnt;		/* trips that the pass peeled */
	u64 cost;		/* for the states that the loop keeps apart */
};

struct bpf_loop {
	enum bpf_loop_kind kind;
	u32 header;
	/* in bpf_verifier_state.suspect_loops. Loops with the same bit are suspects together. */
	u64 suspect_bit;
	struct bpf_backedge backedges[MAX_BACKEDGES];
	int exit_to;		/* where the first edge that leaves the loop goes, or -1 */
	int backedges_cnt;
	bool irreducible;
	bool backedges_overflow;
	/* every trip goes through an insn that stops the loop, see flow_is_bound() */
	bool rt_bounded;
	/* insns in the loop, nested loops included */
	u32 nr_insns;

	/* What one pass gives to the next pass. Up to @steps: see flow_reset_loop() */
	struct_group_tagged(bpf_loop_precision, precision,
	u32 peel_cnt;		/* trips before the leftover */
	/* while bpf_loop_per_pass.cost is not above @budget: */
	u64 budget;
	u32 max_peel_cnt;	/* peel up to this trip */
	bool peeled_apart;	/* the join rule holds for states that start a peeled trip */
	bool disjoint_apart;	/* disjoint values in data_deps stay apart, also in the leftover */
	bool no_peel_prune;	/* a larger earlier trip does not prune, see flow_prune_peeled() */
	);
	struct bpf_loop_precision undo;	/* before the last partition */
	struct bpf_loop_precision kept;	/* see keep_precision() */
	struct bpf_loop_precision good;	/* see bpf_restore_precision() */
	struct bpf_loop_per_pass last_pass;	/* the last pass whose partition was kept */
	/* to peel all trips, estimated from a partition that was over its budget */
	u64 full_peel_cost;
	u16 tried;		/* bits of PARTITION_*, with this budget */
	bool partitioned;	/* the last partition was for this loop */
	bool peeled_joined;	/* at the start of a peeled trip, against the join rule */
	bool changed;		/* see flow_forget_loop() */
	bool guard_is_cause;	/* scratch of bpf_pads_note_causes(): its exits are causes */
	bool guarded;		/* states take the edges of may_goto */
	bool was_infinite;	/* at the start of the last path-sensitive run */
	bool infinite;		/* see failing_path_trip() */
	bool infinite_is_guess;	/* see fast_forward_trips() */
	bool no_first_trips_guess;	/* a state had no trip count, @steps can be wrong */
	struct bpf_loop_steps *steps;	/* see bpf_guess_first_trips() */
	struct bpf_iv_threshold *iv_thresholds;	/* where an iv can stop, see equation_join.c */
	u32 iv_threshold_cnt, iv_threshold_cap;
	u32 leftover_epoch;	/* how many leftovers started */
	u64 exit_trip;		/* the trip in which the loop can end, 0 if it is not known */
	/* they move with the trip index, or only at first, see bpf_note_linear_xregs() */
	DECLARE_BITMAP(linear_xregs, MAX_BPF_XREG);
	DECLARE_BITMAP(nonlinear_xregs, MAX_BPF_XREG);
	struct bpf_loop_per_pass this_pass;
	/* sorted constants of the loop, the largest and the smallest constant that an insn adds */
	s64 *thresholds;
	u32 threshold_cnt, threshold_cap;
	s32 max_step, min_step;
};

static inline bool bpf_loop_has_budget(const struct bpf_loop *loop)
{
	return loop->this_pass.cost <= loop->budget;
}

/* A partition for a loop ends when a state that it kept apart is unproven */
static inline bool bpf_loop_partition_is_active(const struct bpf_loop *loop)
{
	return bpf_loop_has_budget(loop) && !(loop->partitioned && loop->this_pass.has_unproven);
}

struct bpf_insn_aux_data {
	/* What a pass writes for the rewrite of the insn. Each pass starts from the snapshot. */
	struct_group_tagged(bpf_insn_fixups, fixups,
	union {
		enum bpf_reg_type ptr_type;	/* pointer type for load/store insns */
		struct bpf_map_ptr_state map_ptr_state;
		u32 alu_limit;			/* limit for add/sub register with pointer */
		struct {
			u32 map_index;		/* index into used_maps[] */
			u32 map_off;		/* offset from value base address */
		};
		struct {
			enum bpf_reg_type reg_type;	/* type of pseudo_btf_id */
			union {
				struct {
					struct btf *btf;
					u32 btf_id;	/* btf_id for struct typed var */
				};
				u32 mem_size;	/* mem_size for non-struct typed var */
			};
		} btf_var;
		/* if instruction is a call to bpf_loop this field tracks
		 * the state of the relevant registers to make decision about inlining
		 */
		struct bpf_loop_inline_state loop_inline_state;
	};
	union {
		/* remember the size of type passed to bpf_obj_new to rewrite R1 */
		u64 obj_new_size;
		/* remember the offset of node field within type to rewrite */
		u64 insert_off;
		/* {this,per}_cpu_ptr() with prog percpu alloc */
		u64 call_with_percpu_alloc_ptr;
		u64 call_num;	/* any of these, or the offset of a refcount */
	};
	struct btf_struct_meta *kptr_struct_meta;
	u64 suspect_loops; /* of the states that got here */
	u64 map_key_state; /* constant (32 bit) key tracking for maps */
	int ctx_field_size; /* the ctx field size for load insn, maybe 0 */
	u32 seen; /* this insn was processed by the verifier at env->check_cnt */
	u64 nospec:1; /* do not execute this instruction speculatively */
	u64 nospec_result:1; /* result is unsafe under speculation, nospec must follow */
	u64 zext_dst:1; /* this insn zero extends dst reg */
	u64 needs_zext:1; /* alu op needs to clear upper bits */
	u64 prevent_zext:1; /* alu op cannot be zext (already used with 64-bit scalars) */
	u64 non_sleepable:1; /* helper/kfunc may be called from non-sleepable context */
	u64 cast_arena:1; /* addr_space_cast of an address in arena */
	u64 cast_mov:1; /* addr_space_cast of a pointer that is not in arena, it's a move */
	u64 loop_guard:1; /* may_goto is added in front of this instruction */
	u64 needs_guard:1; /* these two: of the loop header, see bpf_flow_note_guards() */
	u64 no_guard_edges:1;
	u64 speculative_first:1; /* a speculative state came to it first */
	u64 call_recorded:1; /* see record_call_fixup() */
	u64 pessimized:1; /* see bpf_partition_for_pessimized() */
	u64 alu_state:5; /* used in combination with alu_limit */
	/* true if STX or LDX instruction is a part of a spill/fill
	 * pattern for a bpf_fastcall call.
	 */
	u64 fastcall_pattern:1;
	/* for CALL instructions, a number of spill/fill pairs in the
	 * bpf_fastcall pattern.
	 */
	u64 fastcall_spills_num:3;
	u64 arg_prog:4;
	/*
	 * What a load found, on any path: an __arena pointer member of a
	 * kernel struct, which arena_member_fixup() rewrites, one that is
	 * __nullable as well, or anything else through any pointer.
	 */
	u64 arena_member:1;
	u64 arena_member_nullable:1;
	u64 non_arena_load:1;
	u64 indirect_target:1; /* if it is an indirect jump target */
	u64 non_stack_access:1; /* instruction can access non-stack memory */
	u64 maybe_misaligned:1; /* an atomic insn, the alignment of its base is unknown */
	/* a subprog returned here without a pointer to release, and its R0 may not be 0 */
	u64 call_brings_nothing:1;
	/* An access to arena, see check_arena_site() */
	u64 fault_skips:1; /* a fault is skipped: its subprog cannot be cancelled */
	u64 fault_empty:1; /* in this pass a state that holds nothing passed without a record */
	u64 fault_unwinds:1; /* in the final program a fault goes to 'fault_pad' of the subprog */
	u64 unwind_goto_follows:1; /* the verifier added an unwind_goto after the insn */
	u64 cancel_goto_follows:1; /* the verifier added a cancel_goto after the insn */
	);

	/* what one pass gives to the next pass, see bpf_flow_new_pass() */
	u32 non_speculative_first:1; /* speculative states end here, their fixups did not fit */
	u32 acquires:1; /* a reference or a lock */
	u32 releases:1;
	u32 fault_full:1; /* an access to arena: its plan records every state */

	/* below flags are initialized once */
	u32 bb_end:1; /* last instruction of a basic block */
	u32 guard_place:1; /* it is the place for may_goto if the loop needs one */
	/* a may_goto that jumps over nothing but may_gotos: bpf_opt_remove_nops() removes it */
	u32 may_goto_nop:1;
	/* true if instruction is a call to a helper function that
	 * accepts callback function as a parameter.
	 */
	u32 calls_callback:1;
	/* the helper or kfunc calls its callback before it returns */
	u32 calls_sync_cb:1;
	/* the callee can call bpf_may_goto_clear_cnt() */
	u32 may_dump_stack:1;
	/* true if some jump or call instruction targets this instruction */
	u32 jump_target:1;
	/* it can read or write the frame of a caller, in a call with a known callee */
	u32 reads_outer:1;
	u32 writes_outer:1;
	/*
	 * Per-instruction summary of stack slots in the current frame
	 * that this instruction may write, may read, and that are live before it.
	 */
	DECLARE_BITMAP(may_write_mask, MAX_BPF_STACK_SLOTS);
	DECLARE_BITMAP(may_read_mask, MAX_BPF_STACK_SLOTS);
	DECLARE_BITMAP(live_stack_before, MAX_BPF_STACK_SLOTS);
	u16 stack_ptrs; /* bitmask of regs that may hold a frame pointer here (arg_track) */

	unsigned int orig_idx; /* original instruction index, initialized once */
	u32 thresholds_epoch;	/* see bpf_collect_iv_thresholds() */
	u8 iv_operand;		/* the operand of the jump that tests the iv, + 1 */
	/* registers alive before this instruction. */
	u16 live_regs_before;
	/* those of them whose upper half is alive */
	u16 live_hi32_before;
	/*
	 * Registers that it reads and writes. The arguments of a static function and of callx
	 * are not in @use_regs. The bits above r10 are not valid.
	 */
	u16 use_regs, def_regs;
	u16 needs_ptr_regs;	/* see bpf_note_needs_ptr() */
	/*
	 * Bitmask of R0-R9 that hold known values at this instruction.
	 * const_reg_mask: scalar constants that fit in 32 bits.
	 * const_reg_map_mask: map pointers, val is map_index into used_maps[].
	 * const_reg_subprog_mask: subprog pointers, val is subprog number.
	 * const_reg_vals[i] holds the 32-bit value for register i.
	 * Populated by compute_const_regs() pre-pass.
	 */
	u16 const_reg_mask;
	u16 const_reg_map_mask;
	u16 const_reg_subprog_mask;
	u32 const_reg_vals[10];
	/*
	 * Header index of the innermost loop containing this instruction, -1 if none.
	 * For a loop header, identifies the parent loop instead.
	 */
	s32 loop_header;
	/*
	 * bpf_iter_*_next(): the innermost loop around it that counted on it and that it doesn't
	 * stop, -1 if none was found. It doesn't stop the loops around that one either.
	 */
	s32 not_stopped;
	/* additional information about the loop if this instruction is a loop header */
	struct bpf_loop *loop;
	/* the call of a callback, or the first insn of a recursive function */
	struct bpf_loop *callback_loop, *recursion_loop;
	/* the plans of the sites at this insn that the pass has reached, and its notes */
	struct bpf_pad_plan *pad_plans;
	struct bpf_pad_note *pad_note;
};

/*
 * Longest line the verifier log can carry: tmp_str_buf, see
 * TMP_STR_BUF_LEN, plus its prefix.
 */
#define BPF_VERIFIER_TMP_LOG_SIZE	2048

struct bpf_verifier_log {
	/* Logical start and end positions of a "log window" of the verifier log.
	 * start_pos == 0 means we haven't truncated anything.
	 * Once truncation starts to happen, start_pos + len_total == end_pos,
	 * except during log reset situations, in which (end_pos - start_pos)
	 * might get smaller than len_total (see bpf_vlog_reset()).
	 * Generally, (end_pos - start_pos) gives number of useful data in
	 * user log buffer.
	 */
	u64 start_pos;
	u64 end_pos;
	char __user *ubuf;
	u32 level;
	u32 len_total;
	u32 len_max;
	char kbuf[BPF_VERIFIER_TMP_LOG_SIZE];
};

#define BPF_LOG_LEVEL1	1
#define BPF_LOG_LEVEL2	2
#define BPF_LOG_STATS	4
#define BPF_LOG_FIXED	8
#define BPF_LOG_LEVEL	(BPF_LOG_LEVEL1 | BPF_LOG_LEVEL2)
#define BPF_LOG_MASK	(BPF_LOG_LEVEL | BPF_LOG_STATS | BPF_LOG_FIXED)
#define BPF_LOG_KERNEL	(BPF_LOG_MASK + 1) /* kernel internal flag */
#define BPF_LOG_MIN_ALIGNMENT 8U
#define BPF_LOG_ALIGNMENT 40U

static inline bool bpf_verifier_log_needed(const struct bpf_verifier_log *log)
{
	return log && log->level;
}

struct bpf_log_attr {
	char __user *ubuf;
	u32 size;
	u32 level;
	u32 offsetof_true_size;
	bpfptr_t uattr;
};

int bpf_log_attr_init(struct bpf_log_attr *log, u64 log_buf, u32 log_size, u32 log_level,
		      u32 offsetof_log_true_size, bpfptr_t uattr, struct bpf_common_attr *common,
		      bpfptr_t uattr_common, u32 size_common);
struct bpf_verifier_log *bpf_log_attr_create_vlog(struct bpf_log_attr *attr_log,
						  struct bpf_common_attr *common, bpfptr_t uattr,
						  u32 size);
int bpf_log_attr_finalize(struct bpf_log_attr *attr, struct bpf_verifier_log *log);

/*
 * A pointer to a static subprog in the value of a frozen read-only array map:
 * a 64-bit value that is the offset in bytes of the first instruction of
 * the subprog in the program.
 */
struct bpf_func_ptr {
	struct bpf_map *map;
	u32 map_off;		/* offset of the pointer in the value of the map */
	u32 orig_off;		/* what the map has: the first instruction of the subprog */
	u32 xlated_off;		/* the same after instructions were patched and removed */
};

/* the subprog that a bpf_func_ptr pointed to was removed as dead code */
#define BPF_FUNC_PTR_DELETED ((u32)-1)

enum priv_stack_mode {
	PRIV_STACK_UNKNOWN,
	NO_PRIV_STACK,
	PRIV_STACK_ADAPTIVE,
};

/* The most that the frames of a call chain take in the stack in arena */
#define BPF_ARENA_STACK_MAX (32 << 10)

struct bpf_subprog_info {
	const char *name; /* name extracted from BTF */
	u32 start; /* insn idx of function entry point */
	u32 linfo_idx; /* The idx to the main_prog->aux->linfo */
	u32 postorder_start; /* The idx to the env->cfg.insn_postorder */
	/*
	 * Index of one of the BPF_EXIT instructions in this subprogram, of a
	 * call of bpf_throw() when it has none, or U32_MAX.
	 */
	u32 exit_idx;
	u32 callx_edge; /* 1 + the first of its env->callx_edges, 0 if none */
	struct bpf_iarray *jt; /* jump table shared by all gotox of this subprogram */
	u32 deepest_insn; /* the insn that set stack_depth */
	u32 first_exit; /* see bpf_flow_exit() */
	u32 main; /* 1 + index in env->mains, 0 if it's not a main prog */
	u8 prologue_len;
	bool has_epilogue: 1;
	/* what a main prog asks of the place where it is attached */
	u32 max_ctx_offset;
	u32 max_tp_access;
	u16 stack_depth; /* max. stack depth used by this function */
	u16 stack_extra;
	u16 arena_stack_depth; /* size of the frame in the stack in arena */
	u32 cycle; /* the first subprog of its cycle of the call graph, 0 if it is on none */
	/*
	 * The hidden words of its frame, as offsets from R10. 0: it has none.
	 * The value word: its landing pads keep the value there over their calls.
	 */
	s16 value_off;
	/*
	 * The pending word: an argument waits there over the call of a subprog, the address of irq
	 * flags that the subprog saves or a pointer that it releases, see bpf_pad_note_return()
	 */
	s16 pend_off;
	u32 insns_total;
	u32 insns_self;
	/* offsets in range [stack_depth .. fastcall_stack_off)
	 * are used for bpf_fastcall spills and fills.
	 */
	s16 fastcall_stack_off;
	bool has_tail_call: 1;
	bool might_throw: 1; /* it calls bpf_throw(), or what it calls does, see may_not_return() */
	/*
	 * It has an unwind_exit, or a landing pad of it leaves with one, see
	 * bpf_mark_subprogs_that_unwind(). A main prog has the bit for such a site, for freplace.
	 */
	bool can_unwind: 1;
	/* the same for cancel_exit: it has a site at which the kernel cancels it */
	bool can_cancel: 1;
	bool recursive: 1; /* on a cycle of the call graph */
	bool in_recursion: 1; /* recursive, or a recursive subprog gets to it */
	bool addr_taken: 1; /* callx calls nothing else */
	bool via_callx: 1; /* callx calls it */
	bool tail_call_reachable: 1;
	bool has_ld_abs: 1;
	bool is_cb: 1;
	bool is_async_cb: 1;
	bool is_exception_cb: 1;
	bool in_exception_cb: 1; /* it is the exception callback, or the callback can reach it */
	/* bpf_loop() or bpf_for_each_map_elem() call it in a loop */
	bool is_loop_cb: 1;
	/* another helper or a kfunc calls it */
	bool is_other_cb: 1;
	/* a helper or a kfunc calls it, not counting a bpf_loop() that was inlined */
	bool called_by_kernel: 1;
	/* it keeps the state of may_goto in the cpu register */
	bool may_goto_in_reg: 1;
	/* a call insn or callx calls it */
	bool is_called: 1;
	bool args_cached: 1;
	/* true if the return value is passed in the R0:R2 register pair */
	bool ret_reg_pair: 1;
	/* true if bpf_fastcall stack region is used by functions that can't be inlined */
	bool keep_fastcall_stack: 1;
	/*
	 * Its bpf_fastcall spills are removed, but their slots stay in the frame, because the
	 * hidden words are below them, see check_max_stack_depth()
	 */
	bool fastcall_spills_gone: 1;
	bool changes_pkt_data: 1;
	bool might_sleep: 1;
	bool uses_arena_sp: 1;
	/* the main program or a callback, it takes a stack in arena */
	bool arena_stack_entry: 1;
	u8 arg_slot_cnt:4;

	enum priv_stack_mode priv_stack_mode;
	struct bpf_subprog_arg_info args[MAX_BPF_FUNC_ARGS];
	/*
	 * Static subprog: the number of arguments on the stack is the highest slot that
	 * the code loads. BTF describes the source. The compiler may pass something else:
	 * a hidden pointer to the result, a pair in two registers, no dead arguments.
	 */
	bool stack_args_from_code: 1;
	/* it releases what its caller holds, so it's verified in the context of such caller */
	bool releases_inherited: 1;
	/* it loads the end of the packet from the context */
	bool loads_pkt_end: 1;
	/* a call of it was verified on its own: its insns are not in insns_total of the caller */
	bool on_its_own: 1;
	/*
	 * It can leave with unwind_exit and cancel_exit: the verifier adds the gotos that its calls
	 * lack. Not if a helper without an unwind label calls it, see subprog_cannot_unwind().
	 */
	bool bail_unwinds: 1;
	/* bail_unwinds as it was before the first pass, see check_funcs() */
	bool bail_unwinds_at_first: 1;
	/* a main prog that is not checked again gets to it, see check_proven_mains() */
	bool proven: 1;
	/* a call of the global subprog took it for one that does not unwind, or is not cancelled */
	bool call_skips_unwind: 1;
	bool call_skips_cancel: 1;
	bool leaves_unexpected: 1; /* and it does */
	/*
	 * It has an unwind_exit, or a state left it with unwind_exit in this pass, or is expected
	 * to, see mark_unwind_above(). For a global subprog the bit goes to the next pass.
	 */
	bool did_unwind: 1;
	/* the same for a cancellation of one of its frames, in this pass or expected */
	bool did_cancel: 1;
	/*
	 * It did so at a site with no other way out, see bpf_pads_must_unwind(). A fault in arena
	 * and a may_goto of the program have one: in a stuck subprog the fault is skipped and the
	 * may_goto jumps.
	 */
	bool must_unwind: 1;
	bool must_cancel: 1;
	/* it did so at a site that the program keeps for sure, see site_is_certain() */
	bool unwinds_for_sure: 1;
	bool cancels_for_sure: 1;
	/*
	 * soft_unwinds: in this pass a frame of it was cancelled at a may_goto of the program or at
	 * an access to arena.
	 * stuck: it cannot be cancelled. In all its frames, in this pass and in every later one, a
	 * may_goto of the program jumps and a fault in arena is skipped, see stuck_frame_calls().
	 */
	bool soft_unwinds: 1;
	bool stuck: 1;
	/* how it was found to be stuck, enum bpf_stuck_by, and at which insn. For the log. */
	u8 stuck_by;
	u32 stuck_insn;
	/*
	 * 'pad_skip_gen' of the env when bpf_pad_skip_faults() walked the subprog and the subprogs
	 * that were cancelled below it. While the two are equal, all of them are marked stuck.
	 */
	u32 skip_gen;
	/*
	 * In this pass a frame of it made a call that did not mark the callee stuck. If the subprog
	 * is marked stuck later, the pass is repeated, see stuck_frame_calls().
	 */
	bool made_calls: 1;
	/* scratch of bpf_pads_note_causes(): its insns are searched for causes of the error */
	bool below_conflict: 1;
	/*
	 * In this pass the verifier merged states in a callee of it that differ in which
	 * references the arguments of the call had, see bpf_pad_states_meet()
	 */
	bool arg_refs_differ: 1;
	/* where it is cancelled or unwinds, callees included: bits by enum bpf_site_kind */
	u16 left_at;
	/* in this pass it cannot have hidden slots for these groups, bits by enum bpf_pad_group */
	u8 no_slots: 4;
	/* the groups that it has hidden slots for. Each bpf_pads_settle() decides again. */
	u8 slots: 4;
	/*
	 * Bits by argument register, R1 first, see bpf_pad_handed_ref().
	 * releases_args: it, or a function below it, released a reference that its caller held and
	 * passed in the register, in some pass so far.
	 * asks_args: of those, the arguments that the last pass with an error wants handed over.
	 * owns_args: its call hands the reference over, in every pass from now on.
	 */
	u8 releases_args;
	u8 asks_args;
	u8 owns_args;
	/* its hidden slots and words take that many words of 8 bytes below its stack */
	u8 hidden_words;
	/* stack_depth includes the hidden words, see bpf_stack_take_hidden_words() */
	bool hidden_in_depth: 1;
	u8 code_stack_args;
	/* the pad that releases nothing, for all accesses to arena with 'fault_unwinds'. 0: none */
	u32 fault_pad;
	u16 stack_arg_cnt; /* incoming + max outgoing */
	u16 max_out_stack_arg_cnt;
};

/*
 * The subprog can leave with cancel_exit: at a landing pad, or at the stack check that a recursive
 * subprog gets, see bpf_insert_recursion_checks(). Each call of it needs a cancel_goto.
 */
static inline bool bpf_subprog_cancels(const struct bpf_subprog_info *sub)
{
	return sub->can_cancel || (sub->recursive && sub->bail_unwinds);
}

/*
 * The subprog can leave with unwind_exit or with cancel_exit, so a helper that calls it needs an
 * unwind label, see check_cb_unwind(). A recursive subprog counts before it has such an insn: its
 * stack check gets one after the main pass.
 */
static inline bool bpf_subprog_unwinds(const struct bpf_subprog_info *sub)
{
	return sub->can_unwind || bpf_subprog_cancels(sub);
}

/* Mark @sub as stuck. The log names the first insn that marked it, see bpf_pads_log(). */
static inline void bpf_subprog_set_stuck(struct bpf_subprog_info *sub, enum bpf_stuck_by by,
					 u32 insn_idx)
{
	if (sub->stuck)
		return;
	sub->stuck = true;
	sub->stuck_by = by;
	sub->stuck_insn = insn_idx;
}

/* The stack depth of @sub with its hidden slots and words */
static inline u32 bpf_stack_depth_with_slots(const struct bpf_subprog_info *sub)
{
	return round_up(sub->stack_depth, BPF_REG_SIZE) + sub->hidden_words * BPF_REG_SIZE;
}

/*
 * The hidden words become part of the stack of @sub for good. They are below the slots of its
 * bpf_fastcall spills, so check_max_stack_depth() no longer cuts those slots off the frame.
 */
static inline void bpf_stack_take_hidden_words(struct bpf_subprog_info *sub)
{
	sub->stack_depth = bpf_stack_depth_with_slots(sub);
	sub->hidden_in_depth = true;
}

/*
 * How much stack the insns of the program use in @sub: without the hidden words, and without the
 * slots of removed bpf_fastcall spills, which stay in a frame that has hidden words below them
 */
static inline u32 bpf_stack_depth_of_prog(const struct bpf_subprog_info *sub)
{
	if (!sub->hidden_in_depth)
		return sub->stack_depth;
	if (sub->fastcall_spills_gone)
		return -sub->fastcall_stack_off;
	return sub->stack_depth - sub->hidden_words * BPF_REG_SIZE;
}

/* An entry of env->prog, which is attached like the first one, but see enter_main() */
struct bpf_main_prog {
	struct bpf_prog *prog;
	u32 subprog; /* until dead code is removed */
	int cancelled_retval;
};

static inline u16 bpf_in_stack_arg_cnt(const struct bpf_subprog_info *sub)
{
	if (sub->stack_args_from_code)
		return sub->code_stack_args;
	if (sub->arg_slot_cnt > MAX_BPF_FUNC_REG_ARGS)
		return sub->arg_slot_cnt - MAX_BPF_FUNC_REG_ARGS;
	return 0;
}

struct bpf_diag;
struct bpf_verifier_env;

struct bpf_id_pair {
	u32 old;
	u32 cur;
};

/*
 * At a join point each id is named after the xreg that has it, see bpf_renumber_ids().
 * The low bits give the origin of the id:
 *
 *  bpf_new_id()       an insn made it. It is renumbered at the end of the basic block.
 *  BPF_REF_ID()       it is held. The number comes from the index in refs[].
 *  BPF_XREG_ID()      the number comes from the first xreg that has it.
 *  BPF_RETURNED_ID()  a function on its own returned it. No xreg of the caller has it.
 *
 * A function on its own, see func_is_on_its_own(), and its waiting call have the same ids for
 * what is held. An exit state has the ranges of all calls of the instance. So such id shows
 * only what holds for all ranges: the same object. An argument with another id keeps the
 * frames of the caller, see arg_needs_caller().
 */
#define bpf_new_id(env)		(((env)->id_gen += 4) - 3)
#define BPF_REF_ID(i)		(((i) + 1) << 2)
#define BPF_XREG_ID(i)		((i) << 2 | 2)
#define BPF_RETURNED_ID(id)	((id) | 1)

/* @id is 0 or renumbered: BPF_REF_ID() or BPF_XREG_ID() */
static inline bool bpf_id_is_xreg(u32 id)
{
	return id & 2;
}

/* pointers to the packet with id @old are those with id @cur moved by @delta */
struct bpf_pkt_pair {
	u32 old;
	u32 cur;
	u64 delta;
	/* for a join */
	u32 type;
	u32 id;
};

struct bpf_idmap {
	u32 cnt;
	struct bpf_id_pair map[BPF_ID_MAP_SIZE];
};

struct bpf_liveness;

struct bpf_fd_array {
	union {
		struct bpf_map *map;
		struct btf *btf;
		unsigned long val;
	};
};

/* one deferred patch: insn 'off' is replaced by 'len' insns */
struct bpf_insn_patch {
	u32 off;
	u32 len;
	u32 start;		/* first insn of the patch in bpf_patch_list.insns */
	u32 target;		/* insn of the patch that jumps to 'off' land on */
	u32 self;		/* insn of the patch that stands for insn 'off' */
	u32 jmp;		/* 1 + insn of the patch that goes to insn 'jmp_to', 0 if none */
	u32 jmp_to;
	u32 jmp_back;		/* or to that many insns in front of the patch of it */
	u32 jmp2;		/* 1 + one more insn of the patch, which goes to 'jmp2_to' */
	u32 jmp2_to;
	u32 jmp3;		/* and a third one */
	u32 jmp3_to;
	struct bpf_insn orig;	/* the replaced insn when the patch was queued */
};

/*
 * Patches queued by a rewrite pass, applied together by
 * bpf_patch_list_commit() in O(prog->len + inserted insns).
 */
struct bpf_patch_list {
	struct bpf_insn_patch *patches;
	struct bpf_insn *insns;
	u32 cnt;
	u32 cap;
	u32 insn_cnt;
	u32 insn_cap;
};

/* the image of a program with the queued patches applied, see bpf_patch_list_build() */
struct bpf_patch_image {
	struct bpf_insn *insns;
	u32 *new_off;
	u32 *new_tgt;
	u32 *new_linfo;
	u32 *relaxed;		/* insn before patch_image_relax() -> insn after it */
	u32 cnt;
	u32 short_cnt;		/* insns before patch_image_relax() */
	u32 new_cnt;
	u32 nr_linfo;
	s32 grow;
	u32 bad;
	bool del;
};

/* Map an offset in the old program, which may be past its end. */
static inline u32 bpf_patch_image_remap(const struct bpf_patch_image *img,
					const u32 *map, u32 off)
{
	return off <= img->cnt ? map[off] : off + img->grow;
}

static inline bool bpf_patch_image_deleted(const struct bpf_patch_image *img, u32 off)
{
	return off < img->cnt && img->new_off[off] == img->new_off[off + 1];
}

struct bpf_insn *__bpf_patch_list_add(struct bpf_patch_list *pl,
				      const struct bpf_prog *prog, u32 off,
				      const struct bpf_insn *patch, u32 len);
int __bpf_patch_list_del(struct bpf_patch_list *pl, const struct bpf_prog *prog,
			 u32 off);
int __bpf_patch_list_insert(struct bpf_patch_list *pl, const struct bpf_prog *prog,
			    u32 off, const struct bpf_insn *insns, u32 cnt, bool behind);
void bpf_patch_list_jump(struct bpf_patch_list *pl, const struct bpf_insn *insn, u32 to, u32 back);
void bpf_patch_list_release(struct bpf_patch_list *pl);
int bpf_patch_list_build(const struct bpf_patch_list *pl, const struct bpf_prog *prog,
			 struct bpf_patch_image *img);
void bpf_patch_image_free(struct bpf_patch_image *img);
void bpf_patch_image_install(struct bpf_prog *prog, const struct bpf_patch_image *img);

/* single container for all structs
 * one verifier_env per bpf_check() call
 */
struct bpf_verifier_env {
	u32 insn_idx;
	u32 prev_insn_idx;
	struct bpf_prog *prog;		/* eBPF program being verified */
	const struct bpf_verifier_ops *ops;
	struct module *attach_btf_mod;	/* The owner module of prog->aux->attach_btf */
	struct bpf_main_prog *mains;
	u32 main_cnt, cur_main;
	struct bpf_verifier_stack_elem *head; /* stack of verifier states to be processed */
	bool strict_alignment;		/* perform strict pointer alignment checks */
	bool test_reg_invariants;	/* fail verification on register invariants violations */
	bool uses_arena_sp;		/* the program has insns with BPF_REG_ARENA_SP */
	bool replay;			/* the good pass, once more for the driver */
	bool path_sensitive;		/* no joins, see run_path_sensitive() */
	bool for_log;			/* the verdict is known, see do_check_all() */
	/*
	 * A call clears the hidden slot of a reference that its callee releases, see
	 * took_ref_of_caller(). try_more() turns it on when a hand-over does not make the program
	 * load.
	 */
	bool takes_refs;
	/* with takes_refs off, a callee released a reference that its call had in a register */
	bool could_take_refs;
	/*
	 * The last pass with an error had a landing pad that has no location for a reference,
	 * cannot tell whether it is held, or can call nothing that releases what the frame holds,
	 * see bpf_pads_note_causes(). Only then has try_more() more to try than a hand-over.
	 */
	bool ref_conflict;
	bool handed_back;		/* what was handed over was taken back, see try_more() */
	bool pass_again;		/* the pass is repeated, see pass_needs_restart() */
	bool fallthrough_first;		/* see find_failing_path() */
	bool run_has_guess;		/* see run_path_sensitive() */
	u32 failing_path_budget_shift;	/* see func_failing_path_budget() */
	u32 failing_path_max_trips;	/* see failing_path_trip() */
	u32 pass;			/* number of the pass, see do_check_all() */
	u32 pass_main;			/* the main prog that it checks */
	struct bpf_precision *precision;
	u64 cost, mem;			/* see bpf_check_limits() */
	u64 max_cost, max_mem;
	u64 hash_seed;			/* see bpf_hash_join_key() */
	u64 failing_path_budget, failing_path_max_cost;	/* see find_failing_path() */
	u64 pass_max_cost;		/* see bpf_undo_precision() */
	bool aborted;			/* a thaw does not take it back */
	bool no_mem;			/* a table cannot grow, see bpf_check_limits() */
	u32 pad_skip_gen;		/* see 'skip_gen' of struct bpf_subprog_info */
	/* the helpers and kfuncs whose unwind label was found, see check_cb_pad() */
	unsigned long cb_pads[8];
	u8 cb_pad_cnt;
	/* What a pass writes. Each pass starts from the snapshot. */
	struct_group_tagged(bpf_env_per_pass, per_pass,
	int err;			/* the first error */
	u32 err_insn;
	bool pessimized;		/* see bpf_partition_for_pessimized() */
	bool imprecise;			/* a state before the first error is imprecise */
	bool over_limit;		/* see bpf_check_limits() */
	bool too_deep;			/* see failing_path_trip() */
	bool run_over_budget;		/* in one of its functions, see find_failing_path() */
	bool restart;			/* see bpf_flow_next_is_no_bound() */
	bool guards_late;		/* see bpf_flow_needs_guard() */
	bool pads_late;			/* a global subprog unwinds: see settle_late_unwinds() */
	bool faults_late;		/* a site is not what it seemed: see check_arena_site() */
	bool pad_releases;		/* see release_frame_resources() */
	bool calls_joined;		/* see flow_may_add_instance() */
	bool joined_mem;		/* see join_plain_mem() */
	bool extra_values;		/* a state can have constants that no run has */
	bool new_linear_xreg;		/* see bpf_same_insns_unproven() */
	/* from here on: of all main progs */
	bool seen_direct_write;
	/* a register may point to the stack and is not PTR_TO_STACK, see bpf_reg_state::buf */
	bool seen_stack_slice;
	bool sleepable_async_cb;
	u32 id_gen;			/* used to generate unique reg IDs */
	u32 max_stack_depth;		/* maximum combined stack depth */
	u32 max_arena_stack_depth;	/* of all call chains */
	u32 loop_entry_cnt;		/* see loop_stack_entry.entry_id */
	);
	struct bpf_verifier_state *cur_state; /* current verifier state */
	struct bpf_map **used_maps;	/* array of map's used by eBPF program */
	struct btf_mod_pair *used_btfs;	/* array of BTF's used by BPF program */
	struct bpf_index used_index;	/* address of a map or BTF -> entry of these two */
	struct bpf_index kfunc_index;	/* see kfunc_key() */
	struct bpf_map **insn_array_maps; /* array of INSN_ARRAY map's to be relocated */
	u32 max_key_size;		/* of all used maps and their inner maps */
	u32 max_value_size;
	u32 used_map_cnt;		/* number of used maps */
	u32 used_btf_cnt;		/* number of used BTF objects */
	u32 insn_array_map_cnt;		/* number of used maps of type BPF_MAP_TYPE_INSN_ARRAY */
	int exception_callback_subprog;
	bool allow_ptr_leaks;
	/* Allow access to uninitialized stack memory. Writes with fixed offset are
	 * always allowed, so this refers to reads (with fixed or variable offset),
	 * to writes with variable offset and to indirect (helper) accesses.
	 */
	bool allow_uninit_stack;
	bool bpf_capable;
	bool bypass_spec_v1;
	bool bypass_spec_v4;
	/* a global function is verified for BPF_FUNC_CTX_NO_RCU_LOCK */
	bool no_rcu_read_lock;
	bool has_throw;			/* the program has a call of bpf_throw() */
	bool signature;
	u8 bug:1;			/* ends the load, see bpf_note_bug() */
	u8 log_level:7;			/* of the user */
	u32 insn_aux_data_len;
	struct bpf_insn_aux_data *insn_aux_data; /* array of per-insn state */
	struct bpf_patch_list patch_list;
	const struct bpf_line_info *prev_linfo;
	struct bpf_verifier_log log;
	struct bpf_diag *diag;
	struct bpf_func_proto bpf_subprog_scratch;
	struct bpf_subprog_info *subprog_info;
	/* subprog indices sorted in topological order: leaves first, callers last */
	int *subprog_topo_order;
	struct bpf_call_graph calls;	/* marks: see mark_pass_subprogs() */
	u32 pass_len;			/* insns of the marked subprogs */
	/*
	 * Pointers to static subprogs found in frozen read-only maps of the
	 * program, see resolve_func_ptrs(). Sorted by map and map_off.
	 */
	struct bpf_func_ptr *func_ptrs;
	u32 func_ptr_cnt;
	/* What a pointer that was read from a table of functions may point to. */
	struct bpf_func_set **func_sets;
	u32 func_set_cnt;
	struct bpf_index func_set_index;
	bool has_callx;
	/* What callx and helpers call, a list for each caller, see record_callx_edge() */
	struct bpf_callx_edge {
		u32 callee;
		u32 next;	/* 1 + the next edge of the caller, 0 if none */
	} *callx_edges;
	u32 callx_cnt;
	struct bpf_index callx_index;	/* of the pass */
	struct bpf_idmap idmap_scratch;
	struct bpf_pkt_pair *pkt_pairs;	/* of the two states that are compared or joined */
	u32 pkt_pair_cnt, pkt_pair_cap;
	struct {
		int *insn_state;
		int *insn_stack;
		/*
		 * vector of instruction indexes sorted in post-order, grouped by subprogram,
		 * see bpf_subprog_info->postorder_start.
		 */
		int *insn_postorder;
		int *postorder_nums;
		int cur_stack;
		/* current position in the insn_postorder vector */
		int cur_postorder;
		u32 gotox_edges;
		bool subprog_jts_ready;
	} cfg;
	/* Per-callsite snapshot of the parent's tracked spill slots for cross-frame fills. */
	struct spill_snapshot **callsite_at_stack;
	u32 check_cnt; /* number of times do_check() was called */
	u32 subprog_cnt;
	/* number of instructions analyzed by the verifier */
	u32 insn_processed;
	/* stack budget of the program, see bpf_prog_stack_limit() */
	u32 stack_limit;
	/* total verification time */
	u64 verification_time;
	/* maximum number of verifier states kept in 'branching' instructions */
	u32 max_states_per_insn;
	/* total number of allocated verifier states */
	u32 total_states;
	/* some states are freed during program analysis.
	 * this is peak number of states. this number dominates kernel
	 * memory consumption during verification
	 */
	u32 peak_states;
	/*
	 * The program's fd_array comes in two shapes, told apart by whether
	 * the caller passed fd_array_cnt. They are mutually exclusive:
	 *  - continuous (fd_array_cnt given): ->fd_array holds every entry
	 *    resolved to its object up front, indexed by fd_array position,
	 *    with ->fd_array_cnt slots; ->fd_array_raw is unused.
	 *  - sparse (no fd_array_cnt): ->fd_array is NULL, and entries are
	 *    read from ->fd_array_raw (the caller's fd_array) and resolved
	 *    on the spot at each reference.
	 */
	struct bpf_fd_array *fd_array;
	u32 fd_array_cnt;
	bpfptr_t fd_array_raw;

	/* bit mask to keep track of whether a register has been accessed
	 * since the last time the function state was printed
	 */
	u32 scratched_regs;
	/* Same as scratched_regs but for stack slots */
	DECLARE_BITMAP(scratched_stack_slots, MAX_BPF_STACK_SLOTS);
	u64 prev_log_pos, prev_insn_print_pos;
	/* buffer used to temporary hold constants as scalar registers */
	struct bpf_reg_state fake_reg[1];
	/* buffers used to save updated reg states while simulating branches */
	struct bpf_reg_state true_reg1, true_reg2, false_reg1, false_reg2;
	/* buffer used to generate temporary string representations,
	 * e.g., in reg_type_str() to generate reg_type string
	 */
	char tmp_str_buf[TMP_STR_BUF_LEN];
	char tmp_arg_name[32];
	struct bpf_insn insn_buf[INSN_BUF_SIZE];
	struct bpf_insn epilogue_buf[INSN_BUF_SIZE];
	/* See check_fmodret_retval() */
	const char *fmodret_retvals;
	struct bpf_liveness *liveness;
	struct bpf_iarray *succ;
	struct bpf_iarray *gotox_tmp_buf;
	int *idoms;
	struct bpf_equation_env *eq_env;
	struct bpf_flow *flow;
	bool no_report;		/* an error does not end the path, see diag_write() */
};

static inline struct bpf_func_info_aux *subprog_aux(struct bpf_verifier_env *env, int subprog)
{
	return &env->prog->aux->func_info_aux[subprog];
}

static inline struct bpf_subprog_info *subprog_info(struct bpf_verifier_env *env, int subprog)
{
	return &env->subprog_info[subprog];
}

static inline bool bpf_ret_reg_pair(struct bpf_verifier_env *env, int subprog)
{
	return subprog_info(env, subprog)->ret_reg_pair;
}

/*
 * No speculative state is verified on the way to a landing pad or in one, so a program may unwind
 * only if it is loaded with CAP_PERFMON and neither mitigation applies to it. The three flags come
 * from three queries of the capability, which need not give the same answer.
 */
static inline bool bpf_may_unwind(const struct bpf_verifier_env *env)
{
	return env->allow_ptr_leaks && env->bypass_spec_v1 && env->bypass_spec_v4;
}

struct bpf_call_summary {
	u8 arg_slot_cnt;
	/* the last of them are filled in by the verifier, the prog doesn't pass them */
	u8 implicit_slot_cnt;
	bool is_void;
	bool fastcall;
};

static inline bool bpf_helper_call(const struct bpf_insn *insn)
{
	return insn->code == (BPF_JMP | BPF_CALL) &&
	       insn->src_reg == 0;
}

static inline bool bpf_pseudo_call(const struct bpf_insn *insn)
{
	return insn->code == (BPF_JMP | BPF_CALL) &&
	       insn->src_reg == BPF_PSEUDO_CALL;
}

static inline bool bpf_pseudo_kfunc_call(const struct bpf_insn *insn)
{
	return insn->code == (BPF_JMP | BPF_CALL) &&
	       insn->src_reg == BPF_PSEUDO_KFUNC_CALL;
}

/* callx: indirect call of a bpf subprog whose address is in insn->dst_reg */
static inline bool bpf_is_callx(const struct bpf_insn *insn)
{
	return insn->code == (BPF_JMP | BPF_CALL | BPF_X);
}

__printf(2, 0) void bpf_verifier_vlog(struct bpf_verifier_log *log,
				      const char *fmt, va_list args);
__printf(2, 3) void bpf_verifier_log_write(struct bpf_verifier_env *env,
					   const char *fmt, ...);
__printf(2, 3) void bpf_log(struct bpf_verifier_log *log,
			    const char *fmt, ...);
int bpf_vlog_init(struct bpf_verifier_log *log, u32 log_level,
		  char __user *log_buf, u32 log_size);
void bpf_vlog_reset(struct bpf_verifier_log *log, u64 new_pos);
int bpf_vlog_finalize(struct bpf_verifier_log *log, u32 *log_size_actual);

__printf(3, 4) void verbose_linfo(struct bpf_verifier_env *env,
				  u32 insn_off,
				  const char *prefix_fmt, ...);

/* No later pass can hide a bug of the verifier. Its message goes into the log. */
static inline void bpf_note_bug(struct bpf_verifier_env *env)
{
	env->bug = true;
	env->log.level = env->log_level;
}

#define verifier_bug_if(cond, env, fmt, args...)						\
	({											\
		bool __cond = (cond);								\
		if (unlikely(__cond))								\
			verifier_bug(env, fmt " (" #cond ")", ##args);				\
		(__cond);									\
	})
#define verifier_bug(env, fmt, args...)								\
	({											\
		BPF_WARN_ONCE(1, "verifier bug: " fmt "\n", ##args);				\
		bpf_note_bug(env);								\
		bpf_log(&env->log, "verifier bug: " fmt "\n", ##args);				\
	})

/* Two loops, break does not leave it */
#define bpf_for_each_pass_insn(env, i)							\
	for (u32 ___s = 0, ___end; ___s < (env)->subprog_cnt; ___s++)			\
		for (i = (env)->subprog_info[___s].start,				\
		     ___end = (env)->calls.marks[___s] ? (env)->subprog_info[___s + 1].start : 0; \
		     i < ___end; i++)

static inline void mark_calls_callback(struct bpf_verifier_env *env, int idx)
{
	env->insn_aux_data[idx].calls_callback = true;
}

static inline bool bpf_calls_callback(struct bpf_verifier_env *env, int insn_idx)
{
	return env->insn_aux_data[insn_idx].calls_callback;
}

static inline void mark_jump_target(struct bpf_verifier_env *env, int idx)
{
	env->insn_aux_data[idx].jump_target = true;
}

static inline bool bpf_is_jump_target(struct bpf_verifier_env *env, int insn_idx)
{
	return env->insn_aux_data[insn_idx].jump_target;
}

static inline struct bpf_func_state *cur_func(struct bpf_verifier_env *env)
{
	struct bpf_verifier_state *cur = env->cur_state;

	return cur->frame[cur->curframe];
}

static inline struct bpf_reg_state *cur_regs(struct bpf_verifier_env *env)
{
	return cur_func(env)->regs;
}

#ifdef CONFIG_NET
int bpf_prog_offload_verifier_prep(struct bpf_prog *prog);
int bpf_prog_offload_verify_insn(struct bpf_verifier_env *env,
				 int insn_idx, int prev_insn_idx);
int bpf_prog_offload_finalize(struct bpf_verifier_env *env);
void
bpf_prog_offload_replace_insn(struct bpf_verifier_env *env, u32 off,
			      struct bpf_insn *insn);
void
bpf_prog_offload_remove_insns(struct bpf_verifier_env *env, u32 off, u32 cnt);
#else
static inline int bpf_prog_offload_verifier_prep(struct bpf_prog *prog)
{
	return -EOPNOTSUPP;
}

static inline int bpf_prog_offload_verify_insn(struct bpf_verifier_env *env,
					       int insn_idx, int prev_insn_idx)
{
	return -EOPNOTSUPP;
}

static inline int bpf_prog_offload_finalize(struct bpf_verifier_env *env)
{
	return -EOPNOTSUPP;
}

static inline void bpf_prog_offload_replace_insn(struct bpf_verifier_env *env, u32 off,
						 struct bpf_insn *insn)
{
}

static inline void bpf_prog_offload_remove_insns(struct bpf_verifier_env *env, u32 off, u32 cnt)
{
}
#endif

/* this lives here instead of in bpf.h because it needs to dereference tgt_prog */
static inline u64 bpf_trampoline_compute_key(const struct bpf_prog *tgt_prog,
					     struct btf *btf, u32 btf_id)
{
	if (tgt_prog)
		return ((u64)tgt_prog->aux->id << 32) | btf_id;
	else
		return ((u64)btf_obj_id(btf) << 32) | 0x80000000 | btf_id;
}

/* unpack the IDs from the key as constructed above */
static inline void bpf_trampoline_unpack_key(u64 key, u32 *obj_id, u32 *btf_id)
{
	if (obj_id)
		*obj_id = key >> 32;
	if (btf_id)
		*btf_id = key & 0x7FFFFFFF;
}

int bpf_prepare_btf_info(struct bpf_verifier_env *env,
			 const union bpf_attr *attr, bpfptr_t uattr);
int bpf_check_core_relo(struct bpf_verifier_env *env,
			const union bpf_attr *attr, bpfptr_t uattr);
int bpf_check_btf_info(struct bpf_verifier_env *env,
		       const union bpf_attr *attr, bpfptr_t uattr);

int bpf_check_attach_target(struct bpf_verifier_log *log,
			    const struct bpf_prog *prog,
			    const struct bpf_prog *tgt_prog,
			    u32 btf_id,
			    struct bpf_attach_target_info *tgt_info);
int bpf_check_ext_prologue(struct bpf_verifier_log *log,
			   const struct bpf_prog *tgt_prog, u32 btf_id);
void bpf_free_kfunc_btf_tab(struct bpf_kfunc_btf_tab *tab);


int bpf_clean_verifier_state(struct bpf_verifier_env *env, struct bpf_verifier_state *st);
bool bpf_add_pkt_pair(struct bpf_verifier_env *env, const struct bpf_pkt_pair *pair);
bool bpf_state_subsumes(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
			const struct bpf_verifier_state *cur);
bool bpf_scalar_subsumes(const struct bpf_reg_state *old, const struct bpf_reg_state *cur);

/*
 * A plain single-element array has one stable value address,
 * but not when BPF_F_INNER_MAP is set, see arraymap.c:array_map_meta_equal().
 */
static inline bool bpf_map_has_one_value(const struct bpf_map *map)
{
	return map->map_type == BPF_MAP_TYPE_ARRAY && map->max_entries == 1 &&
	       !(map->map_flags & BPF_F_INNER_MAP);
}

u32 bpf_plain_mem_size(struct bpf_verifier_env *env, const struct bpf_reg_state *reg);
bool bpf_same_type_and_object(struct bpf_verifier_env *env, const struct bpf_reg_state *a,
			      const struct bpf_reg_state *b);
bool bpf_same_join_key(const struct bpf_verifier_state *a, const struct bpf_verifier_state *b);
u64 bpf_hash64(const void *p, size_t len, u64 hash);
u64 bpf_hash_join_key(const struct bpf_verifier_env *env, const struct bpf_verifier_state *st);
int bpf_renumber_ids(struct bpf_verifier_env *env, struct bpf_verifier_state *st);

/* join.c */
int bpf_states_join(struct bpf_verifier_env *env, struct bpf_verifier_state *dst,
		    const struct bpf_verifier_state *src, struct bpf_loop *leftover_loop,
		    bool widen);

/* precision.c, failing_path.c */
enum bpf_join_point { BPF_JOIN_POINT, BPF_JOIN_POINT_HEADER, BPF_JOIN_POINT_CALLS };
bool bpf_must_keep_apart(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
			 struct bpf_verifier_state *new, enum bpf_join_point kind,
			 const struct loop_stack_entry *entry);
bool bpf_values_grew_in_deps(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
			     const struct bpf_verifier_state *new);
u64 bpf_hash_live_types(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			u64 hash);
bool bpf_live_types_go_over(struct bpf_verifier_env *env, u64 apart_cost);
u64 bpf_hash_apart_xregs(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			 u64 hash, bool consts);
u64 bpf_hash_args(struct bpf_verifier_env *env, const struct bpf_verifier_state *st, u64 hash);
void bpf_range_of_data_dep(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			   u32 *first, u32 *last);
bool bpf_call_needs_frames(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			   u16 args);
bool bpf_xregs_are_partitioned(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			       u32 fr, const unsigned long *xregs);
bool bpf_xreg_in_data_deps(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			   u32 fr, u32 xregno);
bool bpf_xreg_in_deps(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
		      u32 fr, u32 xregno);
void bpf_note_reads_from_unproven(struct bpf_verifier_env *env, u32 idx);
void bpf_note_unproven_insn(struct bpf_verifier_env *env,
			    const struct bpf_verifier_state *st, u32 idx);
bool bpf_insn_is_unproven(struct bpf_verifier_env *env);
void bpf_note_fixups_differ(struct bpf_verifier_env *env);
void bpf_note_unproven_cause(struct bpf_verifier_env *env, u32 idx);
void bpf_note_controlled_cause(struct bpf_verifier_env *env, u32 idx);
void bpf_find_unproven_after_pass(struct bpf_verifier_env *env);
int bpf_partition_for_pessimized(struct bpf_verifier_env *env);
void bpf_restore_precision(struct bpf_verifier_env *env);
bool bpf_same_insns_unproven(struct bpf_verifier_env *env);
int bpf_partition_more(struct bpf_verifier_env *env);
int bpf_undo_precision(struct bpf_verifier_env *env);
void bpf_precision_new_pass(struct bpf_verifier_env *env);
u64 bpf_pass_max_cost(struct bpf_verifier_env *env);
u64 bpf_precision_budget(struct bpf_verifier_env *env);
u64 bpf_precision_first_budget(struct bpf_verifier_env *env);
void bpf_note_needs_ptr(struct bpf_verifier_env *env, const struct bpf_reg_state *reg);
bool bpf_insn_makes_ptr(struct bpf_verifier_env *env);
bool bpf_failing_path_is_due(struct bpf_verifier_env *env);
int bpf_failing_path_prepare(struct bpf_verifier_env *env, bool repeat);
bool bpf_failing_path_may_end_at(struct bpf_verifier_env *env, u32 idx);
u32 bpf_failing_path_hops(struct bpf_verifier_env *env, const struct bpf_verifier_state *st);
int bpf_failing_path_was_here(struct bpf_verifier_env *env, const struct bpf_verifier_state *st);
int bpf_jumps_see_same(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
		       const struct bpf_verifier_state *new, int iv_jump_idx,
		       const unsigned long *iv_xregs);
int bpf_precision_init(struct bpf_verifier_env *env);
void bpf_precision_free(struct bpf_verifier_env *env);

/*
 * The two limits of the verifier, for the whole load. The unit of cost is one step of a scan,
 * about a dozen insns of the CPU. Memory is the bytes of states and tables at a time.
 */
#define BPF_COST_SCAN	1	/* one step of a scan */
#define BPF_COST_COPY	4	/* copy an xreg, or look at its type */
#define BPF_COST_XREG	16	/* clean, compare or join an xreg */
#define BPF_COST_INSN	128	/* check an insn */
#define BPF_COST_STATE	512	/* make, order and free a state */
#define BPF_MAX_COST	(1ULL << 33)
#define BPF_MAX_MEM	(1ULL << 31)
/* What the passes can add to the tables. A loop keeps a state at each join point. */
#define BPF_PASS_MEM_BASE	SZ_256M
#define BPF_PASS_MEM_PER_INSN	SZ_32K	/* a state with a full stack */
/* The floors of the cost after the first error, and of the budget of a partition */
#define BPF_PARTITION_BUDGET	(BPF_MAX_COST / 3)
#define BPF_MIN_BUDGET	(BPF_MAX_COST >> 12)
/* Without CAP_BPF programs are small, and their loads wait for each other */
#define BPF_LIMITS_SHIFT_UNPRIV	5

/* flow.c */
int bpf_check_limits(struct bpf_verifier_env *env);

static inline void bpf_add_cost(struct bpf_verifier_env *env, u64 cnt, u32 weight)
{
	env->cost += cnt * weight;
}

static inline int bpf_add_cost_and_check(struct bpf_verifier_env *env, u64 cnt, u32 weight)
{
	bpf_add_cost(env, cnt, weight);
	return bpf_check_limits(env);
}

int bpf_flow_prepare(struct bpf_verifier_env *env);
void bpf_flow_reset(struct bpf_verifier_env *env);
void bpf_flow_free(struct bpf_verifier_env *env);
bool bpf_flow_trip_is_new(struct bpf_verifier_env *env, struct loop_stack_entry *entry);
bool bpf_flow_is_bb_start(struct bpf_verifier_env *env, int insn_idx);
int bpf_flow_save_header_state(struct bpf_verifier_env *env, struct loop_stack_entry *entry);
void bpf_flow_put_header_state(struct loop_stack_entry *entry);
int bpf_flow_deliver(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
		     int insn_idx, int prev_insn_idx, bool again);
int bpf_flow_next(struct bpf_verifier_env *env, int *prev_insn_idx, u64 *log_pos, u64 *diag_pos);
void bpf_flow_needs_guard(struct bpf_verifier_env *env, struct bpf_loop *loop);
int bpf_flow_call(struct bpf_verifier_env *env, struct bpf_verifier_state *caller,
		  struct bpf_verifier_state *entry, int subprog, int call_idx);
int bpf_flow_exit(struct bpf_verifier_env *env, struct bpf_verifier_state *st, int exit_idx);
void bpf_flow_next_is_no_bound(struct bpf_verifier_env *env, int insn_idx, int h);
bool bpf_flow_loops_lost_bound(struct bpf_verifier_env *env);
void bpf_flow_new_pass(struct bpf_verifier_env *env);
void bpf_flow_new_main(struct bpf_verifier_env *env);
void bpf_flow_note_guards(struct bpf_verifier_env *env);
void bpf_flow_drop_guards(struct bpf_verifier_env *env);
bool bpf_flow_guard_is_guess(struct bpf_verifier_env *env, int idx);
int bpf_flow_place_guards(struct bpf_verifier_env *env);
void bpf_mark_may_goto_nops(struct bpf_verifier_env *env);
/* verifier.c, for flow.c */
int bpf_flow_loop_enter(struct bpf_verifier_env *env, struct bpf_loop **backedge_loop,
			bool *starts_leftover);
int bpf_flow_start_leftover(struct bpf_verifier_env *env);
int bpf_flow_edge_unproven(struct bpf_verifier_env *env, struct bpf_verifier_state *st, u32 idx,
			   int err);
#define BPF_EXIT_NEEDS_CALLER	1	/* verify the call in the frames of the caller */
int bpf_flow_return(struct bpf_verifier_env *env, struct bpf_verifier_state *caller,
		    const struct bpf_verifier_state *exit, int call_idx);
int bpf_insert_sites(struct bpf_verifier_env *env);
int bpf_mark_subprogs_that_unwind(struct bpf_verifier_env *env, bool in_pass);
bool bpf_site_is_used(struct bpf_verifier_env *env, int i, const struct bpf_pad_plan *plan);
bool bpf_insn_is_iter_next(struct bpf_verifier_env *env, struct bpf_insn *insn);
bool bpf_insn_leaves_loop(struct bpf_verifier_env *env, int h, int n);
int bpf_insert_recursion_checks(struct bpf_verifier_env *env);

/* pads.c */

bool bpf_subprog_is_global(const struct bpf_verifier_env *env, int subprog);

/*
 * The landing pad of a site of @kind in @subprog continues the program's own unwinding and leaves
 * with unwind_exit. In a function that only the kernel calls, it ends the program with exit.
 */
static inline bool bpf_pad_rethrows(const struct bpf_verifier_env *env, int subprog,
				    enum bpf_site_kind kind)
{
	const struct bpf_subprog_info *sub = &env->subprog_info[subprog];

	return kind == BPF_SITE_CALL && !sub->main && !sub->is_exception_cb && sub->bail_unwinds;
}

/*
 * Such a pad passes on the R0 that the callee left with, a pointer as well as a number, for a
 * landing pad of the program in a caller. A global subprog is different: its callers only see a
 * scalar return value, so its pad leaves with bpf_cancelled_retval().
 */
static inline bool bpf_pad_passes_on(const struct bpf_verifier_env *env, int subprog,
				     enum bpf_site_kind kind)
{
	return bpf_pad_rethrows(env, subprog, kind) && !bpf_subprog_is_global(env, subprog);
}

/*
 * Is the landing pad of a site of @kind in @subprog entered with the value that the program is to
 * return? Only in a program with bpf_throw(): at the call of bpf_throw(), and after a call whose
 * callee did not return. A pad that continues the program's own unwinding has none, see
 * bpf_pad_passes_on().
 */
static inline bool bpf_site_has_value(const struct bpf_verifier_env *env, int subprog,
				      enum bpf_site_kind kind)
{
	if (bpf_pad_rethrows(env, subprog, kind))
		return false;
	return env->has_throw && (bpf_site_is_call(kind) || kind == BPF_SITE_THROW);
}

/*
 * The landing pad of a site of @kind in @subprog leaves with cancel_exit. In a function that only
 * the kernel calls, such as the main program, it leaves with exit.
 */
static inline bool bpf_pad_cancel_exits(const struct bpf_verifier_env *env, int subprog,
					enum bpf_site_kind kind)
{
	const struct bpf_subprog_info *sub = &env->subprog_info[subprog];

	return bpf_site_is_cancel(kind) && !sub->main && sub->bail_unwinds;
}

/* The register that has the value when the landing pad of a site of @kind is entered */
static inline int bpf_site_value_reg(enum bpf_site_kind kind)
{
	return kind == BPF_SITE_THROW ? BPF_REG_1 : BPF_REG_0;
}

struct bpf_pad_plan *bpf_pad_plan(const struct bpf_insn_aux_data *aux, enum bpf_site_kind kind);
struct bpf_pad_plan *bpf_pad_plan_get(struct bpf_verifier_env *env, int insn_idx,
				      enum bpf_site_kind kind);
int bpf_pad_note_callee(struct bpf_verifier_env *env, int call_idx, int callee,
			enum bpf_site_kind kind);
bool bpf_pad_passes_r2(struct bpf_verifier_env *env, int subprog, enum bpf_site_kind kind);
void bpf_pad_no_slots(struct bpf_verifier_env *env, enum bpf_pad_group group);
void bpf_pad_note_acquire(struct bpf_verifier_env *env, const struct bpf_reg_state *reg);
void bpf_pad_note_release(struct bpf_verifier_env *env, int idx);
void bpf_pad_note_entry(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			int regno, int idx);
bool bpf_pad_reg_is_handle(const struct bpf_reg_state *reg, const struct bpf_reference_state *ref);
void bpf_pad_states_meet(struct bpf_verifier_env *env, const struct bpf_verifier_state *a,
			 const struct bpf_verifier_state *b);
void bpf_pad_note_args(struct bpf_func_state *callee, const struct bpf_func_state *caller);
int bpf_pad_handed_ref(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
		       const struct bpf_func_state *caller, int subprog, int regno);
size_t bpf_pad_note_free(struct bpf_pad_note *note);
void bpf_pad_note_section(struct bpf_verifier_env *env, enum bpf_pad_class class, bool enter);
void bpf_pad_note_return(struct bpf_verifier_env *env, const struct bpf_verifier_state *st,
			 const struct bpf_func_state *caller, int call_idx, bool plain);
size_t bpf_pad_plans_free(struct bpf_insn_aux_data *aux);
void bpf_pads_keep(struct bpf_verifier_env *env, struct bpf_pads_moved *kept);
void bpf_pads_move(struct bpf_verifier_env *env, struct bpf_pads_moved *moved, bool save);
size_t bpf_pads_free_moved(struct bpf_pads_moved *moved, u32 cnt);
struct bpf_pad_plan *bpf_pad_visit(struct bpf_verifier_env *env,
				   const struct bpf_verifier_state *st, int insn_idx,
				   enum bpf_site_kind kind);
int bpf_pad_insns(struct bpf_verifier_env *env, const struct bpf_pad_plan *plan, int subprog,
		  struct bpf_insn *buf, struct bpf_insn_aux_data *aux);
void bpf_pad_log(struct bpf_verifier_env *env, int insn_idx, const struct bpf_pad_plan *plan);
void bpf_pad_log_handed_over(struct bpf_verifier_env *env, int subprog, u8 args);
void bpf_pad_note_left(struct bpf_verifier_env *env, struct bpf_subprog_info *sub,
		       const struct bpf_pad_plan *plan, enum bpf_site_kind kind);
bool bpf_pad_must_unwind(struct bpf_verifier_env *env, const struct bpf_pad_plan *plan);
int bpf_pads_must_unwind(struct bpf_verifier_env *env);
void bpf_pads_mark_used(struct bpf_verifier_env *env);
int bpf_pad_skip_faults(struct bpf_verifier_env *env, const struct bpf_pad_plan *plan,
			int insn_idx);
int bpf_pads_settle(struct bpf_verifier_env *env);
bool bpf_pads_conflict(struct bpf_verifier_env *env, const struct bpf_insn_aux_data *aux);
void bpf_pads_note_causes(struct bpf_verifier_env *env);
bool bpf_pad_can_be_shared(const struct bpf_pad_plan *plan);
int bpf_hidden_slots_fit(struct bpf_verifier_env *env);
int bpf_pad_slot_notes(struct bpf_verifier_env *env, int s, const struct bpf_pad_note **notes);
int bpf_pad_entry_insns(const struct bpf_pad_note **notes, int nr, struct bpf_insn *buf);
int bpf_pad_insns_before(const struct bpf_subprog_info *sub, const struct bpf_pad_note **notes,
			 int nr, const struct bpf_pad_note *note, struct bpf_insn *buf);
int bpf_pad_insns_after(const struct bpf_subprog_info *sub, const struct bpf_pad_note **notes,
			int nr, const struct bpf_pad_note *note, struct bpf_insn *buf);
void bpf_pads_log(struct bpf_verifier_env *env);

int bpf_copy_verifier_state(struct bpf_verifier_env *env, struct bpf_verifier_state *dst_state,
			    const struct bpf_verifier_state *src);
void bpf_charge_state(struct bpf_verifier_env *env, struct bpf_verifier_state *st);
void bpf_free_verifier_state(struct bpf_verifier_env *env, struct bpf_verifier_state *state,
			     bool free_self);
void bpf_mark_reg_not_init(const struct bpf_verifier_env *env,
			   struct bpf_reg_state *reg);
void bpf_mark_reg_known_scalar(struct bpf_reg_state *reg, u64 imm);
void bpf_mark_reg_unknown(struct bpf_reg_state *reg);

static inline int bpf_get_spi(s32 off)
{
	return (-off - 1) / BPF_REG_SIZE;
}

/*
 * Stack a program may use in total: combined over the frames of a call
 * chain on the kernel stack, or per frame on a private stack. Any single
 * frame may reach that deep. Only a JIT that lays out such frames may go
 * beyond MAX_BPF_STACK, the interpreter's frame size, and only one whose
 * tail calls let the target set up its own frame: without subprogram
 * tail calls, bpf_prog_jit_compile() gives every program with tail calls a
 * frame of fixed size, which a deeper frame would overrun.
 */
static inline u32 bpf_prog_stack_limit(const struct bpf_prog *prog)
{
	/* an offloaded program never runs on the host JIT, whatever it supports */
	if (prog->jit_requested && !bpf_prog_is_offloaded(prog->aux) &&
	    bpf_jit_supports_large_stack() && bpf_jit_supports_subprog_tailcalls())
		return MAX_BPF_STACK_JIT;
	return MAX_BPF_STACK;
}

/*
 * Return the function state a stack pointer register refers to. frameno
 * shares storage with other pointer metadata, so return NULL for any
 * other register type instead of indexing frame[] with aliased bytes.
 */
static inline struct bpf_func_state *bpf_func(struct bpf_verifier_env *env,
					      const struct bpf_reg_state *reg)
{
	struct bpf_verifier_state *cur = env->cur_state;

	if (reg->type != PTR_TO_STACK)
		return NULL;
	return cur->frame[reg->frameno];
}

/* Return IP for a given frame in a call stack */
static inline u32 bpf_frame_insn_idx(const struct bpf_verifier_state *st, u32 frame)
{
	return frame == st->curframe
	       ? st->insn_idx
	       : st->frame[frame + 1]->callsite;
}

/*
 * The registers of @frame that are live where @st is. A state whose callee did not return goes to
 * a landing pad that is not in the program yet and that reads R0, or R0 and R2: see
 * bpf_site_has_value() and bpf_pad_passes_on().
 */
static inline u16 bpf_frame_live_regs(const struct bpf_verifier_env *env,
				      const struct bpf_verifier_state *st, u32 frame)
{
	u16 live = env->insn_aux_data[bpf_frame_insn_idx(st, frame)].live_regs_before;

	if (!st->unwound || frame != st->curframe)
		return live;
	if (env->has_throw)
		live |= BIT(BPF_REG_0);
	if (!bpf_unwound_cancelled(st->unwound))
		live |= BIT(BPF_REG_0) | BIT(BPF_REG_2);
	return live;
}

static inline bool bpf_is_spilled_reg(const struct bpf_stack_state *stack)
{
	return stack->slot_type[BPF_REG_SIZE - 1] == STACK_SPILL;
}

static inline int bpf_spill_size(const struct bpf_stack_state *stack)
{
	int i, spill_size = 0;

	for (i = BPF_REG_SIZE - 1; i >= 0 && stack->slot_type[i] == STACK_SPILL; i--)
		spill_size++;
	return spill_size;
}

static inline bool bpf_is_spilled_scalar_reg(const struct bpf_stack_state *stack)
{
	return bpf_is_spilled_reg(stack) && stack->spilled_ptr.type == SCALAR_VALUE;
}

static inline bool bpf_register_is_null(struct bpf_reg_state *reg)
{
	return reg->type == SCALAR_VALUE && tnum_equals_const(reg->var_off, 0);
}

bool bpf_map_is_rdonly(const struct bpf_map *map);
/* Sorted, no function is there twice */
struct bpf_func_set {
	u32 cnt;
	u32 subprog[] __counted_by(cnt);
};

struct bpf_func_ptr *bpf_map_func_ptrs(struct bpf_verifier_env *env,
				       const struct bpf_map *map, u32 *cnt);
struct bpf_func_ptr *bpf_map_range_func_ptrs(struct bpf_verifier_env *env,
					     const struct bpf_map *map,
					     u64 off, u64 size, u32 *cnt);
int bpf_map_direct_read(struct bpf_map *map, int off, int size, u64 *val,
			bool is_ldsx);

#define BPF_BASE_TYPE_MASK	GENMASK(BPF_BASE_TYPE_BITS - 1, 0)

/* extract base type from bpf_{arg, return, reg}_type. */
static inline u32 base_type(u32 type)
{
	return type & BPF_BASE_TYPE_MASK;
}

/* extract flags from an extended type. See bpf_type_flag in bpf.h. */
static inline u32 type_flag(u32 type)
{
	return type & ~BPF_BASE_TYPE_MASK;
}

static inline bool bpf_is_ptr_to_mem_or_btf_id(enum bpf_reg_type type)
{
	switch (base_type(type)) {
	case PTR_TO_MEM:
	case PTR_TO_BTF_ID:
		return true;
	default:
		return false;
	}
}

static inline bool bpf_may_fault_on_deref(enum bpf_reg_type type)
{
	/*
	 * The pointer types which must not be dereferenced without fault
	 * protection, that is, the ones bpf_convert_ctx_accesses() has to
	 * turn a BPF_LDX into a BPF_PROBE_MEM one for.
	 */
	return type == PTR_TO_BTF_ID || (type_flag(type) & PTR_UNTRUSTED);
}

static inline bool bpf_prog_has_arena_ctx_arg(const struct bpf_prog *prog)
{
	int i;

	for (i = 0; i < prog->aux->ctx_arg_info_size; i++)
		if (base_type(prog->aux->ctx_arg_info[i].reg_type) == PTR_TO_ARENA)
			return true;
	return false;
}

static inline enum bpf_prog_type resolve_prog_type(const struct bpf_prog *prog)
{
	return (prog->type == BPF_PROG_TYPE_EXT && prog->aux->saved_dst_prog_type) ?
		prog->aux->saved_dst_prog_type : prog->type;
}

static inline bool bpf_prog_check_recur(const struct bpf_prog *prog)
{
	switch (resolve_prog_type(prog)) {
	case BPF_PROG_TYPE_TRACING:
		return prog->expected_attach_type != BPF_TRACE_ITER;
	case BPF_PROG_TYPE_STRUCT_OPS:
		return prog->aux->jits_use_priv_stack;
	case BPF_PROG_TYPE_LSM:
	case BPF_PROG_TYPE_SYSCALL:
		return false;
	default:
		return true;
	}
}

#define BPF_REG_TRUSTED_MODIFIERS (MEM_ALLOC | PTR_TRUSTED | NON_OWN_REF)

static inline bool bpf_type_has_unsafe_modifiers(u32 type)
{
	return type_flag(type) & ~BPF_REG_TRUSTED_MODIFIERS;
}

static inline bool type_is_ptr_alloc_obj(u32 type)
{
	return base_type(type) == PTR_TO_BTF_ID &&
	       type_flag(type) & MEM_ALLOC &&
	       !(type_flag(type) & PTR_UNTRUSTED);
}

static inline bool type_is_non_owning_ref(u32 type)
{
	return type_is_ptr_alloc_obj(type) && type_flag(type) & NON_OWN_REF;
}

static inline bool type_is_map_ptr(enum bpf_reg_type type)
{
	switch (base_type(type)) {
	case CONST_PTR_TO_MAP:
	case PTR_TO_MAP_KEY:
	case PTR_TO_MAP_VALUE:
		return true;
	default:
		return false;
	}
}

static inline bool type_is_pkt_pointer(enum bpf_reg_type type)
{
	type = base_type(type);
	return type == PTR_TO_PACKET ||
	       type == PTR_TO_PACKET_META;
}

static inline bool type_is_sk_pointer(enum bpf_reg_type type)
{
	return type == PTR_TO_SOCKET ||
		type == PTR_TO_SOCK_COMMON ||
		type == PTR_TO_TCP_SOCK ||
		type == PTR_TO_XDP_SOCK;
}

static inline bool type_may_be_null(u32 type)
{
	return type & PTR_MAYBE_NULL;
}

/* A number, or a pointer that stands for the offsets in its range */
static inline bool bpf_reg_has_range(const struct bpf_reg_state *reg)
{
	switch (base_type(reg->type)) {
	case SCALAR_VALUE:
	case PTR_TO_MAP_KEY:
	case PTR_TO_MAP_VALUE:
	case PTR_TO_STACK:
	case PTR_TO_PACKET:
	case PTR_TO_PACKET_META:
	case PTR_TO_MEM:
	case PTR_TO_BUF:
	case PTR_TO_TP_BUFFER:
	case PTR_TO_BTF_ID:
	case PTR_TO_INSN:
		return !type_may_be_null(reg->type);
	default:
		return false;
	}
}

static inline void mark_reg_scratched(struct bpf_verifier_env *env, u32 regno)
{
	env->scratched_regs |= 1U << regno;
}

static inline void mark_stack_slot_scratched(struct bpf_verifier_env *env, u32 spi)
{
	__set_bit(spi, env->scratched_stack_slots);
}

static inline bool reg_scratched(const struct bpf_verifier_env *env, u32 regno)
{
	return (env->scratched_regs >> regno) & 1;
}

static inline bool stack_slot_scratched(const struct bpf_verifier_env *env, u32 spi)
{
	return test_bit(spi, env->scratched_stack_slots);
}

static inline bool verifier_state_scratched(const struct bpf_verifier_env *env)
{
	return env->scratched_regs ||
	       !bitmap_empty(env->scratched_stack_slots, MAX_BPF_STACK_SLOTS);
}

static inline void mark_verifier_state_clean(struct bpf_verifier_env *env)
{
	env->scratched_regs = 0U;
	bitmap_zero(env->scratched_stack_slots, MAX_BPF_STACK_SLOTS);
}

/* Used for printing the entire verifier state. */
static inline void mark_verifier_state_scratched(struct bpf_verifier_env *env)
{
	env->scratched_regs = ~0U;
	bitmap_fill(env->scratched_stack_slots, MAX_BPF_STACK_SLOTS);
}

static inline bool bpf_stack_narrow_access_ok(int off, int fill_size, int spill_size)
{
#ifdef __BIG_ENDIAN
	off -= spill_size - fill_size;
#endif

	return !(off % BPF_REG_SIZE);
}

static inline bool insn_is_gotox(struct bpf_insn *insn)
{
	return BPF_CLASS(insn->code) == BPF_JMP &&
	       BPF_OP(insn->code) == BPF_JA &&
	       BPF_SRC(insn->code) == BPF_X;
}

const char *reg_type_str(struct bpf_verifier_env *env, enum bpf_reg_type type);
const char *dynptr_type_str(enum bpf_dynptr_type type);
const char *iter_type_str(const struct btf *btf, u32 btf_id);
const char *iter_state_str(enum bpf_iter_state state);

void print_verifier_state(struct bpf_verifier_env *env, const struct bpf_verifier_state *vstate,
			  u32 frameno, bool print_all);
void print_insn_state(struct bpf_verifier_env *env, const struct bpf_verifier_state *vstate,
		      u32 frameno);
u32 bpf_vlog_alignment(u32 pos);
const char *bpf_disasm_kfunc_name(void *data, const struct bpf_insn *insn);

struct bpf_subprog_info *bpf_find_containing_subprog(struct bpf_verifier_env *env, int off);
const char *bpf_subprog_name(const struct bpf_verifier_env *env, int subprog);
struct bpf_iarray *bpf_insn_successors(struct bpf_verifier_env *env, u32 idx);

bool bpf_subprog_is_global(const struct bpf_verifier_env *env, int subprog);
int bpf_cancelled_retval(struct bpf_verifier_env *env);
bool bpf_prog_may_run_in_nmi(const struct bpf_verifier_env *env);
bool bpf_obj_free_runs_dtor(const struct btf *btf, u32 btf_id);
int bpf_iter_slots_valid_init(const struct bpf_func_state *state, int spi, const struct btf *btf,
			      u32 btf_id, int nr_slots);

static inline bool bpf_subprog_is_main(const struct bpf_verifier_env *env, int subprog)
{
	return env->subprog_info[subprog].main;
}

/* Not for the main pass, see enter_main() */
static inline struct bpf_prog *bpf_subprog_main_prog(struct bpf_verifier_env *env, int subprog)
{
	return env->main_cnt > 1 ? env->mains[env->subprog_info[subprog].main - 1].prog : env->prog;
}

/* The first field that ends behind 'off'. The fields are sorted and do not overlap. */
static inline u32 btf_record_first_field(const struct btf_record *rec, s64 off)
{
	u32 l = 0, r = rec->cnt, m;

	while (l < r) {
		m = (l + r) / 2;
		if (rec->fields[m].offset + rec->fields[m].size <= off)
			l = m + 1;
		else
			r = m;
	}
	return l;
}

/* Kinds of member a by-value struct or union may be composed of. */
enum btf_member_kind {
	BTF_MEMBER_SCALAR	= BIT(0), /* an int or an enum */
	BTF_MEMBER_ARENA_PTR	= BIT(1), /* a pointer carrying the "arena" type tag */
};

bool btf_struct_is_composed_of(struct bpf_verifier_env *env, const struct btf *btf,
			       const struct btf_type *t, u32 member_kinds);
u32 btf_func_arg_align(const struct btf *btf, const struct btf_type *t);

int bpf_find_subprog(struct bpf_verifier_env *env, int off);
bool bpf_is_throw_kfunc(struct bpf_insn *insn);
int bpf_compute_const_regs(struct bpf_verifier_env *env);
int bpf_prune_dead_branches(struct bpf_verifier_env *env);
int bpf_check_cfg(struct bpf_verifier_env *env);
void bpf_free_subprog_jts(struct bpf_verifier_env *env);
int bpf_compute_postorder(struct bpf_verifier_env *env);

struct bpf_map_desc {
	struct bpf_map *ptr;
	int uid;
};

/* The last initialized dynptr; Populated by process_dynptr_func() */
struct bpf_dynptr_desc {
	enum bpf_dynptr_type type;
	u32 id;
	u32 parent_id;
};

/*
 * The last seen rereferenced object; Updated by update_ref_obj() when a register refers to a
 * referenced object. Used when the helper or kfunc is casting a referenced object, returning
 * allocated memory derived from referenced object or creating a dynptr with a referenced
 * object as parent.
 */
struct ref_obj_desc {
	u32 id;
	u32 parent_id;
	u8 cnt;
};

/*
 * Generic MEM_UNINIT arguments, indexed by ABI slot. var_size_mask excludes
 * variable-sized buffers from raw mode without losing the output annotation.
 * size records constant ranges to mark initialized after checking all arguments,
 * only when the caller is allowed to read uninitialized stack memory.
 */
struct arg_raw_mem_desc {
	u16 mask;
	u16 var_size_mask;
	int size[MAX_BPF_FUNC_ARGS];
};

/* Size of PTR_TO_MEM returned, taken from a constant allocation-size argument */
struct ret_mem_desc {
	u32 size;
	bool found;
};

/* A constant scalar argument; Populated by process_const_arg() */
struct arg_constant_desc {
	u64 value;
	bool found;
};

struct bpf_call_arg_meta {
	/* Common */
	struct btf *btf;
	u32 func_id;
	const struct bpf_func_proto *fn;
	const struct btf_type *func_proto;
	u8 release_regno;
	u32 ret_btf_id;
	u32 subprogno;
	struct bpf_map_desc map;
	struct bpf_dynptr_desc dynptr;
	struct ref_obj_desc ref_obj;
	struct ret_mem_desc ret_mem;
	struct arg_raw_mem_desc arg_raw_mem;

	/* Only set by subprog */
	bool subprog_may_change_pkt;
	bool subprog_is_static;

	/* Only set by kfunc */
	bool r0_rdonly;
	u32 kfunc_flags;
	const char *func_name;
	struct arg_constant_desc arg_constant;
	/* The type of the dynptr that the kfunc writes through */
	enum bpf_dynptr_type dynptr_write_type;
	/* The buffer of bpf_dynptr_slice() or bpf_dynptr_slice_rdwr() */
	struct bpf_stack_range slice_buf;

	/* arg_{btf,btf_id,owning_ref} are used by kfunc-specific handling,
	 * generally to pass info about user-defined local kptr types to later
	 * verification logic
	 *   bpf_obj_drop/bpf_percpu_obj_drop
	 *     Record the local kptr type to be drop'd
	 *   bpf_refcount_acquire (via ARG_PTR_TO_REFCOUNTED_KPTR arg type)
	 *     Record the local kptr type to be refcount_incr'd and use
	 *     arg_owning_ref to determine whether refcount_acquire should be
	 *     fallible
	 */
	struct btf *arg_btf;
	u32 arg_btf_id;
	bool arg_owning_ref;

	struct {
		struct btf_field *field;
	} arg_list_head;
	struct {
		struct btf_field *field;
	} arg_rbtree_root;
	struct {
		u8 spi;
		u8 frameno;
	} iter;

	/* Only set by helper */
	u64 msize_max_value;
	u64 max_map_key;
	struct btf *ret_btf;
	struct btf_field *kptr_field;
};

int bpf_get_helper_proto(struct bpf_verifier_env *env, int func_id,
			 const struct bpf_func_proto **ptr);
int bpf_fetch_kfunc_arg_meta(struct bpf_verifier_env *env, s32 func_id,
			     s16 offset, struct bpf_call_arg_meta *meta);
bool bpf_is_async_callback_calling_insn(struct bpf_insn *insn);
bool bpf_is_sync_callback_calling_insn(struct bpf_insn *insn);
static inline bool bpf_is_iter_next_kfunc(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_ITER_NEXT;
}

static inline bool bpf_is_kfunc_sleepable(struct bpf_call_arg_meta *meta)
{
	return meta->kfunc_flags & KF_SLEEPABLE;
}
bool bpf_is_kfunc_pkt_changing(struct bpf_call_arg_meta *meta);
bool bpf_grow_array(struct bpf_verifier_env *env, void *array, u32 *cap, u32 cnt, size_t size);
struct bpf_iarray *bpf_iarray_realloc(struct bpf_iarray *old, size_t n_elem);
int bpf_copy_insn_array_uniq(struct bpf_map *map, u32 start, u32 end, u32 *off);
bool bpf_insn_is_cond_jump(u8 code);
bool bpf_is_may_goto_insn(struct bpf_insn *insn);
bool bpf_kfunc_may_dump_stack(const struct bpf_insn *insn);

void bpf_verbose_insn(struct bpf_verifier_env *env, struct bpf_insn *insn);
bool bpf_get_call_summary(struct bpf_verifier_env *env, struct bpf_insn *call,
			  struct bpf_call_summary *cs);
/* Stack effects used for liveness; must_write implies may_write. */
struct arg_access_info {
	u32 size;		/* Maximum extent; U32_MAX if unknown. */
	u8 may_read:1;		/* Incoming contents or initialization may be needed. */
	u8 may_write:1;
	u8 must_write:1;	/* Prior verifier state is destroyed throughout size. */
	u8 bytes_only:1;	/* The read cannot fill a register with a spilled pointer. */
};

struct arg_access_info
bpf_helper_stack_access_bytes(struct bpf_verifier_env *env,
			      struct bpf_insn *insn, int arg, int insn_idx);
struct arg_access_info
bpf_kfunc_stack_access_bytes(struct bpf_verifier_env *env,
			     struct bpf_insn *insn, int arg, int insn_idx);
struct arg_access_info
bpf_global_subprog_stack_access_bytes(struct bpf_verifier_env *env,
				      struct bpf_insn *insn, int arg, int insn_idx);
int bpf_compute_subprog_arg_access(struct bpf_verifier_env *env);
bool bpf_same_memory_origin(const struct bpf_reg_state *reg_a,
			    const struct bpf_reg_state *reg_b);
void bpf_blur_far_offset(struct bpf_verifier_env *env, struct bpf_reg_state *reg);
void bpf_trim_pkt_range(struct bpf_reg_state *reg, s64 smax);
void scalar_set_unknown(struct scalar *s);
void scalar_set_const(struct scalar *s, u64 imm);
void scalar_step_scale(struct scalar *dst, s64 amount);
void scalar_add(struct scalar *dst, const struct scalar *a, const struct scalar *b);
void scalar_alu(struct scalar *dst, const struct scalar *src, const struct bpf_insn *insn);
bool scalar_intersect(struct scalar *dst, const struct scalar *src, u32 bits);
void scalar_union(struct scalar *acc, const struct scalar *src);
void scalar_widen(struct scalar *s, const struct scalar *old, s64 min_threshold, s64 max_threshold);

int bpf_stack_liveness_init(struct bpf_verifier_env *env);
void bpf_stack_liveness_free(struct bpf_verifier_env *env);
int bpf_live_stack_query_init(struct bpf_verifier_env *env, struct bpf_verifier_state *st);
bool bpf_stack_slot_alive(struct bpf_verifier_env *env, u32 frameno, u32 spi);
bool bpf_stack_slot_filled(struct bpf_verifier_env *env, u32 frameno, u32 spi);
int bpf_compute_live_registers(struct bpf_verifier_env *env);

#define BPF_MAP_KEY_POISON	(1ULL << 63)
#define BPF_MAP_KEY_SEEN	(1ULL << 62)

static inline bool bpf_map_ptr_poisoned(const struct bpf_insn_aux_data *aux)
{
	return aux->map_ptr_state.poison;
}

static inline bool bpf_map_ptr_unpriv(const struct bpf_insn_aux_data *aux)
{
	return aux->map_ptr_state.unpriv;
}

static inline bool bpf_map_key_poisoned(const struct bpf_insn_aux_data *aux)
{
	return aux->map_key_state & BPF_MAP_KEY_POISON;
}

static inline bool bpf_map_key_unseen(const struct bpf_insn_aux_data *aux)
{
	return !(aux->map_key_state & BPF_MAP_KEY_SEEN);
}

static inline u64 bpf_map_key_immediate(const struct bpf_insn_aux_data *aux)
{
	return aux->map_key_state & ~(BPF_MAP_KEY_SEEN | BPF_MAP_KEY_POISON);
}

static inline bool bpf_is_mem_insn(struct bpf_insn *insn)
{
	if (BPF_CLASS(insn->code) != BPF_ST &&
	    BPF_CLASS(insn->code) != BPF_STX &&
	    BPF_CLASS(insn->code) != BPF_LDX)
		return false;

	if (insn->code == (BPF_ST | BPF_NOSPEC))
		return false;

	return (BPF_MODE(insn->code) == BPF_MEM ||
		BPF_MODE(insn->code) == BPF_MEMSX ||
		BPF_MODE(insn->code) == BPF_ATOMIC);
}

#define MAX_PACKET_OFF 0xffff
#define CALLER_SAVED_REGS 6

enum bpf_reg_arg_type {
	SRC_OP,		/* register is used as source operand */
	DST_OP,		/* register is used as destination operand */
	DST_OP_NO_MARK	/* same as above, check only, don't mark */
};

struct bpf_kfunc_desc {
	struct btf_func_model func_model;
	struct bpf_func_proto proto;
	u32 func_id;
	u16 offset;
	unsigned long addr;
};

struct bpf_kfunc_desc_tab {
	struct bpf_kfunc_desc *descs;
	u32 nr_descs;
};

static inline void bpf_free_kfunc_tab(struct bpf_kfunc_desc_tab *tab)
{
	if (tab)
		kvfree(tab->descs);
	kfree(tab);
}

/* Functions exported from verifier.c, used by fixups.c */
bool bpf_allow_tail_call_in_subprogs(struct bpf_verifier_env *env);
bool bpf_verifier_inlines_helper_call(struct bpf_verifier_env *env, s32 imm);
int bpf_add_kfunc_call(struct bpf_verifier_env *env, u32 func_id, u16 offset);
int bpf_fixup_kfunc_call(struct bpf_verifier_env *env, struct bpf_insn *insn,
			 struct bpf_insn *insn_buf, int insn_idx, int *cnt);

/* Functions exported from verifier.c, used by trampoline.c */
int bpf_check_attach_btf_id_multi(struct bpf_verifier_log *log, struct btf *btf,
				  struct bpf_prog *prog, u32 btf_id,
				  struct bpf_attach_target_info *tgt_info);

/* Functions in fixups.c, called from bpf_check() */
void bpf_clear_insn_aux_data(struct bpf_verifier_env *env, int start, int len);
int bpf_remove_fastcall_spills_fills(struct bpf_verifier_env *env);
int bpf_optimize_bpf_loop(struct bpf_verifier_env *env);
void bpf_opt_hard_wire_dead_code_branches(struct bpf_verifier_env *env);
int bpf_opt_remove_dead_code(struct bpf_verifier_env *env);
int bpf_opt_remove_nops(struct bpf_verifier_env *env);
void bpf_lower_cast_mov(struct bpf_verifier_env *env);
int bpf_insert_arena_stack(struct bpf_verifier_env *env);
int bpf_opt_subreg_zext_lo32_rnd_hi32(struct bpf_verifier_env *env, const union bpf_attr *attr);
int bpf_convert_ctx_accesses(struct bpf_verifier_env *env);
int bpf_jit_subprogs(struct bpf_verifier_env *env);
int bpf_check_unwind_gotos(struct bpf_verifier_env *env);
int bpf_fixup_call_args(struct bpf_verifier_env *env);
int bpf_do_misc_fixups(struct bpf_verifier_env *env);
int bpf_insn_def32(struct bpf_prog *prog, struct bpf_insn *insn);
#ifdef CONFIG_BPF_SYSCALL
struct bpf_insn *bpf_patch_list_add(struct bpf_verifier_env *env, u32 off,
				    const struct bpf_insn *patch, u32 len);
int bpf_patch_list_commit(struct bpf_verifier_env *env);
void bpf_patch_list_free(struct bpf_verifier_env *env);
#else
static inline struct bpf_insn *bpf_patch_list_add(struct bpf_verifier_env *env, u32 off,
						  const struct bpf_insn *patch, u32 len)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static inline int bpf_patch_list_commit(struct bpf_verifier_env *env)
{
	return -EOPNOTSUPP;
}

static inline void bpf_patch_list_free(struct bpf_verifier_env *env)
{
}
#endif
int bpf_patch_list_del(struct bpf_verifier_env *env, u32 off);
int bpf_patch_list_append(struct bpf_verifier_env *env, u32 off,
			  const struct bpf_insn *insns, u32 cnt);
int bpf_patch_list_insert(struct bpf_verifier_env *env, u32 off,
			  const struct bpf_insn *insns, u32 cnt);

int bpf_flip_opcode(u32 opcode);
u8 bpf_rev_opcode(u8 opcode);

int bpf_compute_idoms(struct bpf_verifier_env *env);
int bpf_compute_loops(struct bpf_verifier_env *env);
int bpf_loop_at_index(struct bpf_verifier_env *env, u32 idx);
int bpf_loop_spine_end(struct bpf_verifier_env *env, const struct bpf_loop *loop);
int bpf_flow_insn_after(struct bpf_verifier_env *env, int idx);
bool bpf_is_nested_loop(struct bpf_verifier_env *env, int inner_header, int outer_header);
u32 bpf_loop_thresholds_below(const struct bpf_loop *loop, s64 k);
int bpf_loop_collect_thresholds(struct bpf_verifier_env *env, struct bpf_loop *loop);
int bpf_insn_callee(struct bpf_verifier_env *env, int idx);

/* equation.c */
int bpf_equation_env_init(struct bpf_verifier_env *env);
void bpf_equation_env_free(struct bpf_verifier_env *env);
int bpf_equations_copy(struct bpf_verifier_env *env, struct bpf_equations *dst,
		       const struct bpf_equations *src);
void bpf_equations_free(struct bpf_equations *eqs);
void bpf_equations_clean(struct bpf_verifier_env *env, struct bpf_verifier_state *st);
s64 bpf_equations_max_sum(struct bpf_verifier_env *env, int regno1, int regno2);
void bpf_equations_before_insn(struct bpf_verifier_env *env);
int bpf_equations_after_insn(struct bpf_verifier_env *env);
void bpf_equations_forget_xreg(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
			       u64 xreg);
void bpf_equations_spill(struct bpf_verifier_env *env, struct bpf_func_state *frame, int spi,
			 int regno);
void bpf_equations_fill(struct bpf_verifier_env *env, struct bpf_func_state *frame, int spi,
			int size);
void bpf_equations_refine_all(struct bpf_verifier_env *env, struct bpf_verifier_state *st);
void bpf_equations_refine_by_reg(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
				 u32 regno);
void bpf_equations_jump(struct bpf_verifier_env *env, struct bpf_verifier_state *st, int idx,
			bool taken);
u16 bpf_args_with_equation(const struct bpf_verifier_state *st);
void bpf_equations_fork(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
			const struct scalar *part);
void bpf_equations_next_trip(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
			     u32 depth);
bool bpf_equations_subsume(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
			   const struct bpf_verifier_state *cur);
void bpf_equations_print(struct bpf_verifier_env *env, const struct bpf_verifier_state *st);
void bpf_equations_pre_join(struct bpf_verifier_env *env, struct bpf_verifier_state *dst,
			    const struct bpf_verifier_state *src, struct bpf_loop *leftover_loop,
			    bool widen);
void bpf_equations_post_join(struct bpf_verifier_env *env, struct bpf_verifier_state *dst,
			     const struct bpf_verifier_state *src);
u32 bpf_equations_bytes(const struct bpf_equations *eqs);
/* equation_join.c */
bool bpf_equations_join_forgets(struct bpf_verifier_env *env, const struct bpf_verifier_state *a,
				const struct bpf_verifier_state *b, u32 fr,
				const unsigned long *data_deps, const unsigned long *xregs,
				u32 bits);
u32 bpf_equations_hash(struct bpf_verifier_env *env, const struct bpf_verifier_state *st, u32 fr,
		       const unsigned long *xregs, u32 bits);
void bpf_collect_iv_thresholds(struct bpf_verifier_env *env);
int bpf_guess_first_trips(struct bpf_verifier_env *env, struct bpf_verifier_state *st,
			  struct bpf_loop *loop);
bool bpf_steps_are_constant(struct bpf_verifier_env *env, const struct loop_stack_entry *entry,
			    const unsigned long *iv_xregs, bool infinite, u64 factor);
void bpf_fast_forward_xregs(struct bpf_verifier_env *env, const struct bpf_verifier_state *old,
			    struct bpf_verifier_state *cur, u64 factor, unsigned long *iv_xregs);

void scalar_bounds_sync(struct scalar *s);
bool scalar_subsumes(const struct scalar *old, const struct scalar *cur);
bool scalars_fit_in_bits(const struct scalar *a, const struct scalar *b, u32 bits);
void scalars_refine_cond_op(struct scalar *a, struct scalar *b, u8 opcode, bool is_jmp32);

static inline u8 bpf_signed_opcode(u8 op)
{
	if (op == BPF_JLT || op == BPF_JLE)
		return op + BPF_JSLT - BPF_JLT;
	return op == BPF_JGT || op == BPF_JGE ? op + BPF_JSGT - BPF_JGT : op;
}

/* True if pkt_bytes_left() is valid */
static inline bool pkt_has_bytes_left(const struct bpf_reg_state *reg)
{
	return reg->range >= 0 && reg_smin(reg) >= -MAX_PACKET_OFF &&
	       reg_smax(reg) <= MAX_PACKET_OFF;
}

/* How many bytes are checked from the start of the packet, wherever the pointer is */
static inline int pkt_min_len(const struct bpf_reg_state *reg)
{
	return reg->r64.size ? reg->pkt_min_len : max(reg->range, reg->pkt_min_len);
}

/* How many bytes are checked after a pointer to the packet */
static inline s64 pkt_bytes_left(const struct bpf_reg_state *reg)
{
	return reg->range - reg_smax(reg);
}

/* The loop that the frame is in, or NULL */
static inline struct loop_stack_entry *bpf_top_loop(const struct bpf_func_state *frame)
{
	return frame->loop_stack_cnt ? &frame->loop_stack[frame->loop_stack_cnt - 1] : NULL;
}

static inline u32 bpf_xreg_cnt(const struct bpf_verifier_state *st)
{
	u32 fr, nr = 0;

	for (fr = 0; fr <= st->curframe; fr++)
		nr += MAX_BPF_REG + bpf_stack_nr_slots(st->frame[fr]);
	return nr;
}

static inline bool bpf_slot_is_held(const struct bpf_stack_state *slot)
{
	u8 t = slot->slot_type[BPF_REG_SIZE - 1];

	return t == STACK_DYNPTR || t == STACK_ITER || t == STACK_IRQ_FLAG;
}

#endif /* _LINUX_BPF_VERIFIER_H */
