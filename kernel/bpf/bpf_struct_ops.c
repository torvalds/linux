// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2019 Facebook */

#include <linux/bpf.h>
#include <linux/bpf_verifier.h>
#include <linux/btf.h>
#include <linux/filter.h>
#include <linux/slab.h>
#include <linux/numa.h>
#include <linux/seq_file.h>
#include <linux/refcount.h>
#include <linux/mutex.h>
#include <linux/btf_ids.h>
#include <linux/rcupdate_wait.h>
#include <linux/poll.h>
#include <linux/bpf-cgroup.h>
#include "../tools/lib/bpf/relo_core.h"

struct bpf_struct_ops_value {
	struct bpf_struct_ops_common_value common;
	char data[] ____cacheline_aligned_in_smp;
};

#define MAX_TRAMP_IMAGE_PAGES 8

struct bpf_struct_ops_map {
	struct bpf_map map;
	const struct bpf_struct_ops_desc *st_ops_desc;
	/* protect map_update */
	struct mutex lock;
	/* link has all the bpf_links that is populated
	 * to the func ptr of the kernel's struct
	 * (in kvalue.data).
	 */
	struct bpf_link **links;
	/* ksyms for bpf trampolines */
	struct bpf_ksym **ksyms;
	u32 funcs_cnt;
	u32 image_pages_cnt;
	/* image_pages is an array of pages that has all the trampolines
	 * that stores the func args before calling the bpf_prog.
	 */
	void *image_pages[MAX_TRAMP_IMAGE_PAGES];
	/* The owner moduler's btf. */
	struct btf *btf;
	/*
	 * Like in CO-RE "local" is what the BTF of the bpf object has.
	 * When local_type is set map_update_elem() takes this struct.
	 */
	struct btf *local_btf;
	const struct btf_type *local_type;
	/* uvalue->data stores the kernel struct
	 * (e.g. tcp_congestion_ops) that is more useful
	 * to userspace than the kvalue.  For example,
	 * the bpf_prog's id is stored instead of the kernel
	 * address of a func ptr.
	 */
	struct bpf_struct_ops_value *uvalue;
	/* kvalue.data stores the actual kernel's struct
	 * (e.g. tcp_congestion_ops) that will be
	 * registered to the kernel subsystem.
	 */
	struct bpf_struct_ops_value kvalue;
};

struct bpf_struct_ops_link {
	struct bpf_link link;
	struct bpf_map *map;
	wait_queue_head_t wait_hup;
};

static DEFINE_MUTEX(update_mutex);

#define VALUE_PREFIX "bpf_struct_ops_"
#define VALUE_PREFIX_LEN (sizeof(VALUE_PREFIX) - 1)

const struct bpf_verifier_ops bpf_struct_ops_verifier_ops = {
};

const struct bpf_prog_ops bpf_struct_ops_prog_ops = {
#ifdef CONFIG_NET
	.test_run = bpf_struct_ops_test_run,
#endif
};

BTF_ID_LIST(st_ops_ids)
BTF_ID(struct, module)
BTF_ID(struct, bpf_struct_ops_common_value)

enum {
	IDX_MODULE_ID,
	IDX_ST_OPS_COMMON_VALUE_ID,
};

extern struct btf *btf_vmlinux;

static bool is_valid_value_type(struct btf *btf, s32 value_id,
				const struct btf_type *type,
				const char *value_name)
{
	const struct btf_type *common_value_type;
	const struct btf_member *member;
	const struct btf_type *vt, *mt;

	vt = btf_type_by_id(btf, value_id);
	if (btf_vlen(vt) != 2) {
		pr_warn("The number of %s's members should be 2, but we get %d\n",
			value_name, btf_vlen(vt));
		return false;
	}
	member = btf_type_member(vt);
	mt = btf_type_by_id(btf, member->type);
	common_value_type = btf_type_by_id(btf_vmlinux,
					   st_ops_ids[IDX_ST_OPS_COMMON_VALUE_ID]);
	if (mt != common_value_type) {
		pr_warn("The first member of %s should be bpf_struct_ops_common_value\n",
			value_name);
		return false;
	}
	member++;
	mt = btf_type_by_id(btf, member->type);
	if (mt != type) {
		pr_warn("The second member of %s should be %s\n",
			value_name, btf_name_by_offset(btf, type->name_off));
		return false;
	}

	return true;
}

static void *bpf_struct_ops_image_alloc(void)
{
	void *image;
	int err;

	err = bpf_jit_charge_modmem(PAGE_SIZE);
	if (err)
		return ERR_PTR(err);
	image = arch_alloc_bpf_trampoline(PAGE_SIZE);
	if (!image) {
		bpf_jit_uncharge_modmem(PAGE_SIZE);
		return ERR_PTR(-ENOMEM);
	}

	return image;
}

void bpf_struct_ops_image_free(void *image)
{
	if (image) {
		arch_free_bpf_trampoline(image, PAGE_SIZE);
		bpf_jit_uncharge_modmem(PAGE_SIZE);
	}
}

#define MAYBE_NULL_SUFFIX "__nullable"
#define REFCOUNTED_SUFFIX "__ref"
#define ARENA_SUFFIX "__arena"
#define ARENA_MAYBE_NULL_SUFFIX "__arena__nullable"

/* Prepare argument info for every nullable argument of a member of a
 * struct_ops type.
 *
 * Initialize a struct bpf_struct_ops_arg_info according to type info of
 * the arguments of a stub function. (Check kCFI for more information about
 * stub functions.)
 *
 * Each member in the struct_ops type has a struct bpf_struct_ops_arg_info
 * to provide an array of struct bpf_ctx_arg_aux, which in turn provides
 * the information that used by the verifier to check the arguments of the
 * BPF struct_ops program assigned to the member. Here, we only care about
 * the arguments that are marked as __nullable, __ref or __arena.
 *
 * The array of struct bpf_ctx_arg_aux is eventually assigned to
 * prog->aux->ctx_arg_info of BPF struct_ops programs and passed to the
 * verifier. (See check_struct_ops_btf_id())
 *
 * arg_info->info will be the list of struct bpf_ctx_arg_aux if success. If
 * fails, it will be kept untouched.
 */
static int prepare_arg_info(struct btf *btf,
			    const char *st_ops_name,
			    const char *member_name,
			    const struct btf_type *func_proto, void *stub_func_addr,
			    struct btf_func_model *model,
			    struct bpf_struct_ops_arg_info *arg_info)
{
	const struct btf_type *stub_func_proto, *pointed_type;
	bool is_nullable = false, is_refcounted = false, is_arena = false;
	bool is_arena_nullable = false;
	const struct btf_param *stub_args, *args;
	struct bpf_ctx_arg_aux *info, *info_buf;
	u32 nargs, arg_no, info_cnt = 0;
	char ksym[KSYM_SYMBOL_LEN];
	const char *stub_fname;
	const char *suffix;
	s32 stub_func_id;
	u32 arg_btf_id;
	int offset;

	stub_fname = kallsyms_lookup((unsigned long)stub_func_addr, NULL, NULL, NULL, ksym);
	if (!stub_fname) {
		pr_warn("Cannot find the stub function name for the %s in struct %s\n",
			member_name, st_ops_name);
		return -ENOENT;
	}

	stub_func_id = btf_find_by_name_kind(btf, stub_fname, BTF_KIND_FUNC);
	if (stub_func_id < 0) {
		pr_warn("Cannot find the stub function %s in btf\n", stub_fname);
		return -ENOENT;
	}

	stub_func_proto = btf_type_by_id(btf, stub_func_id);
	stub_func_proto = btf_type_by_id(btf, stub_func_proto->type);

	/* Check if the number of arguments of the stub function is the same
	 * as the number of arguments of the function pointer.
	 */
	nargs = btf_type_vlen(func_proto);
	if (nargs != btf_type_vlen(stub_func_proto)) {
		pr_warn("the number of arguments of the stub function %s does not match the number of arguments of the member %s of struct %s\n",
			stub_fname, member_name, st_ops_name);
		return -EINVAL;
	}

	if (!nargs)
		return 0;

	args = btf_params(func_proto);
	stub_args = btf_params(stub_func_proto);

	info_buf = kzalloc_objs(*info_buf, nargs);
	if (!info_buf)
		return -ENOMEM;

