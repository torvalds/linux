// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tag the functions which fmod_ret programs can attach to, because they return
 * errors: "bpf_fmodret_retval:-22,-12". fmodret_scan.c finds the errors in the
 * machine code. This file decides which functions it looks at, and which of the
 * errors count.
 *
 * A program skips the function. That is not a failure of the function if it
 * works on an object of its caller before it returns the error: it unlocks,
 * frees or initializes it. Such an error does not count, see set_protos().
 * Nor does one which is unsafe to inject at a call site, see fmodret_calls.c.
 *
 * A function which no program can attach to gets no tag: ftrace has to find a nop
 * at its entry, see scan_func(), and a BPF trampoline has to take its parameters.
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <bpf/btf.h>

#include "fmodret.h"
#include "fmodret_scan.h"
#include "image.h"
#include "text_insn.h"

#define TAG	"bpf_fmodret_retval:"
/* More than any arch has argument registers */
#define MAX_PARAMS	16

/* Return the size of the integer or of the pointer which FUNC returns, or 0 */
static __u32 return_size(const struct btf *btf, const struct btf_type *func)
{
	const struct btf_type *t = btf__type_by_id(btf, func->type);
	int ret = t->type ? btf__resolve_type(btf, t->type) : -1;

	if (ret < 0)
		return 0;
	t = btf__type_by_id(btf, ret);
	if (btf_is_ptr(t))
		return 8;
	return btf_is_int(t) || btf_is_any_enum(t) ? t->size : 0;
}

/* An errno comes in an ssize_t. A size_t has a size, or a code of its own as in zstd */
static bool returns_size_t(const struct btf *btf, const struct btf_type *func)
{
	const struct btf_type *t = btf__type_by_id(btf, btf__type_by_id(btf, func->type)->type);

	return !strcmp(btf__name_by_offset(btf, t->name_off), "size_t");
}

/* As btf_distill_func_proto(): at most 12 parameters of at most 16 bytes, and no "..." */
static bool fits_trampoline(const struct btf *btf, const struct btf_type *func)
{
	const struct btf_type *t = btf__type_by_id(btf, func->type);
	unsigned int i;

	for (i = 0; i < btf_vlen(t); i++) {
		__u32 type = btf_params(t)[i].type;

		if (!type || btf__resolve_size(btf, type) > 16)
			return false;
	}
	return btf_vlen(t) <= 12;
}

static bool is_bpf_type(const struct btf *btf, __u32 type)
{
	while (type) {
		const struct btf_type *t = btf__type_by_id(btf, type);
		const char *name = btf__name_by_offset(btf, t->name_off);

		if (!strncmp(name, "bpf_", 4) || !strcmp(name, "btf") || !strncmp(name, "btf_", 4))
			return true;
		if (btf_is_array(t))
			type = btf_array(t)->type;
		else if (btf_is_ptr(t) || btf_is_mod(t) || btf_is_typedef(t))
			type = t->type;
		else
			return false;
	}
	return false;
}

static bool has_bpf_types(const struct btf *btf, const struct btf_type *func)
{
	const struct btf_type *proto = btf__type_by_id(btf, func->type);
	unsigned int i;

	if (is_bpf_type(btf, proto->type))
		return true;
	for (i = 0; i < btf_vlen(proto); i++)
		if (is_bpf_type(btf, btf_params(proto)[i].type))
			return true;
	return false;
}

/*
 * seq_file calls ->stop() after ->start() failed. Its ->start() and ->next() take
 * a seq_file and return void *. A skip of ->start() leaves ->stop() to unlock
 * what was not locked.
 */
static bool is_seq_op(const struct btf *btf, const struct btf_type *func)
{
	const struct btf_type *proto = btf__type_by_id(btf, func->type);
	const struct btf_type *t = btf__type_by_id(btf, proto->type);
	unsigned int i;

	if (!btf_is_ptr(t) || t->type)
		return false;
	for (i = 0; i < btf_vlen(proto); i++) {
		t = btf__type_by_id(btf, btf_params(proto)[i].type);
		if (!btf_is_ptr(t))
			continue;
		t = btf__type_by_id(btf, t->type);
		if (btf_is_struct(t) && !strcmp(btf__name_by_offset(btf, t->name_off), "seq_file"))
			return true;
	}
	return false;
}

