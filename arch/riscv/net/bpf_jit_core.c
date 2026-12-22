// SPDX-License-Identifier: GPL-2.0
/*
 * Common functionality for RV32 and RV64 BPF JIT compilers
 *
 * Copyright (c) 2019 Björn Töpel <bjorn.topel@gmail.com>
 *
 */

#include <linux/bpf.h>
#include <linux/filter.h>
#include <linux/memory.h>
#include <linux/percpu.h>
#include <asm/text-patching.h>
#include <asm/cfi.h>
#include "bpf_jit.h"

/* Number of iterations to try until offsets converge. */
#define NR_JIT_ITERATIONS	32
#define PLT_TARGET_NBYTES	(IS_ENABLED(CONFIG_64BIT) ? sizeof(u64) : 0)

static int build_body(struct rv_jit_context *ctx, bool extra_pass, int *offset)
{
	const struct bpf_prog *prog = ctx->prog;
	int i;

	/* reset per-pass tailcall epilogue offset */
	ctx->tc_epilog_off = 0;
	for (i = 0; i < prog->len; i++) {
		const struct bpf_insn *insn = &prog->insnsi[i];
		int start_ninsns = ctx->ninsns;
		int ret;

		ret = bpf_jit_emit_insn(insn, ctx, extra_pass);
		if (ret < 0)
			return ret;
		if (offset)
			offset[i] = start_ninsns;
		if (ret > 0) {
			i++; /* skip the next instruction */
			if (offset)
				offset[i] = start_ninsns;
		}
	}

	if (offset)
		offset[i] = ctx->ninsns;

	return 0;
}

bool bpf_jit_needs_zext(void)
{
	return true;
}

static u32 priv_stack_size(struct bpf_prog *prog)
{
	return round_up(prog->aux->stack_depth, STACK_ALIGN) +
	       2 * PRIV_STACK_GUARD_SZ;
}

static int alloc_priv_stack(struct bpf_prog *prog)
{
	u32 size = priv_stack_size(prog);
	u32 end = (size - PRIV_STACK_GUARD_SZ) / sizeof(u64);
	void __percpu *ptr;
	int cpu, i;

	ptr = __alloc_percpu_gfp(size, STACK_ALIGN, GFP_KERNEL);
	if (!ptr)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		u64 *stack = per_cpu_ptr(ptr, cpu);

		for (i = 0; i < PRIV_STACK_GUARD_SZ / sizeof(u64); i++) {
			stack[i] = PRIV_STACK_GUARD_VAL;
			stack[end + i] = PRIV_STACK_GUARD_VAL;
		}
	}
	prog->aux->priv_stack_ptr = ptr;
	return 0;
}

static void priv_stack_check_guard(struct bpf_prog *prog)
{
	u32 end = (priv_stack_size(prog) - PRIV_STACK_GUARD_SZ) / sizeof(u64);
	int cpu;

	for_each_possible_cpu(cpu) {
		u64 *stack = per_cpu_ptr(prog->aux->priv_stack_ptr, cpu);

		if (stack[0] != PRIV_STACK_GUARD_VAL ||
		    stack[1] != PRIV_STACK_GUARD_VAL ||
		    stack[end] != PRIV_STACK_GUARD_VAL ||
		    stack[end + 1] != PRIV_STACK_GUARD_VAL) {
			pr_err("bpf-jit: private stack overflow/underflow guard of prog %s corrupted on CPU %d\n",
			       bpf_jit_get_prog_name(prog), cpu);
			return;
		}
	}
}

static void free_priv_stack(struct bpf_prog *prog)
{
	free_percpu(prog->aux->priv_stack_ptr);
	prog->aux->priv_stack_ptr = NULL;
}

struct bpf_prog *bpf_int_jit_compile(struct bpf_verifier_env *env, struct bpf_prog *prog)
{
	unsigned int prog_size = 0, extable_size = 0;
	bool extra_pass = false;
	int pass = 0, prev_ninsns = 0, i;
	struct rv_jit_data *jit_data;
	struct rv_jit_context *ctx;
	u16 stack_arg_cnt;

	if (!prog->jit_requested)
		return prog;

	jit_data = prog->aux->jit_data;
	if (!jit_data) {
		jit_data = kzalloc_obj(*jit_data);
		if (!jit_data) {
			return prog;
		}
		prog->aux->jit_data = jit_data;
	}

	ctx = &jit_data->ctx;

	if (ctx->offset) {
		extra_pass = true;
		prog_size = sizeof(*ctx->insns) * ctx->ninsns;
		goto skip_init_ctx;
	}

	if (bpf_prog_uses_arena_insns(prog)) {
		ctx->arena_vm_start = bpf_arena_get_kern_vm_start(prog->aux->arena);
		ctx->user_vm_start = bpf_arena_get_user_vm_start(prog->aux->arena);
	}

	stack_arg_cnt = bpf_out_stack_arg_cnt(env, prog);
	/* First 3 stack args in regs, rest on stack */
	ctx->stack_arg_sz = stack_arg_cnt > RV_EXTRA_STK_ARGS ?
			    round_up((stack_arg_cnt - RV_EXTRA_STK_ARGS) * 8, STACK_ALIGN) : 0;

	ctx->prog = prog;
	if (prog->aux->jits_use_priv_stack && alloc_priv_stack(prog))
		goto out_free_hdr;

	ctx->offset = kvzalloc_objs(int, prog->len + 1);
	if (!ctx->offset)
		goto out_free_hdr;

	if (build_body(ctx, extra_pass, NULL))
		goto out_free_hdr;

	for (i = 0; i <= prog->len; i++) {
		prev_ninsns += 32;
		ctx->offset[i] = prev_ninsns;
	}