	/* Prepare info for every nullable argument */
	info = info_buf;
	for (arg_no = 0; arg_no < nargs; arg_no++) {
		bool ptr_to_arena, ptr_to_struct;

		/*
		 * Skip arguments that are not suffixed with "__arena__nullable",
		 * "__arena", "__nullable", or "__ref".
		 */
		is_arena_nullable = btf_param_match_suffix(btf, &stub_args[arg_no],
							   ARENA_MAYBE_NULL_SUFFIX);
		is_arena = btf_param_match_suffix(btf, &stub_args[arg_no], ARENA_SUFFIX);
		is_nullable = !is_arena_nullable &&
			      btf_param_match_suffix(btf, &stub_args[arg_no], MAYBE_NULL_SUFFIX);
		is_refcounted = btf_param_match_suffix(btf, &stub_args[arg_no],
						       REFCOUNTED_SUFFIX);

		if (is_arena_nullable)
			suffix = ARENA_MAYBE_NULL_SUFFIX;
		else if (is_arena)
			suffix = ARENA_SUFFIX;
		else if (is_nullable)
			suffix = MAYBE_NULL_SUFFIX;
		else if (is_refcounted)
			suffix = REFCOUNTED_SUFFIX;
		else
			continue;

		/*
		 * Should be a pointer to struct, or any pointer for __arena or
		 * __arena__nullable.
		 */
		pointed_type = btf_type_resolve_ptr(btf, args[arg_no].type, &arg_btf_id);
		ptr_to_arena = pointed_type && (is_arena || is_arena_nullable);
		ptr_to_struct = pointed_type && btf_type_is_struct(pointed_type);
		if (!ptr_to_arena && !ptr_to_struct) {
			pr_warn("stub function %s has %s tagging to an unsupported type\n",
				stub_fname, suffix);
			goto err_out;
		}

		offset = btf_ctx_arg_offset(btf, func_proto, arg_no);
		if (offset < 0) {
			pr_warn("stub function %s has an invalid trampoline ctx offset for arg#%u\n",
				stub_fname, arg_no);
			goto err_out;
		}

		if (args[arg_no].type != stub_args[arg_no].type) {
			pr_warn("arg#%u type in stub function %s does not match with its original func_proto\n",
				arg_no, stub_fname);
			goto err_out;
		}

		/* Fill the information of the new argument */
		info->btf_id = arg_btf_id;
		info->btf = btf;
		info->offset = offset;
		if (is_arena || is_arena_nullable) {
			/*
			 * Both types get PTR_TO_ARENA. In verifier state,
			 * PTR_TO_ARENA encompasses potential NULL values, but
			 * we do not force the program to check it, or maintain
			 * precision around it, since it has no safety implication.
			 */
			info->reg_type = PTR_TO_ARENA;
			model->arg_flags[arg_no] |= BTF_FMODEL_ARENA_ARG;
			if (is_arena_nullable)
				model->arg_flags[arg_no] |= BTF_FMODEL_NULLABLE_ARG;
		} else if (is_nullable) {
			info->reg_type = PTR_TRUSTED | PTR_TO_BTF_ID | PTR_MAYBE_NULL;
		} else if (is_refcounted) {
			info->reg_type = PTR_TRUSTED | PTR_TO_BTF_ID;
			info->refcounted = true;
		}

		info++;
		info_cnt++;
	}

	if (info_cnt) {
		arg_info->info = info_buf;
		arg_info->cnt = info_cnt;
	} else {
		kfree(info_buf);
	}

	return 0;

err_out:
	kfree(info_buf);

	return -EINVAL;
}

/* Clean up the arg_info in a struct bpf_struct_ops_desc. */
void bpf_struct_ops_desc_release(struct bpf_struct_ops_desc *st_ops_desc)
{
	struct bpf_struct_ops_arg_info *arg_info;
	int i;

	arg_info = st_ops_desc->arg_info;
	for (i = 0; i < btf_type_vlen(st_ops_desc->type); i++)
		kfree(arg_info[i].info);

	kfree(arg_info);
}

static bool is_module_member(const struct btf *btf, u32 id)
{
	const struct btf_type *t;

	t = btf_type_resolve_ptr(btf, id, NULL);
	if (!t)
		return false;

	if (!__btf_type_is_struct(t) && !btf_type_is_fwd(t))
		return false;

	return !strcmp(btf_name_by_offset(btf, t->name_off), "module");
}

int bpf_struct_ops_supported(const struct bpf_struct_ops *st_ops, u32 moff)
{
	void *func_ptr = *(void **)(st_ops->cfi_stubs + moff);

	return func_ptr ? 0 : -ENOTSUPP;
}

int bpf_struct_ops_desc_init(struct bpf_struct_ops_desc *st_ops_desc,
			     struct btf *btf,
			     struct bpf_verifier_log *log)
{
	struct bpf_struct_ops *st_ops = st_ops_desc->st_ops;
	struct bpf_struct_ops_arg_info *arg_info;
	const struct btf_member *member;
	const struct btf_type *t;
	s32 type_id, value_id;
	char value_name[128];
	const char *mname;
	int i, err;

	if (strlen(st_ops->name) + VALUE_PREFIX_LEN >=
	    sizeof(value_name)) {
		pr_warn("struct_ops name %s is too long\n",
			st_ops->name);
		return -EINVAL;
	}
	sprintf(value_name, "%s%s", VALUE_PREFIX, st_ops->name);

	if (!st_ops->cfi_stubs) {
		pr_warn("struct_ops for %s has no cfi_stubs\n", st_ops->name);
		return -EINVAL;
	}

	type_id = btf_find_by_name_kind(btf, st_ops->name,
					BTF_KIND_STRUCT);
	if (type_id < 0) {
		pr_warn("Cannot find struct %s in %s\n",
			st_ops->name, btf_get_name(btf));
		return -EINVAL;
	}
	t = btf_type_by_id(btf, type_id);
	if (btf_type_vlen(t) > BPF_STRUCT_OPS_MAX_NR_MEMBERS) {
		pr_warn("Cannot support #%u members in struct %s\n",
			btf_type_vlen(t), st_ops->name);
		return -EINVAL;
	}

	value_id = btf_find_by_name_kind(btf, value_name,
					 BTF_KIND_STRUCT);
	if (value_id < 0) {
		pr_warn("Cannot find struct %s in %s\n",
			value_name, btf_get_name(btf));
		return -EINVAL;
	}
	if (!is_valid_value_type(btf, value_id, t, value_name))
		return -EINVAL;

	arg_info = kzalloc_objs(*arg_info, btf_type_vlen(t));
	if (!arg_info)
		return -ENOMEM;

	st_ops_desc->arg_info = arg_info;
	st_ops_desc->type = t;
	st_ops_desc->type_id = type_id;
	st_ops_desc->value_id = value_id;
	st_ops_desc->value_type = btf_type_by_id(btf, value_id);

	for_each_member(i, t, member) {
		const struct btf_type *func_proto, *ret_type;
		void **stub_func_addr;
		u32 moff;

		moff = __btf_member_bit_offset(t, member) / 8;
		mname = btf_name_by_offset(btf, member->name_off);
		if (!*mname) {
			pr_warn("anon member in struct %s is not supported\n",
				st_ops->name);
			err = -EOPNOTSUPP;
			goto errout;
		}

		if (__btf_member_bitfield_size(t, member)) {
			pr_warn("bit field member %s in struct %s is not supported\n",
				mname, st_ops->name);
			err = -EOPNOTSUPP;
			goto errout;
		}

		if (!st_ops_ids[IDX_MODULE_ID] && is_module_member(btf, member->type)) {
			pr_warn("'struct module' btf id not found. Is CONFIG_MODULES enabled? bpf_struct_ops '%s' needs module support.\n",
				st_ops->name);
			err = -EOPNOTSUPP;
			goto errout;
		}

		func_proto = btf_type_resolve_func_ptr(btf,
						       member->type,
						       NULL);

		/* The member is not a function pointer or
		 * the function pointer is not supported.
		 */
		if (!func_proto || bpf_struct_ops_supported(st_ops, moff))
			continue;

		if (func_proto->type) {
			ret_type = btf_type_resolve_ptr(btf, func_proto->type, NULL);
			if (ret_type && !__btf_type_is_struct(ret_type)) {
				pr_warn("func ptr %s in struct %s returns non-struct pointer, which is not supported\n",
					mname, st_ops->name);
				err = -EOPNOTSUPP;
				goto errout;
			}
		}

		if (btf_distill_func_proto(log, btf,
					   func_proto, mname,
					   &st_ops->func_models[i])) {
			pr_warn("Error in parsing func ptr %s in struct %s\n",
				mname, st_ops->name);
			err = -EINVAL;
			goto errout;
		}

		/*
		 * A >8 byte return value is passed back in a register pair,
		 * which the struct_ops trampoline does not preserve (only
		 * 8 bytes of the return value are saved and restored).
		 */
		if (st_ops->func_models[i].ret_size > 8) {
			pr_warn("func ptr %s in struct %s has a >8 byte return value, which is not supported\n",
				mname, st_ops->name);
			err = -EOPNOTSUPP;
			goto errout;
		}

		stub_func_addr = *(void **)(st_ops->cfi_stubs + moff);
		err = prepare_arg_info(btf, st_ops->name, mname,
				       func_proto, stub_func_addr,
				       &st_ops->func_models[i],
				       arg_info + i);
		if (err)
			goto errout;
	}