static bool excluded_by_name(const char *name)
{
	static const char *const names[] = {
		"copy_from_kernel_nofault",
		"copy_to_kernel_nofault",
		"aarch64_insn_read",
		"aarch64_insn_write",
		"aarch64_insn_patch_text_nosync",
		"tracepoint_probe_unregister",
		/* The error is right, but a skip breaks the caller */
		"vfs_mkdir",
		"lock_two_directories",
		"btrfs_lookup_csum",
		"ipc_obtain_object_idr",
		"idle_thread_get",
		"pidfd_pid",
		"ksm_get_folio",
		"__d_obtain_alias",
	};
	unsigned int i;

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (!strcmp(name, names[i]))
			return true;
	return false;
}

/* bpf_*() and __bpf_*() */
static bool excluded_by_prefix(const char *name, bool vmlinux)
{
	return vmlinux && !strncmp(name + strspn(name, "_"), "bpf_", 4);
}

/* Find kfuncs and helpers */
static bool *find_bpf_funcs(const struct btf *btf)
{
	const struct btf *base = btf__base_btf(btf);
	__u32 id, nr_types = btf__type_cnt(btf);
	bool *funcs = calloc(nr_types, sizeof(*funcs));

	for (id = base ? btf__type_cnt(base) : 1; funcs && id < nr_types; id++) {
		const struct btf_type *t = btf__type_by_id(btf, id);
		const char *name = btf__name_by_offset(btf, t->name_off);

		if (btf_is_decl_tag(t) && !strcmp(name, "bpf_kfunc"))
			funcs[t->type] = true;
		if (btf_is_typedef(t) && !strncmp(name, "btf_", 4) && strncmp(name, "btf_trace_", 10)) {
			int func = btf__find_by_name_kind(btf, name + 4, BTF_KIND_FUNC);

			if (func > 0)
				funcs[func] = true;
		}
	}
	return funcs;
}

/*
 * The codes of include/linux/errno.h, 512 and up, never reach user space. They,
 * -EAGAIN, -EMSGSIZE and -EINPROGRESS tell the caller to retry, to go on or to
 * wait, not that the function failed. -EINTR and -EEXIST tell it that there is a
 * signal, or an object. Their numbers are those of the kernel, in
 * asm-generic/errno.h. The errno.h of the build host can have other numbers.
 *
 * ASYNC: the function may return -EINPROGRESS too. Then its -EBUSY is no failure
 * either. In the crypto API it says that the request is queued on the backlog:
 * crypto_wait_req() waits after both. scan_func() may leave out an -EINPROGRESS
 * which the function returns, so any one which it loads counts.
 */
static bool means_failure(int error, bool async)
{
	if (async && error == -16)
		return false;
	return error > -512 && error != -11 && error != -90 && error != -115 &&
	       error != -4 && error != -17;
}

static int cmp_error(const void *va, const void *vb)
{
	return *(const int *)va - *(const int *)vb;
}

/*
 * Write the tag for a function which returns SIZE bytes, and in them one of the
 * NR VALUES of the return value register. For ASYNC see means_failure(). In 8
 * bytes an error is sign extended, as in ERR_PTR(). NULL is 0: no program can
 * return it instead of the function.
 * Return false if there is nothing to tag.
 *
 * The machine code cannot tell the -EPERM of a permission check from the -1 of a
 * comparator or of "no such index": a function whose only error is -1 has none.
 */
static bool format_tag(char *tag, const int64_t *values, size_t nr, __u32 size, bool async)
{
	size_t i, n = 0;
	int errors[nr];

	for (i = 0; i < nr; i++) {
		int error = values[i];

		if ((size == 4 || values[i] == error) && means_failure(error, async))
			errors[n++] = error;
	}
	qsort(errors, n, sizeof(*errors), cmp_error);
	tag += sprintf(tag, TAG);
	for (i = 0; i < n; i++)
		if (!i || errors[i] != errors[i - 1])
			tag += sprintf(tag, "%s%d", i ? "," : "", errors[i]);
	return n && errors[0] < -1;
}

