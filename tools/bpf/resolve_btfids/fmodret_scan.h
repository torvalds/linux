/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __RESOLVE_BTFIDS_FMODRET_SCAN_H
#define __RESOLVE_BTFIDS_FMODRET_SCAN_H

#include <stdint.h>

#include <bpf/btf.h>

#include "image.h"
#include "text_flow.h"

/* The bit for the pointer at offset OFF of a struct */
#define FPTR_BIT(off)	BIT_ULL((off) / 8 % 64)

/* The function at an address, whatever its names are. Its instructions are not kept */
struct func {
	uint64_t addr;
	const struct image_func *sym;
	/* See scan_set_proto(). PROTO can be NULL, and is valid until BTF changes */
	const struct btf_type *proto;
	u32 pointers;	/* the registers */
	u64 fptr_mask;	/* FPTR_BIT() of each table entry for it, see scan_func_ptrs() */
	/* See scan_func() */
	int64_t *values;
	u32 nr_values;
	bool async;
	int err;
	/* For fmodret_calls.c */
	struct call_site *calls;
	u32 nr_calls;
	DECLARE_BITMAP(pruned, TEXT_NR_ERRNOS);
	bool has_direct_caller;
	bool request_handler;	/* It is a syscall, or takes one of request_types[] */
	bool user_visible;	/* Its error goes to user space, see mark_user_visible() */
	u64 proto_hash;
	struct hlist_node node;
};

/* Each thread works on a copy */
struct scan {
	const struct image *img;
	const struct btf *btf;
	uint64_t return_thunk;
	uint64_t indirect_thunks[TEXT_MAX_REGS];
	uint64_t warn_thunk;
	uint64_t entry_hook;
	struct func *funcs;	/* one for each of img->funcs, sorted by address */
	size_t *next_func;	/* the first one which no thread has taken */
	/* The function which is being looked at */
	struct text_flow flow;
	size_t max_insns;
};

#define for_each_func(s, f)	for (f = (s)->funcs; f < (s)->funcs + (s)->img->nr_funcs; f++)

static inline bool returns_void(const struct func *f)
{
	return f->proto && !f->proto->type;
}

/* Return NULL, after a message, if the code of IMG cannot be read */
struct scan *scan_open(const struct image *img, const struct btf *btf);
void scan_close(struct scan *scan);
/* Return the function which begins at ADDR, or NULL */
struct func *scan_func_at(const struct scan *scan, uint64_t addr);
/*
 * FUNC takes pointers in the argument registers POINTERS: bit N is the one with
 * number N. If PROTO returns nothing, a call changes the objects which they point to.
 */
void scan_set_proto(struct scan *scan, const struct image_func *func, unsigned int pointers,
		    const struct btf_type *proto);
/* Read the code of the functions, when their prototypes are set. Return 0 or -ENOMEM */
int scan_run(struct scan *scan);
/*
 * Get the constants which FUNC returns and whose low 32 bits are an error. Set
 * VALUES to what the return value register holds then.
 * Leave out a constant if each path from the entry to its return has an effect
 * on an object which FUNC gets a pointer to, see text_flow.h.
 * A function which ftrace cannot patch has none: no program can attach to it.
 * Set ASYNC if any instruction of FUNC loads -EINPROGRESS, whether it is left
 * out or not.
 * Return how many there are, or -EINVAL if the code cannot be decoded.
 */
int scan_func(struct scan *scan, const struct image_func *func, const int64_t **values,
	      bool *async);

/* Record the call sites of F, whose code is in scan->flow. Return 0 or -ENOMEM */
int collect_call_sites(const struct scan *scan, struct func *f);
/* After scan_run(): remove the errnos which are unsafe to inject. VERBOSE logs them */
void prune_errnos(const struct scan *scan, bool verbose);

#endif