	if (st_ops->init(btf)) {
		pr_warn("Error in init bpf_struct_ops %s\n",
			st_ops->name);
		err = -EINVAL;
		goto errout;
	}

	return 0;

errout:
	bpf_struct_ops_desc_release(st_ops_desc);

	return err;
}

static int bpf_struct_ops_map_get_next_key(struct bpf_map *map, void *key,
					   void *next_key)
{
	if (key && *(u32 *)key == 0)
		return -ENOENT;

	*(u32 *)next_key = 0;
	return 0;
}

int bpf_struct_ops_map_sys_lookup_elem(struct bpf_map *map, void *key,
				       void *value)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	struct bpf_struct_ops_value *uvalue, *kvalue;
	enum bpf_struct_ops_state state;
	s64 refcnt;

	if (unlikely(*(u32 *)key != 0))
		return -ENOENT;

	kvalue = &st_map->kvalue;
	/* Pair with smp_store_release() during map_update */
	state = smp_load_acquire(&kvalue->common.state);
	if (state == BPF_STRUCT_OPS_STATE_INIT) {
		memset(value, 0, map->value_size);
		return 0;
	}

	/* No lock is needed.  state and refcnt do not need
	 * to be updated together under atomic context.
	 */
	uvalue = value;
	memcpy(uvalue, st_map->uvalue, map->value_size);
	uvalue->common.state = state;

	/* This value offers the user space a general estimate of how
	 * many sockets are still utilizing this struct_ops for TCP
	 * congestion control. The number might not be exact, but it
	 * should sufficiently meet our present goals.
	 */
	refcnt = atomic64_read(&map->refcnt) - atomic64_read(&map->usercnt);
	refcount_set(&uvalue->common.refcnt, max_t(s64, refcnt, 0));

	return 0;
}

static void *bpf_struct_ops_map_lookup_elem(struct bpf_map *map, void *key)
{
	return ERR_PTR(-EINVAL);
}

static void bpf_struct_ops_map_put_progs(struct bpf_struct_ops_map *st_map)
{
	u32 i;

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->links[i])
			break;
		bpf_link_put(st_map->links[i]);
		st_map->links[i] = NULL;
	}
}

/* Kfuncs get aux of the owner. It knows the map of its entries until they are in two maps. */
static void entry_assoc(struct bpf_prog_aux *aux, struct bpf_map *map)
{
	guard(spinlock_irqsave)(&aux->st_ops_assoc_lock);

	if (!aux->st_ops_links)
		rcu_assign_pointer(aux->st_ops_assoc, map);
	if (rcu_access_pointer(aux->st_ops_assoc) == map)
		aux->st_ops_links++;
	else
		rcu_assign_pointer(aux->st_ops_assoc, BPF_PTR_POISON);
}

static void entry_disassoc(struct bpf_prog_aux *aux, struct bpf_map *map)
{
	guard(spinlock_irqsave)(&aux->st_ops_assoc_lock);

	if (rcu_access_pointer(aux->st_ops_assoc) == map && !--aux->st_ops_links)
		RCU_INIT_POINTER(aux->st_ops_assoc, NULL);
}

static void bpf_struct_ops_map_dissoc_progs(struct bpf_struct_ops_map *st_map)
{
	struct bpf_prog *prog;
	u32 i;

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->links[i])
			break;
		prog = st_map->links[i]->prog;
		if (prog->aux->is_entry)
			entry_disassoc(prog->aux->main_prog_aux, &st_map->map);
		else
			bpf_prog_disassoc_struct_ops(prog);
	}
}

static void bpf_struct_ops_map_free_image(struct bpf_struct_ops_map *st_map)
{
	int i;

	for (i = 0; i < st_map->image_pages_cnt; i++)
		bpf_struct_ops_image_free(st_map->image_pages[i]);
	st_map->image_pages_cnt = 0;
}

static int check_zero_holes(const struct btf *btf, const struct btf_type *t, const void *data)
{
	const struct btf_member *member;
	u32 i, moff, msize, prev_mend = 0;
	const struct btf_type *mtype;

	for_each_member(i, t, member) {
		moff = __btf_member_bit_offset(t, member) / 8;
		if (moff > prev_mend &&
		    memchr_inv(data + prev_mend, 0, moff - prev_mend))
			return -EINVAL;

		mtype = btf_type_by_id(btf, member->type);
		mtype = btf_resolve_size(btf, mtype, &msize);
		if (IS_ERR(mtype))
			return PTR_ERR(mtype);
		prev_mend = moff + msize;
	}

	if (t->size > prev_mend &&
	    memchr_inv(data + prev_mend, 0, t->size - prev_mend))
		return -EINVAL;

	return 0;
}

static void bpf_struct_ops_link_release(struct bpf_link *link)
{
}

static void bpf_struct_ops_link_dealloc(struct bpf_link *link)
{
	struct bpf_tramp_link *tlink = container_of(link, struct bpf_tramp_link, link);

	kfree(tlink);
}

const struct bpf_link_ops bpf_struct_ops_link_lops = {
	.release = bpf_struct_ops_link_release,
	.dealloc = bpf_struct_ops_link_dealloc,
};

int bpf_struct_ops_prepare_trampoline(struct bpf_tramp_nodes *tnodes,
				      struct bpf_tramp_node *node,
				      const struct btf_func_model *model,
				      void *stub_func,
				      void **_image, u32 *_image_off,
				      bool allow_alloc, struct bpf_ksym *ksym)
{
	u32 image_off = *_image_off, flags = BPF_TRAMP_F_INDIRECT;
	struct bpf_tramp_image im = {};
	void *image = *_image;
	int size;

	tnodes[BPF_TRAMP_FENTRY].nodes = &node;
	tnodes[BPF_TRAMP_FENTRY].nr_nodes = 1;

	if (model->ret_size > 0)
		flags |= BPF_TRAMP_F_RET_FENTRY_RET;

	size = arch_bpf_trampoline_size(model, flags, tnodes, stub_func);
	if (size <= 0)
		return size ? : -EFAULT;

	/* Allocate image buffer if necessary */
	if (!image || size > PAGE_SIZE - image_off) {
		if (!allow_alloc)
			return -E2BIG;

		image = bpf_struct_ops_image_alloc();
		if (IS_ERR(image))
			return PTR_ERR(image);
		image_off = 0;
	}

	size = arch_prepare_bpf_trampoline(&im, image + image_off,
					   image + image_off + size,
					   model, flags, tnodes, stub_func);
	if (size <= 0) {
		if (image != *_image)
			bpf_struct_ops_image_free(image);
		return size ? : -EFAULT;
	}

	if (ksym) {
		ksym->fp_start = im.ksym.fp_start;
		ksym->fp_end = im.ksym.fp_end;
	}
	*_image = image;
	*_image_off = image_off + size;
	return 0;
}

static void bpf_struct_ops_ksym_init(const char *tname, const char *mname,
				     void *image, unsigned int size,
				     struct bpf_ksym *ksym)
{
	snprintf(ksym->name, KSYM_NAME_LEN, "bpf__%s_%s", tname, mname);
	INIT_LIST_HEAD_RCU(&ksym->lnode);
	bpf_image_ksym_init(image, size, ksym);
}