/* As btf_func_arg_align(): is TYPE, or a member of it, an integer of 16 bytes? */
static bool is_align16(const struct btf *btf, __u32 type)
{
	const struct btf_type *t = btf__type_by_id(btf, btf__resolve_type(btf, type));
	unsigned int i;

	for (i = 0; btf_is_composite(t) && i < btf_vlen(t); i++)
		if (is_align16(btf, btf_members(t)[i].type))
			return true;
	return btf_is_array(t) ? is_align16(btf, btf_array(t)->type) :
				 btf_is_int(t) && t->size > 8;
}

/*
 * Count registers like bpf_jit_place_args(): a parameter of up to 16 bytes takes
 * one or two of the argument registers, or the stack if they are not left. Set
 * REGS[N] to the first register of parameter N of PROTO, as scan_set_proto() takes
 * it, or to 0. Return for how many parameters that is known: what a bigger one
 * takes depends on the arch, and x86-64 has a struct with an unaligned member on
 * the stack. Nothing is known if the return value is bigger.
 */
static unsigned int place_params(const struct btf *btf, const struct btf_type *proto,
				 const struct text_arch *arch, unsigned int *regs)
{
	unsigned int i, reg = 0;

	if (proto->type && btf__resolve_size(btf, proto->type) > 16)
		return 0;
	for (i = 0; i < btf_vlen(proto) && i < MAX_PARAMS; i++) {
		__u32 type = btf_params(proto)[i].type;
		__s64 size = btf__resolve_size(btf, type);
		unsigned int nr = (size + 7) / 8;

		/* btf__align_of() is 1 for a packed struct */
		if (size <= 0 || size > 16 || (size > 1 && btf__align_of(btf, type) == 1))
			break;
		if (arch->even_reg_align && is_align16(btf, type))
			reg += reg & 1;
		regs[i] = 0;
		if (reg + nr <= arch->nr_args) {
			regs[i] = 1U << reg;
			reg += nr;
		} else if (!arch->backfill_after_stack) {
			reg = arch->nr_args;
		}
	}
	return i;
}

/*
 * Tell SCAN what BTF says about the functions of IMG. A function which returns
 * nothing cannot fail: what it does to an object is done when its caller returns
 * an error. Unlock, put, free and init functions are of this kind. A function
 * which returns a value may have failed, and that may be the reason for the error.
 */
static void set_protos(struct scan *scan, const struct image *img, const struct btf *btf)
{
	__u32 id, nr_types = btf__type_cnt(btf);

	for (id = 1; id < nr_types; id++) {
		const struct btf_type *t = btf__type_by_id(btf, id);
		const struct image_func *func = NULL;
		unsigned int pointers = 0, regs[MAX_PARAMS], nr, i;

		if (btf_is_func(t))
			func = image_func(img, btf__name_by_offset(btf, t->name_off));
		if (!func)
			continue;
		t = btf__type_by_id(btf, t->type);
		nr = place_params(btf, t, scan->flow.arch, regs);
		for (i = 0; i < nr; i++) {
			int type = btf__resolve_type(btf, btf_params(t)[i].type);

			if (type > 0 && btf_is_ptr(btf__type_by_id(btf, type)))
				pointers |= regs[i];
		}
		scan_set_proto(scan, func, pointers, t);
	}
}

/*
 * Mark the functions of IMG which are in PATH, the output of nm. The line of a
 * symbol is "<address> <type> <name>". The other lines have fewer words.
 */
static bool *read_denied(const struct image *img, const char *path)
{
	bool *denied = calloc(img->nr_funcs, sizeof(*denied));
	FILE *f = fopen(path, "r");
	char line[1024], name[1024];

	if (!denied || !f) {
		fprintf(stderr, "FAILED: --fmodret_deny: cannot read %s\n", path);
		free(denied);
		denied = NULL;
	}
	while (denied && fgets(line, sizeof(line), f)) {
		const struct image_func *func = NULL;

		if (sscanf(line, "%*s %*s %1023s", name) == 1)
			func = image_func(img, name);
		if (func)
			denied[func - img->funcs] = true;
	}
	if (denied && !feof(f)) {
		fprintf(stderr, "FAILED: --fmodret_deny: cannot read %s\n", path);
		free(denied);
		denied = NULL;
	}
	if (f)
		fclose(f);
	return denied;
}