	for (i = 0; i < NR_JIT_ITERATIONS; i++) {
		pass++;
		ctx->ninsns = 0;

		bpf_jit_build_prologue(ctx, bpf_is_subprog(prog));

		if (build_body(ctx, extra_pass, ctx->offset))
			goto out_free_hdr;

		bpf_jit_build_epilogue(ctx);

		/* compare before variable PLT alignment padding */
		if (ctx->offset[prog->len] == prev_ninsns) {
			/* obtain the actual prog size */
			prog_size = sizeof(*ctx->insns) * ctx->ninsns;

			if (jit_data->header)
				break;

			extable_size = prog->aux->num_exentries *
				sizeof(struct exception_table_entry);

			jit_data->ro_header =
				bpf_jit_binary_pack_alloc(prog_size + PLT_TARGET_NBYTES + extable_size,
							  &jit_data->ro_image, sizeof(u64),
							  &jit_data->header, &jit_data->image,
							  bpf_fill_ill_insns,
							  bpf_prog_was_classic(prog));
			if (!jit_data->ro_header)
				goto out_free_hdr;

			/*
			 * Use the image(RW) for writing the JITed instructions. But also save
			 * the ro_image(RX) for calculating the offsets in the image. The RW
			 * image will be later copied to the RX image from where the program
			 * will run. The bpf_jit_binary_pack_finalize() will do this copy in the
			 * final step.
			 */
			ctx->ro_insns = (u16 *)jit_data->ro_image;
			ctx->insns = (u16 *)jit_data->image;
			/*
			 * Now, when the image is allocated, the image can
			 * potentially shrink more (auipc/jalr -> jal).
			 */
		}
		prev_ninsns = ctx->offset[prog->len];
	}

	if (i == NR_JIT_ITERATIONS) {
		pr_err("bpf-jit: image did not converge in <%d passes!\n", i);
		goto out_free_hdr;
	}

	if (extable_size)
		prog->aux->extable = (void *)ctx->ro_insns + prog_size + PLT_TARGET_NBYTES;

skip_init_ctx:
	pass++;
	ctx->ninsns = 0;
	ctx->nexentries = 0;

	bpf_jit_build_prologue(ctx, bpf_is_subprog(prog));
	if (build_body(ctx, extra_pass, NULL))
		goto out_free_hdr;
	bpf_jit_build_epilogue(ctx);

	if (bpf_jit_enable > 1)
		bpf_jit_dump(prog->len, prog_size, pass, ctx->insns);

	if (!prog->is_func || extra_pass) {
		if (WARN_ON(bpf_jit_binary_pack_finalize(jit_data->ro_header, jit_data->header))) {
			/* ro_header has been freed */
			jit_data->ro_header = NULL;
			jit_data->header = NULL;
			goto out_free_hdr;
		}
	}

	prog->bpf_func = (void *)ctx->ro_insns + cfi_get_offset();
	prog->jited = 1;
	prog->jited_len = prog_size - cfi_get_offset();

	if (!prog->is_func || extra_pass) {
		for (i = 0; i <= prog->len; i++)
			ctx->offset[i] = ninsns_rvoff(ctx->offset[i]);
		bpf_prog_fill_jited_linfo(prog, ctx->offset + 1);
		bpf_prog_update_insn_ptrs(prog, ctx->offset, jit_data->ro_image);
		goto out_free_ctx;
	}

	return prog;

out_free_hdr:
	if (extra_pass) {
		prog->bpf_func = NULL;
		prog->jited = 0;
		prog->jited_len = 0;
	}
	if (jit_data->header) {
		bpf_arch_text_copy(&jit_data->ro_header->size, &jit_data->header->size,
				   sizeof(jit_data->header->size));
		bpf_jit_binary_pack_free(jit_data->ro_header, jit_data->header);
	}
	free_priv_stack(prog);
out_free_ctx:
	kvfree(ctx->offset);
	kfree(jit_data);
	prog->aux->jit_data = NULL;
	return prog;
}

u64 bpf_jit_alloc_exec_limit(void)
{
	return BPF_JIT_REGION_SIZE;
}

void *bpf_arch_text_copy(void *dst, void *src, size_t len)
{
	int ret;

	mutex_lock(&text_mutex);
	ret = patch_text_nosync(dst, src, len);
	mutex_unlock(&text_mutex);

	if (ret)
		return ERR_PTR(-EINVAL);

	return dst;
}

int bpf_arch_text_invalidate(void *dst, size_t len)
{
	int ret;

	mutex_lock(&text_mutex);
	ret = patch_text_set_nosync(dst, 0, len);
	mutex_unlock(&text_mutex);

	return ret;
}

void bpf_jit_free(struct bpf_prog *prog)
{
	if (prog->jited) {
		struct rv_jit_data *jit_data = prog->aux->jit_data;
		struct bpf_binary_header *hdr;

		/*
		 * If we fail the final pass of JIT (from jit_subprogs),
		 * the program may not be finalized yet. Call finalize here
		 * before freeing it.
		 */
		if (jit_data) {
			bpf_jit_binary_pack_finalize(jit_data->ro_header, jit_data->header);
			kvfree(jit_data->ctx.offset);
			kfree(jit_data);
		}
		prog->bpf_func = (void *)prog->bpf_func - cfi_get_offset();
		hdr = bpf_jit_binary_pack_hdr(prog);
		bpf_jit_binary_pack_free(hdr, NULL);
		if (prog->aux->priv_stack_ptr) {
			priv_stack_check_guard(prog);
			free_priv_stack(prog);
		}
		WARN_ON_ONCE(!bpf_prog_kallsyms_verify_off(prog));
	}

	bpf_prog_unlock_free(prog);
}