static void bpf_struct_ops_map_add_ksyms(struct bpf_struct_ops_map *st_map)
{
	u32 i;

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->ksyms[i])
			break;
		bpf_image_ksym_add(st_map->ksyms[i]);
	}
}

static void bpf_struct_ops_map_del_ksyms(struct bpf_struct_ops_map *st_map)
{
	u32 i;

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->ksyms[i])
			break;
		bpf_image_ksym_del(st_map->ksyms[i]);
	}
}

static void bpf_struct_ops_map_free_ksyms(struct bpf_struct_ops_map *st_map)
{
	u32 i;

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->ksyms[i])
			break;
		kfree(st_map->ksyms[i]);
		st_map->ksyms[i] = NULL;
	}
}

static const struct btf_member *find_member(const struct btf *btf,
					    const struct btf_type *t,
					    const char *name)
{
	const struct btf_member *member;
	u32 i;

	if (!*name)
		return NULL;
	for_each_member(i, t, member)
		if (!strcmp(btf_name_by_offset(btf, member->name_off), name))
			return member;
	return NULL;
}

/*
 * 'id' is a local struct, e.g. tcp_congestion_ops or tcp_congestion_ops___v2.
 * Find bpf_struct_ops_tcp_congestion_ops in the BTF of vmlinux or of a module.
 * A module can have it for a struct of vmlinux. The caller does
 * module_put(*mod) and btf_put(*kern_btf).
 */
static const struct bpf_struct_ops_desc *
find_desc_by_local_type(const struct btf *btf, u32 id,
			struct btf **kern_btf, struct module **mod)
{
	const struct btf_type *t = btf_type_by_id(btf, id);
	const struct bpf_struct_ops_desc *st_ops_desc;
	char name[KSYM_NAME_LEN];
	const char *tname;
	s32 value_id;

	if (!t || !__btf_type_is_struct(t))
		return ERR_PTR(-EINVAL);
	tname = btf_name_by_offset(btf, t->name_off);
	if (snprintf(name, sizeof(name), VALUE_PREFIX "%.*s",
		     (int)bpf_core_essential_name_len(tname), tname) >= sizeof(name))
		return ERR_PTR(-EINVAL);
	value_id = bpf_find_btf_id(name, BTF_KIND_STRUCT, kern_btf);
	if (value_id < 0)
		return ERR_PTR(value_id);
	*mod = NULL;
	if (btf_is_module(*kern_btf)) {
		*mod = btf_try_get_module(*kern_btf);
		if (!*mod) {
			btf_put(*kern_btf);
			return ERR_PTR(-EINVAL);
		}
	}
	st_ops_desc = bpf_struct_ops_find_value(*kern_btf, value_id);
	if (!st_ops_desc) {
		module_put(*mod);
		*mod = NULL;
		btf_put(*kern_btf);
		return ERR_PTR(-EOPNOTSUPP);
	}
	return st_ops_desc;
}

/*
 * 'id' is a local struct and 'member_idx' is the index of its member.
 * Replace them, and the BTF, with what the kernel has under the same names.
 */
int bpf_struct_ops_resolve_attach(struct btf **btf, u32 *id, u32 *member_idx)
{
	const struct bpf_struct_ops_desc *st_ops_desc;
	const struct btf_member *member;
	const struct btf_type *t;
	struct btf *kern_btf;
	struct module *mod;
	int err = 0;

	st_ops_desc = find_desc_by_local_type(*btf, *id, &kern_btf, &mod);
	if (IS_ERR(st_ops_desc))
		return PTR_ERR(st_ops_desc);
	t = btf_type_by_id(*btf, *id);
	if (*member_idx >= btf_type_vlen(t)) {
		err = -EINVAL;
		goto out;
	}
	member = btf_type_member(t) + *member_idx;
	member = find_member(kern_btf, st_ops_desc->type,
			     btf_name_by_offset(*btf, member->name_off));
	if (!member) {
		err = -ENOENT;
		goto out;
	}
	*id = st_ops_desc->type_id;
	*member_idx = member - btf_type_member(st_ops_desc->type);
	btf_put(*btf);
	*btf = kern_btf;
out:
	module_put(mod);
	if (err)
		btf_put(kern_btf);
	return err;
}

u32 bpf_struct_ops_map_update_size(const struct bpf_map *map)
{
	const struct bpf_struct_ops_map *st_map = (const struct bpf_struct_ops_map *)map;

	return st_map->local_type ? st_map->local_type->size : map->value_size;
}

static bool btf_member_is_bitfield(const struct btf_type *t,
				   const struct btf_member *member,
				   const struct btf_type *mtype, u32 size)
{
	if (__btf_member_bitfield_size(t, member) ||
	    (__btf_member_bit_offset(t, member) % 8))
		return true;
	if (btf_type_is_int(mtype)) {
		if (btf_int_offset(mtype) ||
		    (btf_int_bits(mtype) % 8) ||
		    btf_int_bits(mtype) / 8 != size)
			return true;
	}
	return false;
}

/*
 * 'data' has the layout of the local struct. Copy every member to the place
 * of the member with the same name in the struct of the kernel.
 */
static void *local_to_kern_value(const struct bpf_struct_ops_map *st_map, const void *data)
{
	const struct btf_type *t = st_map->local_type, *kern_t = st_map->st_ops_desc->type;
	const struct btf *btf = st_map->local_btf, *kern_btf = st_map->btf;
	const struct btf_member *member, *kern_member;
	const struct btf_type *mtype, *kern_mtype;
	struct bpf_struct_ops_value *value;
	u32 i, moff, kern_moff, size, kern_size;
	int err = -EINVAL;

	value = kvzalloc(st_map->map.value_size, GFP_USER);
	if (!value)
		return ERR_PTR(-ENOMEM);

	for_each_member(i, t, member) {
		const void *src;

		mtype = btf_resolve_size(btf, btf_type_by_id(btf, member->type), &size);
		if (IS_ERR(mtype) || btf_member_is_bitfield(t, member, mtype, size))
			goto err;
		moff = __btf_member_bit_offset(t, member) / 8;
		if (moff > t->size || size > t->size - moff)
			goto err;
		src = data + moff;

		kern_member = find_member(kern_btf, kern_t,
					  btf_name_by_offset(btf, member->name_off));
		if (!kern_member) {
			/* This kernel doesn't have the member. That's fine when it's not in use. */
			if (!memchr_inv(src, 0, size))
				continue;
			err = -ENOENT;
			goto err;
		}
		kern_mtype = btf_resolve_size(kern_btf,
					      btf_type_by_id(kern_btf, kern_member->type),
					      &kern_size);
		if (IS_ERR(kern_mtype) ||
		    btf_member_is_bitfield(kern_t, kern_member, kern_mtype, kern_size) ||
		    size != kern_size)
			goto err;
		kern_moff = __btf_member_bit_offset(kern_t, kern_member) / 8;
		if (kern_moff > kern_t->size || kern_size > kern_t->size - kern_moff)
			goto err;
		if (BTF_INFO_KIND(mtype->info) != BTF_INFO_KIND(kern_mtype->info))
			goto err;
		memcpy(value->data + kern_moff, src, size);
	}
	return value;
err:
	kvfree(value);
	return ERR_PTR(err);
}