int fmodret_tag(Elf *elf, struct btf *btf, const char *deny_path, int verbose)
{
	size_t nr_funcs = 0, nr_scanned = 0, nr_undecodable = 0, nr_tags = 0;
	const struct btf *base = btf__base_btf(btf);
	__u32 id, nr_types = btf__type_cnt(btf);
	struct scan *scan = NULL;
	bool *bpf_funcs = NULL, *denied = NULL;
	struct image img;
	char counts[200];
	int err;

	err = image_open(&img, elf);
	if (err)
		goto out;
	err = -EINVAL;
	scan = scan_open(&img, btf);
	if (!scan)
		goto out;
	set_protos(scan, &img, btf);
	err = scan_run(scan);
	if (err) {
		fprintf(stderr, "FAILED: --fmodret_scan: %s\n", strerror(-err));
		goto out;
	}
	prune_errnos(scan, verbose > 1);
	err = -ENOMEM;
	bpf_funcs = find_bpf_funcs(btf);
	if (!bpf_funcs)
		goto out;
	if (deny_path) {
		denied = read_denied(&img, deny_path);
		if (!denied)
			goto out;
	}

	for (id = base ? btf__type_cnt(base) : 1, err = 0; id < nr_types && err >= 0; id++) {
		const struct btf_type *t = btf__type_by_id(btf, id);
		const struct image_func *func;
		const int64_t *values;
		bool async;
		const char *name;
		__u32 size;

		if (!btf_is_func(t))
			continue;
		nr_funcs++;
		size = return_size(btf, t);
		if ((size != 4 && size != 8) || !fits_trampoline(btf, t))
			continue;
		/* Skip functions which take or return BPF objects */
		if (has_bpf_types(btf, t))
			continue;
		if (is_seq_op(btf, t) || returns_size_t(btf, t))
			continue;
		/* Skip kfuncs and helpers which escaped the previous check */
		if (bpf_funcs[id])
			continue;
		/* Init code is gone before a program can attach */
		name = btf__name_by_offset(btf, t->name_off);
		func = image_func(&img, name);
		if (!func || !strcmp(func->section, ".init.text"))
			continue;
		if (excluded_by_name(name))
			continue;
		if (excluded_by_prefix(name, !base))
			continue;
		/* Skip the code of kernel/bpf and of the JIT */
		if (denied && denied[func - img.funcs])
			continue;
		nr_scanned++;
		err = scan_func(scan, func, &values, &async);
		if (err == -EINVAL) {
			nr_undecodable++;
			err = 0;
		}
		if (err > 0) {
			char tag[sizeof(TAG) + 6 * err];

			if (!format_tag(tag, values, err, size, async))
				continue;
			if (verbose > 1)
				fprintf(stderr, "fmodret: %s %s\n", name, tag + strlen(TAG));
			err = btf__add_decl_tag(btf, tag, id, -1);
			nr_tags++;
		}
	}
	snprintf(counts, sizeof(counts),
		 "%zu of %zu functions are tagged, %zu of the %zu which were scanned cannot be decoded",
		 nr_tags, nr_funcs, nr_undecodable, nr_scanned);
	/*
	 * A function which cannot be decoded costs a target, not the build. But
	 * if the decoder is lost in the code of vmlinux, don't leave that to be
	 * found out by a program which does not load.
	 */
	if (err >= 0 && !base && (!nr_tags || nr_undecodable > nr_scanned / 100)) {
		fprintf(stderr, "FAILED: --fmodret_scan: %s\n", counts);
		err = -EINVAL;
	} else if (!base || verbose) {
		printf("  FMODRET %s\n", counts);
	}
out:
	free(denied);
	free(bpf_funcs);
	scan_close(scan);
	image_close(&img);
	return err < 0 ? err : 0;
}