static long __bpf_struct_ops_map_update_elem(struct bpf_map *map, void *key,
					     void *value, u64 flags)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	const struct bpf_struct_ops_desc *st_ops_desc = st_map->st_ops_desc;
	const struct bpf_struct_ops *st_ops = st_ops_desc->st_ops;
	struct bpf_struct_ops_value *uvalue, *kvalue;
	const struct btf_type *module_type;
	const struct btf_member *member;
	const struct btf_type *t = st_ops_desc->type;
	struct bpf_tramp_nodes *tnodes;
	void *udata, *kdata;
	int prog_fd, err;
	u32 i, trampoline_start, image_off = 0;
	void *cur_image = NULL, *image = NULL;
	struct bpf_link **plink;
	struct bpf_ksym **pksym;
	const char *tname, *mname;

	if (flags)
		return -EINVAL;

	if (*(u32 *)key != 0)
		return -E2BIG;

	err = check_zero_holes(st_map->btf, st_ops_desc->value_type, value);
	if (err)
		return err;

	uvalue = value;
	err = check_zero_holes(st_map->btf, t, uvalue->data);
	if (err)
		return err;

	if (uvalue->common.state || refcount_read(&uvalue->common.refcnt))
		return -EINVAL;

	tnodes = kzalloc_objs(*tnodes, BPF_TRAMP_MAX);
	if (!tnodes)
		return -ENOMEM;

	uvalue = (struct bpf_struct_ops_value *)st_map->uvalue;
	kvalue = (struct bpf_struct_ops_value *)&st_map->kvalue;

	mutex_lock(&st_map->lock);

	if (kvalue->common.state != BPF_STRUCT_OPS_STATE_INIT) {
		err = -EBUSY;
		goto unlock;
	}

	memcpy(uvalue, value, map->value_size);

	udata = &uvalue->data;
	kdata = &kvalue->data;

	plink = st_map->links;
	pksym = st_map->ksyms;
	tname = btf_name_by_offset(st_map->btf, t->name_off);
	module_type = btf_type_by_id(btf_vmlinux, st_ops_ids[IDX_MODULE_ID]);
	for_each_member(i, t, member) {
		const struct btf_type *mtype, *ptype;
		struct bpf_prog *prog;
		struct bpf_tramp_link *link;
		struct bpf_ksym *ksym;
		u32 moff;

		moff = __btf_member_bit_offset(t, member) / 8;
		mname = btf_name_by_offset(st_map->btf, member->name_off);
		ptype = btf_type_resolve_ptr(st_map->btf, member->type, NULL);
		if (ptype == module_type) {
			if (*(void **)(udata + moff))
				goto reset_unlock;
			*(void **)(kdata + moff) = BPF_MODULE_OWNER;
			continue;
		}

		err = st_ops->init_member(t, member, kdata, udata);
		if (err < 0)
			goto reset_unlock;

		/* The ->init_member() has handled this member */
		if (err > 0)
			continue;

		/* If st_ops->init_member does not handle it,
		 * we will only handle func ptrs and zero-ed members
		 * here.  Reject everything else.
		 */

		/* All non func ptr member must be 0 */
		if (!ptype || !btf_type_is_func_proto(ptype)) {
			u32 msize;

			mtype = btf_type_by_id(st_map->btf, member->type);
			mtype = btf_resolve_size(st_map->btf, mtype, &msize);
			if (IS_ERR(mtype)) {
				err = PTR_ERR(mtype);
				goto reset_unlock;
			}

			if (memchr_inv(udata + moff, 0, msize)) {
				err = -EINVAL;
				goto reset_unlock;
			}

			continue;
		}

		prog_fd = (int)(*(unsigned long *)(udata + moff));
		/* Similar check as the attr->attach_prog_fd */
		if (!prog_fd)
			continue;

		prog = bpf_prog_get(prog_fd);
		if (IS_ERR(prog)) {
			err = PTR_ERR(prog);
			goto reset_unlock;
		}

		if (prog->type != BPF_PROG_TYPE_STRUCT_OPS ||
		    prog->aux->attach_btf != st_map->btf ||
		    prog->aux->attach_btf_id != st_ops_desc->type_id ||
		    prog->expected_attach_type != i) {
			bpf_prog_put(prog);
			err = -EINVAL;
			goto reset_unlock;
		}

		link = kzalloc_obj(*link, GFP_USER);
		if (!link) {
			bpf_prog_put(prog);
			err = -ENOMEM;
			goto reset_unlock;
		}
		bpf_tramp_link_init(link, BPF_LINK_TYPE_STRUCT_OPS,
			      &bpf_struct_ops_link_lops, prog, prog->expected_attach_type, 0);

		*plink++ = &link->link;

		/* Poison pointer on error instead of return for backward compatibility */
		if (prog->aux->is_entry)
			entry_assoc(prog->aux->main_prog_aux, &st_map->map);
		else
			bpf_prog_assoc_struct_ops(prog, &st_map->map);

		if (st_ops->direct_call) {
			*(void **)(kdata + moff) = prog->bpf_func;
			*(unsigned long *)(udata + moff) = prog->aux->id;
			continue;
		}

		ksym = kzalloc_obj(*ksym, GFP_USER);
		if (!ksym) {
			err = -ENOMEM;
			goto reset_unlock;
		}
		*pksym++ = ksym;

		trampoline_start = image_off;
		err = bpf_struct_ops_prepare_trampoline(tnodes, &link->node,
						&st_ops->func_models[i],
						*(void **)(st_ops->cfi_stubs + moff),
						&image, &image_off,
						st_map->image_pages_cnt < MAX_TRAMP_IMAGE_PAGES,
						ksym);
		if (err)
			goto reset_unlock;

		if (cur_image != image) {
			st_map->image_pages[st_map->image_pages_cnt++] = image;
			cur_image = image;
			trampoline_start = 0;
		}

		*(void **)(kdata + moff) = image + trampoline_start + cfi_get_offset();

		/* put prog_id to udata */
		*(unsigned long *)(udata + moff) = prog->aux->id;

		/* init ksym for this trampoline */
		bpf_struct_ops_ksym_init(tname, mname,
					 image + trampoline_start,
					 image_off - trampoline_start,
					 ksym);
	}

	if (st_ops->validate) {
		err = st_ops->validate(kdata);
		if (err)
			goto reset_unlock;
	}
	for (i = 0; i < st_map->image_pages_cnt; i++) {
		err = arch_protect_bpf_trampoline(st_map->image_pages[i],
						  PAGE_SIZE);
		if (err)
			goto reset_unlock;
	}

	if (st_map->map.map_flags & BPF_F_LINK) {
		err = 0;
		/* Let bpf_link handle registration & unregistration.
		 *
		 * Pair with smp_load_acquire() during lookup_elem().
		 */
		smp_store_release(&kvalue->common.state, BPF_STRUCT_OPS_STATE_READY);
		goto unlock;
	}

	err = st_ops->reg(kdata, NULL);
	if (likely(!err)) {
		/* This refcnt increment on the map here after
		 * 'st_ops->reg()' is secure since the state of the
		 * map must be set to INIT at this moment, and thus
		 * bpf_struct_ops_map_delete_elem() can't unregister
		 * or transition it to TOBEFREE concurrently.
		 */
		bpf_map_inc(map);
		/* Pair with smp_load_acquire() during lookup_elem().
		 * It ensures the above udata updates (e.g. prog->aux->id)
		 * can be seen once BPF_STRUCT_OPS_STATE_INUSE is set.
		 */
		smp_store_release(&kvalue->common.state, BPF_STRUCT_OPS_STATE_INUSE);
		goto unlock;
	}

	/* Error during st_ops->reg(). Can happen if this struct_ops needs to be
	 * verified as a whole, after all init_member() calls. Can also happen if
	 * there was a race in registering the struct_ops (under the same name) to
	 * a sub-system through different struct_ops's maps.
	 */

reset_unlock:
	bpf_struct_ops_map_free_ksyms(st_map);
	bpf_struct_ops_map_free_image(st_map);
	bpf_struct_ops_map_dissoc_progs(st_map);
	bpf_struct_ops_map_put_progs(st_map);
	memset(uvalue, 0, map->value_size);
	memset(kvalue, 0, map->value_size);
unlock:
	kfree(tnodes);
	mutex_unlock(&st_map->lock);
	if (!err)
		bpf_struct_ops_map_add_ksyms(st_map);
	return err;
}

static long bpf_struct_ops_map_update_elem(struct bpf_map *map, void *key,
					   void *value, u64 flags)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	long err;

	if (!st_map->local_type)
		return __bpf_struct_ops_map_update_elem(map, key, value, flags);

	value = local_to_kern_value(st_map, value);
	if (IS_ERR(value))
		return PTR_ERR(value);
	err = __bpf_struct_ops_map_update_elem(map, key, value, flags);
	kvfree(value);
	return err;
}

static long bpf_struct_ops_map_delete_elem(struct bpf_map *map, void *key)
{
	enum bpf_struct_ops_state prev_state;
	struct bpf_struct_ops_map *st_map;

	st_map = (struct bpf_struct_ops_map *)map;
	if (st_map->map.map_flags & BPF_F_LINK)
		return -EOPNOTSUPP;

	prev_state = cmpxchg(&st_map->kvalue.common.state,
			     BPF_STRUCT_OPS_STATE_INUSE,
			     BPF_STRUCT_OPS_STATE_TOBEFREE);
	switch (prev_state) {
	case BPF_STRUCT_OPS_STATE_INUSE:
		st_map->st_ops_desc->st_ops->unreg(&st_map->kvalue.data, NULL);
		bpf_map_put(map);
		return 0;
	case BPF_STRUCT_OPS_STATE_TOBEFREE:
		return -EINPROGRESS;
	case BPF_STRUCT_OPS_STATE_INIT:
		return -ENOENT;
	default:
		WARN_ON_ONCE(1);
		/* Should never happen.  Treat it as not found. */
		return -ENOENT;
	}
}

static void bpf_struct_ops_map_seq_show_elem(struct bpf_map *map, void *key,
					     struct seq_file *m)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	void *value;
	int err;

	value = kmalloc(map->value_size, GFP_USER | __GFP_NOWARN);
	if (!value)
		return;

	err = bpf_struct_ops_map_sys_lookup_elem(map, key, value);
	if (!err) {
		btf_type_seq_show(st_map->btf,
				  map->btf_vmlinux_value_type_id,
				  value, m);
		seq_putc(m, '\n');
	}

	kfree(value);
}

static void __bpf_struct_ops_map_free(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;

	if (st_map->links)
		bpf_struct_ops_map_put_progs(st_map);
	if (st_map->ksyms)
		bpf_struct_ops_map_free_ksyms(st_map);
	bpf_map_area_free(st_map->links);
	bpf_map_area_free(st_map->ksyms);
	bpf_struct_ops_map_free_image(st_map);
	bpf_map_area_free(st_map->uvalue);
	btf_put(st_map->local_btf);
	bpf_map_area_free(st_map);
}

static void bpf_struct_ops_map_free_pre_rcu(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;

	bpf_struct_ops_map_del_ksyms(st_map);
	bpf_struct_ops_map_dissoc_progs(st_map);
}

static void bpf_struct_ops_map_free(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	struct bpf_struct_ops *st_ops = st_map->st_ops_desc->st_ops;
	bool tasks_rcu = st_ops->free_after_tasks_rcu_gp;

	/* st_ops->owner was acquired during map_alloc to implicitly holds
	 * the btf's refcnt. The acquire was only done when btf_is_module()
	 * st_map->btf cannot be NULL here.
	 */
	if (btf_is_module(st_map->btf))
		module_put(st_map->st_ops_desc->st_ops->owner);

	if (tasks_rcu && IS_ENABLED(CONFIG_TASKS_RCU))
		synchronize_rcu_tasks();

	__bpf_struct_ops_map_free(map);
}

static int bpf_struct_ops_map_alloc_check(union bpf_attr *attr)
{
	if (attr->key_size != sizeof(unsigned int) || attr->max_entries != 1 ||
	    (attr->map_flags & ~(BPF_F_LINK | BPF_F_VTYPE_BTF_OBJ_FD)) ||
	    (!attr->btf_vmlinux_value_type_id && !attr->btf_value_type_id))
		return -EINVAL;
	return 0;
}

/*
 * btf_value_type_id and value_size are of a local struct. Replace them with
 * btf_vmlinux_value_type_id and value_size of the struct_ops with the same name,
 * so that everything but map_update_elem() sees a regular struct_ops map.
 * Return the local BTF. A module that has the struct_ops is pinned.
 */
static struct btf *local_to_kern_attr(union bpf_attr *attr, const struct btf_type **local_type,
				      struct btf **kern_btf, struct module **mod)
{
	const struct bpf_struct_ops_desc *st_ops_desc;
	struct btf *btf;

	if (attr->btf_key_type_id || (attr->map_flags & BPF_F_VTYPE_BTF_OBJ_FD))
		return ERR_PTR(-EINVAL);
	btf = btf_get_by_fd(attr->btf_fd);
	if (IS_ERR(btf))
		return btf;
	if (btf_is_kernel(btf)) {
		btf_put(btf);
		return ERR_PTR(-EACCES);
	}
	st_ops_desc = find_desc_by_local_type(btf, attr->btf_value_type_id, kern_btf, mod);
	if (IS_ERR(st_ops_desc)) {
		btf_put(btf);
		return ERR_CAST(st_ops_desc);
	}
	*local_type = btf_type_by_id(btf, attr->btf_value_type_id);
	if (attr->value_size != (*local_type)->size) {
		module_put(*mod);
		*mod = NULL;
		btf_put(*kern_btf);
		btf_put(btf);
		return ERR_PTR(-EINVAL);
	}
	attr->btf_value_type_id = 0;
	attr->btf_vmlinux_value_type_id = st_ops_desc->value_id;
	attr->value_size = st_ops_desc->value_type->size;
	/* The module holds its BTF. The BTF of vmlinux doesn't go away. */
	btf_put(*kern_btf);
	return btf;
}

static u32 count_func_ptrs(const struct btf *btf, const struct btf_type *t)
{
	int i;
	u32 count;
	const struct btf_member *member;

	count = 0;
	for_each_member(i, t, member)
		if (btf_type_resolve_func_ptr(btf, member->type, NULL))
			count++;
	return count;
}

static struct bpf_map *bpf_struct_ops_map_alloc(union bpf_attr *attr)
{
	const struct bpf_struct_ops_desc *st_ops_desc;
	size_t st_map_size;
	struct bpf_struct_ops_map *st_map;
	const struct btf_type *t, *vt, *local_type = NULL;
	struct btf *btf, *local_btf = NULL;
	struct module *mod = NULL;
	struct bpf_map *map;
	int ret;

	if (attr->btf_value_type_id) {
		local_btf = local_to_kern_attr(attr, &local_type, &btf, &mod);
		if (IS_ERR(local_btf))
			return ERR_CAST(local_btf);
	} else if (attr->map_flags & BPF_F_VTYPE_BTF_OBJ_FD) {
		/* The map holds btf for its whole life time. */
		btf = btf_get_by_fd(attr->value_type_btf_obj_fd);
		if (IS_ERR(btf))
			return ERR_CAST(btf);
		if (!btf_is_module(btf)) {
			btf_put(btf);
			return ERR_PTR(-EINVAL);
		}

		mod = btf_try_get_module(btf);
		/* mod holds a refcnt to btf. We don't need an extra refcnt
		 * here.
		 */
		btf_put(btf);
		if (!mod)
			return ERR_PTR(-EINVAL);
	} else {
		btf = bpf_get_btf_vmlinux();
		if (IS_ERR(btf))
			return ERR_CAST(btf);
		if (!btf)
			return ERR_PTR(-ENOTSUPP);
	}

	st_ops_desc = bpf_struct_ops_find_value(btf, attr->btf_vmlinux_value_type_id);
	if (!st_ops_desc) {
		ret = -ENOTSUPP;
		goto errout;
	}

	if (st_ops_desc->st_ops->cgroup_atype && !(attr->map_flags & BPF_F_LINK)) {
		ret = -EOPNOTSUPP;
		goto errout;
	}

	vt = st_ops_desc->value_type;
	if (attr->value_size != vt->size) {
		ret = -EINVAL;
		goto errout;
	}

	t = st_ops_desc->type;

	st_map_size = sizeof(*st_map) +
		/* kvalue stores the
		 * struct bpf_struct_ops_tcp_congestions_ops
		 */
		(vt->size - sizeof(struct bpf_struct_ops_value));

	st_map = bpf_map_area_alloc(st_map_size, NUMA_NO_NODE);
	if (!st_map) {
		ret = -ENOMEM;
		goto errout;
	}

	st_map->st_ops_desc = st_ops_desc;
	map = &st_map->map;

	st_map->uvalue = bpf_map_area_alloc(vt->size, NUMA_NO_NODE);
	st_map->funcs_cnt = count_func_ptrs(btf, t);
	st_map->links =
		bpf_map_area_alloc(st_map->funcs_cnt * sizeof(struct bpf_link *),
				   NUMA_NO_NODE);

	st_map->ksyms =
		bpf_map_area_alloc(st_map->funcs_cnt * sizeof(struct bpf_ksym *),
				   NUMA_NO_NODE);
	if (!st_map->uvalue || !st_map->links || !st_map->ksyms) {
		ret = -ENOMEM;
		goto errout_free;
	}
	st_map->btf = btf;
	st_map->local_btf = local_btf;
	st_map->local_type = local_type;

	mutex_init(&st_map->lock);
	bpf_map_init_from_attr(map, attr);
	/*
	 * A prog dissociated in map_free_pre_rcu() may still run the struct_ops
	 * from a bpf_wq callback or a sleepable prog, under RCU tasks trace.
	 */
	map->free_after_mult_rcu_gp = true;

	return map;

errout_free:
	__bpf_struct_ops_map_free(map);
errout:
	module_put(mod);
	btf_put(local_btf);

	return ERR_PTR(ret);
}

static u64 bpf_struct_ops_map_mem_usage(const struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;
	const struct bpf_struct_ops_desc *st_ops_desc = st_map->st_ops_desc;
	const struct btf_type *vt = st_ops_desc->value_type;
	u64 usage;

	usage = sizeof(*st_map) +
			vt->size - sizeof(struct bpf_struct_ops_value);
	usage += vt->size;
	usage += st_map->funcs_cnt * sizeof(struct bpf_link *);
	usage += st_map->funcs_cnt * sizeof(struct bpf_ksym *);
	usage += PAGE_SIZE;
	return usage;
}

BTF_ID_LIST_SINGLE(bpf_struct_ops_map_btf_ids, struct, bpf_struct_ops_map)
const struct bpf_map_ops bpf_struct_ops_map_ops = {
	.map_alloc_check = bpf_struct_ops_map_alloc_check,
	.map_alloc = bpf_struct_ops_map_alloc,
	.map_free = bpf_struct_ops_map_free,
	.map_free_pre_rcu = bpf_struct_ops_map_free_pre_rcu,
	.map_get_next_key = bpf_struct_ops_map_get_next_key,
	.map_lookup_elem = bpf_struct_ops_map_lookup_elem,
	.map_delete_elem = bpf_struct_ops_map_delete_elem,
	.map_update_elem = bpf_struct_ops_map_update_elem,
	.map_seq_show_elem = bpf_struct_ops_map_seq_show_elem,
	.map_mem_usage = bpf_struct_ops_map_mem_usage,
	.map_btf_id = &bpf_struct_ops_map_btf_ids[0],
};

/* "const void *" because some subsystem is
 * passing a const (e.g. const struct tcp_congestion_ops *)
 */
bool bpf_struct_ops_get(const void *kdata)
{
	struct bpf_struct_ops_value *kvalue;
	struct bpf_struct_ops_map *st_map;
	struct bpf_map *map;

	kvalue = container_of(kdata, struct bpf_struct_ops_value, data);
	st_map = container_of(kvalue, struct bpf_struct_ops_map, kvalue);

	map = __bpf_map_inc_not_zero(&st_map->map, false);
	return !IS_ERR(map);
}
EXPORT_SYMBOL_GPL(bpf_struct_ops_get);

void bpf_struct_ops_put(const void *kdata)
{
	struct bpf_struct_ops_value *kvalue;
	struct bpf_struct_ops_map *st_map;

	kvalue = container_of(kdata, struct bpf_struct_ops_value, data);
	st_map = container_of(kvalue, struct bpf_struct_ops_map, kvalue);

	bpf_map_put(&st_map->map);
}
EXPORT_SYMBOL_GPL(bpf_struct_ops_put);

u32 bpf_struct_ops_id(const void *kdata)
{
	struct bpf_struct_ops_value *kvalue;
	struct bpf_struct_ops_map *st_map;

	kvalue = container_of(kdata, struct bpf_struct_ops_value, data);
	st_map = container_of(kvalue, struct bpf_struct_ops_map, kvalue);

	return st_map->map.id;
}
EXPORT_SYMBOL_GPL(bpf_struct_ops_id);

/**
 * bpf_struct_ops_for_each_prog - Invoke @cb for each member prog
 * @kdata: kernel-side struct_ops vmtable (the @kdata arg to ->reg/->update/->unreg)
 * @cb: callback invoked once per member prog; non-zero return stops iteration
 * @data: opaque argument passed to @cb
 *
 * Walks the struct_ops member progs registered on the map containing @kdata.
 * Intended for use from struct_ops ->reg() callbacks (and similar) that need to
 * inspect the loaded BPF programs (for example to discover maps they reference
 * via @prog->aux->used_maps).
 *
 * Return 0 if iteration completed, otherwise the first non-zero @cb return.
 */
int bpf_struct_ops_for_each_prog(const void *kdata,
				 int (*cb)(struct bpf_prog *prog, void *data),
				 void *data)
{
	struct bpf_struct_ops_value *kvalue;
	struct bpf_struct_ops_map *st_map;
	u32 i;
	int ret;

	kvalue = container_of(kdata, struct bpf_struct_ops_value, data);
	st_map = container_of(kvalue, struct bpf_struct_ops_map, kvalue);

	for (i = 0; i < st_map->funcs_cnt; i++) {
		if (!st_map->links[i])
			continue;
		ret = cb(st_map->links[i]->prog, data);
		if (ret)
			return ret;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(bpf_struct_ops_for_each_prog);

void *bpf_struct_ops_map_kdata(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map;

	st_map = container_of(map, struct bpf_struct_ops_map, map);
	return st_map->kvalue.data;
}

int bpf_struct_ops_map_cgroup_atype(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map;

	st_map = container_of(map, struct bpf_struct_ops_map, map);
	return st_map->st_ops_desc->st_ops->cgroup_atype;
}

void *bpf_struct_ops_map_cfi_stubs(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map;

	st_map = container_of(map, struct bpf_struct_ops_map, map);
	return st_map->st_ops_desc->st_ops->cfi_stubs;
}

bool bpf_struct_ops_valid_to_reg(struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;

	return map->map_type == BPF_MAP_TYPE_STRUCT_OPS &&
		map->map_flags & BPF_F_LINK &&
		/* Pair with smp_store_release() during map_update */
		smp_load_acquire(&st_map->kvalue.common.state) == BPF_STRUCT_OPS_STATE_READY;
}

static void bpf_struct_ops_map_link_dealloc(struct bpf_link *link)
{
	struct bpf_struct_ops_link *st_link;
	struct bpf_struct_ops_map *st_map;

	st_link = container_of(link, struct bpf_struct_ops_link, link);
	st_map = (struct bpf_struct_ops_map *)st_link->map;
	if (st_map) {
		st_map->st_ops_desc->st_ops->unreg(&st_map->kvalue.data, link);
		bpf_map_put(&st_map->map);
	}
	kfree(st_link);
}

static void bpf_struct_ops_map_link_show_fdinfo(const struct bpf_link *link,
					    struct seq_file *seq)
{
	struct bpf_struct_ops_link *st_link;
	struct bpf_map *map;

	st_link = container_of(link, struct bpf_struct_ops_link, link);
	mutex_lock(&update_mutex);
	map = st_link->map;
	if (map)
		seq_printf(seq, "map_id:\t%d\n", map->id);
	mutex_unlock(&update_mutex);
}

static int bpf_struct_ops_map_link_fill_link_info(const struct bpf_link *link,
					       struct bpf_link_info *info)
{
	struct bpf_struct_ops_link *st_link;
	struct bpf_map *map;

	st_link = container_of(link, struct bpf_struct_ops_link, link);
	mutex_lock(&update_mutex);
	map = st_link->map;
	if (map)
		info->struct_ops.map_id = map->id;
	mutex_unlock(&update_mutex);
	return 0;
}

int bpf_struct_ops_link_update_check(struct bpf_map *new_map,
				     struct bpf_map *old_map,
				     struct bpf_map *expected_old_map)
{
	struct bpf_struct_ops_map *st_map, *old_st_map;

	if (!old_map)
		return -ENOLINK;
	if (expected_old_map && old_map != expected_old_map)
		return -EPERM;

	st_map = container_of(new_map, struct bpf_struct_ops_map, map);
	old_st_map = container_of(old_map, struct bpf_struct_ops_map, map);
	/* The new and old struct_ops must be the same type. */
	if (st_map->st_ops_desc != old_st_map->st_ops_desc)
		return -EINVAL;

	return 0;
}

static int bpf_struct_ops_map_link_update(struct bpf_link *link, struct bpf_map *new_map,
					  struct bpf_map *expected_old_map)
{
	struct bpf_struct_ops_map *st_map, *old_st_map;
	struct bpf_map *old_map;
	struct bpf_struct_ops_link *st_link;
	int err;

	st_link = container_of(link, struct bpf_struct_ops_link, link);
	st_map = container_of(new_map, struct bpf_struct_ops_map, map);

	if (!bpf_struct_ops_valid_to_reg(new_map))
		return -EINVAL;

	if (!st_map->st_ops_desc->st_ops->update)
		return -EOPNOTSUPP;

	mutex_lock(&update_mutex);
	old_map = st_link->map;
	err = bpf_struct_ops_link_update_check(new_map, old_map, expected_old_map);
	if (err)
		goto err_out;

	old_st_map = container_of(old_map, struct bpf_struct_ops_map, map);

	err = st_map->st_ops_desc->st_ops->update(st_map->kvalue.data, old_st_map->kvalue.data, link);
	if (err)
		goto err_out;

	bpf_map_inc(new_map);
	WRITE_ONCE(st_link->map, new_map);
	bpf_map_put(old_map);

err_out:
	mutex_unlock(&update_mutex);

	return err;
}

static int bpf_struct_ops_map_link_detach(struct bpf_link *link)
{
	struct bpf_struct_ops_link *st_link = container_of(link, struct bpf_struct_ops_link, link);
	struct bpf_struct_ops_map *st_map;
	struct bpf_map *map;

	mutex_lock(&update_mutex);

	map = st_link->map;
	if (!map) {
		mutex_unlock(&update_mutex);
		return 0;
	}
	st_map = container_of(map, struct bpf_struct_ops_map, map);

	st_map->st_ops_desc->st_ops->unreg(&st_map->kvalue.data, link);

	WRITE_ONCE(st_link->map, NULL);
	/* Pair with bpf_map_get() in bpf_struct_ops_link_create() or
	 * bpf_map_inc() in bpf_struct_ops_map_link_update().
	 */
	bpf_map_put(&st_map->map);

	mutex_unlock(&update_mutex);

	wake_up_interruptible_poll(&st_link->wait_hup, EPOLLHUP);

	return 0;
}

static __poll_t bpf_struct_ops_map_link_poll(struct file *file,
					     struct poll_table_struct *pts)
{
	struct bpf_struct_ops_link *st_link = file->private_data;

	poll_wait(file, &st_link->wait_hup, pts);

	return READ_ONCE(st_link->map) ? 0 : EPOLLHUP;
}

static const struct bpf_link_ops bpf_struct_ops_map_lops = {
	.dealloc = bpf_struct_ops_map_link_dealloc,
	.detach = bpf_struct_ops_map_link_detach,
	.show_fdinfo = bpf_struct_ops_map_link_show_fdinfo,
	.fill_link_info = bpf_struct_ops_map_link_fill_link_info,
	.update_map = bpf_struct_ops_map_link_update,
	.poll = bpf_struct_ops_map_link_poll,
};

int bpf_struct_ops_link_create(union bpf_attr *attr)
{
	struct bpf_struct_ops_link *link = NULL;
	struct bpf_link_primer link_primer;
	struct bpf_struct_ops_map *st_map;
	struct bpf_map *map;
	int cgroup_atype;
	int err;

	map = bpf_map_get(attr->link_create.map_fd);
	if (IS_ERR(map))
		return PTR_ERR(map);

	st_map = (struct bpf_struct_ops_map *)map;

	if (!bpf_struct_ops_valid_to_reg(map)) {
		err = -EINVAL;
		goto err_out;
	}

	cgroup_atype = st_map->st_ops_desc->st_ops->cgroup_atype;
	if (cgroup_atype) {
		err = cgroup_bpf_struct_ops_attach(map, attr);
		bpf_map_put(map);
		return err;
	}

	if (memchr_inv(&attr->link_create.cgroup, 0, sizeof(attr->link_create.cgroup)) ||
	    attr->link_create.target_fd) {
		err = -EINVAL;
		goto err_out;
	}

	link = kzalloc_obj(*link, GFP_USER);
	if (!link) {
		err = -ENOMEM;
		goto err_out;
	}
	bpf_link_init(&link->link, BPF_LINK_TYPE_STRUCT_OPS, &bpf_struct_ops_map_lops, NULL,
		      attr->link_create.attach_type);

	err = bpf_link_prime(&link->link, &link_primer);
	if (err)
		goto err_out;

	init_waitqueue_head(&link->wait_hup);

	/* Hold the update_mutex such that the subsystem cannot
	 * do link->ops->detach() before the link is fully initialized.
	 */
	mutex_lock(&update_mutex);
	err = st_map->st_ops_desc->st_ops->reg(st_map->kvalue.data, &link->link);
	if (err) {
		mutex_unlock(&update_mutex);
		bpf_link_cleanup(&link_primer);
		link = NULL;
		goto err_out;
	}
	link->map = map;
	mutex_unlock(&update_mutex);

	return bpf_link_settle(&link_primer);

err_out:
	bpf_map_put(map);
	kfree(link);
	return err;
}

int bpf_prog_assoc_struct_ops(struct bpf_prog *prog, struct bpf_map *map)
{
	struct bpf_prog_aux *aux = prog->aux->main_prog_aux;
	struct bpf_map *st_ops_assoc;

	guard(spinlock_irqsave)(&aux->st_ops_assoc_lock);

	st_ops_assoc = rcu_dereference_protected(aux->st_ops_assoc,
						 lockdep_is_held(&aux->st_ops_assoc_lock));
	if (st_ops_assoc && st_ops_assoc == map)
		return 0;

	if (st_ops_assoc) {
		if (prog->type != BPF_PROG_TYPE_STRUCT_OPS)
			return -EBUSY;

		rcu_assign_pointer(aux->st_ops_assoc, BPF_PTR_POISON);
	} else {
		/*
		 * struct_ops map does not track associated non-struct_ops programs.
		 * Bump the refcount to make sure st_ops_assoc is always valid.
		 */
		if (prog->type != BPF_PROG_TYPE_STRUCT_OPS)
			bpf_map_inc(map);

		rcu_assign_pointer(aux->st_ops_assoc, map);
	}

	return 0;
}

void bpf_prog_disassoc_struct_ops(struct bpf_prog *prog)
{
	struct bpf_prog_aux *aux = prog->aux;
	struct bpf_map *st_ops_assoc;

	scoped_guard(spinlock_irqsave, &aux->st_ops_assoc_lock) {
		st_ops_assoc = rcu_dereference_protected(aux->st_ops_assoc,
							 lockdep_is_held(&aux->st_ops_assoc_lock));
		if (!st_ops_assoc || st_ops_assoc == BPF_PTR_POISON)
			return;

		RCU_INIT_POINTER(aux->st_ops_assoc, NULL);
	}

	if (prog->type != BPF_PROG_TYPE_STRUCT_OPS)
		bpf_map_put(st_ops_assoc);
}

/*
 * Get a reference to the struct_ops struct (i.e., kdata) associated with a
 * program. Should only be called in BPF program context (e.g., in a kfunc).
 *
 * If the returned pointer is not NULL, it must points to a valid @st_ops.
 * The struct_ops map is not guaranteed to be initialized nor attached.
 * Kernel struct_ops implementers are responsible for tracking and checking
 * the state of the struct_ops if the use case requires an initialized or
 * attached struct_ops.
 */
void *bpf_prog_get_assoc_struct_ops(const struct bpf_prog_aux *aux,
				    const struct bpf_struct_ops *st_ops)
{
	struct bpf_struct_ops_map *st_map;
	struct bpf_map *st_ops_assoc;

	/* ->recursion_detected() gets the entry */
	aux = aux->main_prog_aux;
	st_ops_assoc = rcu_dereference_check(aux->st_ops_assoc, bpf_rcu_lock_held());
	if (!st_ops_assoc || st_ops_assoc == BPF_PTR_POISON)
		return NULL;

	st_map = (struct bpf_struct_ops_map *)st_ops_assoc;
	if (st_map->st_ops_desc->st_ops != st_ops)
		return NULL;

	return &st_map->kvalue.data;
}
EXPORT_SYMBOL_GPL(bpf_prog_get_assoc_struct_ops);

void bpf_map_struct_ops_info_fill(struct bpf_map_info *info, struct bpf_map *map)
{
	struct bpf_struct_ops_map *st_map = (struct bpf_struct_ops_map *)map;

	info->btf_vmlinux_id = btf_obj_id(st_map->btf);
}
