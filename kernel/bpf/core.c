// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Linux Socket Filter - Kernel level socket filtering
 *
 * Based on the design of the Berkeley Packet Filter. The new
 * internal format has been designed by PLUMgrid:
 *
 *	Copyright (c) 2011 - 2014 PLUMgrid, http://plumgrid.com
 *
 * Authors:
 *
 *	Jay Schulist <jschlst@samba.org>
 *	Alexei Starovoitov <ast@plumgrid.com>
 *	Daniel Borkmann <dborkman@redhat.com>
 *
 * Andi Kleen - Fix a few bad bugs and races.
 * Kris Katterjohn - Added many additional checks in bpf_check_classic()
 */

#include <uapi/linux/btf.h>
#include <linux/ctype.h>
#include <linux/filter.h>
#include <linux/sched/isolation.h>
#include <linux/sched/signal.h>
#include <linux/skbuff.h>
#include <linux/static_call.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/prandom.h>
#include <linux/bpf.h>
#include <linux/btf.h>
#include <linux/hex.h>
#include <linux/objtool.h>
#include <linux/overflow.h>
#include <linux/rbtree_latch.h>
#include <linux/kallsyms.h>
#include <linux/rcupdate.h>
#include <linux/perf_event.h>
#include <linux/extable.h>
#include <linux/log2.h>
#include <linux/bpf_verifier.h>
#include <linux/nodemask.h>
#include <linux/nospec.h>
#include <linux/bpf_mem_alloc.h>
#include <linux/memcontrol.h>
#include <linux/execmem.h>
#include <crypto/sha2.h>

#include <asm/barrier.h>
#include <linux/unaligned.h>

/* Registers */
#define BPF_R0	regs[BPF_REG_0]
#define BPF_R1	regs[BPF_REG_1]
#define BPF_R2	regs[BPF_REG_2]
#define BPF_R3	regs[BPF_REG_3]
#define BPF_R4	regs[BPF_REG_4]
#define BPF_R5	regs[BPF_REG_5]
#define BPF_R6	regs[BPF_REG_6]
#define BPF_R7	regs[BPF_REG_7]
#define BPF_R8	regs[BPF_REG_8]
#define BPF_R9	regs[BPF_REG_9]
#define BPF_R10	regs[BPF_REG_10]

/* Named registers */
#define DST	regs[insn->dst_reg]
#define SRC	regs[insn->src_reg]
#define FP	regs[BPF_REG_FP]
#define AX	regs[BPF_REG_AX]
#define ARG1	regs[BPF_REG_ARG1]
#define CTX	regs[BPF_REG_CTX]
#define OFF	insn->off
#define IMM	insn->imm

struct bpf_mem_alloc bpf_global_ma;
bool bpf_global_ma_set;

/* No hurry in this branch
 *
 * Exported for the bpf jit load helper.
 */
void *bpf_internal_load_pointer_neg_helper(const struct sk_buff *skb, int k, unsigned int size)
{
	u8 *ptr = NULL;

	if (k >= SKF_NET_OFF) {
		if (unlikely(!bpf_skb_has_network_header(skb)))
			return NULL;
		ptr = skb_network_header(skb) + k - SKF_NET_OFF;
	} else if (k >= SKF_LL_OFF) {
		if (unlikely(!skb_mac_header_was_set(skb)))
			return NULL;
		ptr = skb_mac_header(skb) + k - SKF_LL_OFF;
	}
	if (ptr >= skb->head && ptr + size <= skb_tail_pointer(skb))
		return ptr;

	return NULL;
}

/* tell bpf programs that include vmlinux.h kernel's PAGE_SIZE */
enum page_size_enum {
	__PAGE_SIZE = PAGE_SIZE
};

struct bpf_prog *bpf_prog_alloc_no_stats(unsigned int size, gfp_t gfp_extra_flags)
{
	gfp_t gfp_flags = bpf_memcg_flags(GFP_KERNEL | __GFP_ZERO | gfp_extra_flags);
	struct bpf_prog_aux *aux;
	struct bpf_prog *fp;

	size = round_up(size, __PAGE_SIZE);
	/* fp->pages cannot count more */
	if (size / PAGE_SIZE > U16_MAX)
		return NULL;
	fp = __vmalloc(size, gfp_flags);
	if (fp == NULL)
		return NULL;

	aux = kzalloc_obj(*aux, bpf_memcg_flags(GFP_KERNEL | gfp_extra_flags));
	if (aux == NULL) {
		vfree(fp);
		return NULL;
	}
	fp->pages = size / PAGE_SIZE;
	fp->aux = aux;
	fp->aux->main_prog_aux = aux;
	fp->aux->prog = fp;
	fp->jit_requested = ebpf_jit_enabled();
	fp->jit_required = IS_ENABLED(CONFIG_BPF_JIT_ALWAYS_ON);
	fp->blinding_requested = bpf_jit_blinding_enabled(fp);
#ifdef CONFIG_CGROUP_BPF
	aux->cgroup_atype = CGROUP_BPF_ATTACH_TYPE_INVALID;
#endif

	INIT_LIST_HEAD_RCU(&fp->aux->ksym.lnode);
#ifdef CONFIG_FINEIBT
	INIT_LIST_HEAD_RCU(&fp->aux->ksym_prefix.lnode);
#endif
	mutex_init(&fp->aux->used_maps_mutex);
	mutex_init(&fp->aux->ext_mutex);
	mutex_init(&fp->aux->dst_mutex);
	spin_lock_init(&fp->aux->st_ops_assoc_lock);

	return fp;
}

struct bpf_prog *bpf_prog_alloc(unsigned int size, gfp_t gfp_extra_flags)
{
	gfp_t gfp_flags = bpf_memcg_flags(GFP_KERNEL | __GFP_ZERO | gfp_extra_flags);
	struct bpf_prog *prog;
	int cpu;

	prog = bpf_prog_alloc_no_stats(size, gfp_extra_flags);
	if (!prog)
		return NULL;

	prog->stats = alloc_percpu_gfp(struct bpf_prog_stats, gfp_flags);
	if (!prog->stats) {
		kfree(prog->aux);
		vfree(prog);
		return NULL;
	}

	for_each_possible_cpu(cpu) {
		struct bpf_prog_stats *pstats;

		pstats = per_cpu_ptr(prog->stats, cpu);
		u64_stats_init(&pstats->syncp);
	}
	return prog;
}

int bpf_prog_alloc_jited_linfo(struct bpf_prog *prog)
{
	if (!prog->aux->nr_linfo || !prog->jit_requested)
		return 0;

	prog->aux->jited_linfo = kvzalloc_objs(*prog->aux->jited_linfo,
					       prog->aux->nr_linfo,
					       bpf_memcg_flags(GFP_KERNEL | BPF_GFP_MAYFAIL));
	if (!prog->aux->jited_linfo)
		return -ENOMEM;

	return 0;
}

void bpf_prog_jit_attempt_done(struct bpf_prog *prog)
{
	if (prog->aux->jited_linfo &&
	    (!prog->jited || !prog->aux->jited_linfo[0])) {
		kvfree(prog->aux->jited_linfo);
		prog->aux->jited_linfo = NULL;
	}

	bpf_free_kfunc_tab(prog->aux->kfunc_tab);
	prog->aux->kfunc_tab = NULL;
}

/* The jit engine is responsible to provide an array
 * for insn_off to the jited_off mapping (insn_to_jit_off).
 *
 * The idx to this array is the insn_off.  Hence, the insn_off
 * here is relative to the prog itself instead of the main prog.
 * This array has one entry for each xlated bpf insn.
 *
 * jited_off is the byte off to the end of the jited insn, counted from
 * the start of the jited image, which is cfi_get_offset() bytes before
 * prog->bpf_func.
 *
 * Hence, with
 * insn_start:
 *      The first bpf insn off of the prog.  The insn off
 *      here is relative to the main prog.
 *      e.g. if prog is a subprog, insn_start > 0
 * linfo_idx:
 *      The prog's idx to prog->aux->linfo and jited_linfo
 *
 * jited_linfo[linfo_idx] = prog->bpf_func
 *
 * For i > linfo_idx,
 *
 * jited_linfo[i] = prog->bpf_func - cfi_get_offset() +
 *	insn_to_jit_off[linfo[i].insn_off - insn_start - 1]
 */
void bpf_prog_fill_jited_linfo(struct bpf_prog *prog,
			       const u32 *insn_to_jit_off)
{
	u32 linfo_idx, insn_start, insn_end, nr_linfo, i;
	const struct bpf_line_info *linfo;
	void **jited_linfo;

	if (!prog->aux->jited_linfo ||
	    (prog->aux->func_idx && prog->aux->func_idx >= prog->aux->func_cnt))
		/* Userspace did not provide linfo */
		return;

	linfo_idx = prog->aux->linfo_idx;
	linfo = &prog->aux->linfo[linfo_idx];
	insn_start = linfo[0].insn_off;
	insn_end = insn_start + prog->len;

	jited_linfo = &prog->aux->jited_linfo[linfo_idx];
	jited_linfo[0] = prog->bpf_func;

	nr_linfo = prog->aux->nr_linfo - linfo_idx;

	for (i = 1; i < nr_linfo && linfo[i].insn_off < insn_end; i++)
		/* The verifier ensures that linfo[i].insn_off is
		 * strictly increasing
		 */
		jited_linfo[i] = prog->bpf_func - cfi_get_offset() +
			insn_to_jit_off[linfo[i].insn_off - insn_start - 1];
}

struct bpf_prog *bpf_prog_realloc(struct bpf_prog *fp_old, unsigned int size,
				  gfp_t gfp_extra_flags)
{
	gfp_t gfp_flags = bpf_memcg_flags(GFP_KERNEL | __GFP_ZERO | gfp_extra_flags);
	struct bpf_prog *fp;
	u32 pages;

	size = round_up(size, PAGE_SIZE);
	pages = size / PAGE_SIZE;
	if (pages <= fp_old->pages)
		return fp_old;
	/* fp->pages cannot count more */
	if (pages > U16_MAX)
		return NULL;

	fp = __vmalloc(size, gfp_flags);
	if (fp) {
		memcpy(fp, fp_old, fp_old->pages * PAGE_SIZE);
		fp->pages = pages;
		fp->aux->prog = fp;
		bpf_prog_dev_bound_moved(fp);

		/* We keep fp->aux from fp_old around in the new
		 * reallocated structure.
		 */
		fp_old->aux = NULL;
		fp_old->stats = NULL;
		__bpf_prog_free(fp_old);
	}

	return fp;
}

void __bpf_prog_free(struct bpf_prog *fp)
{
	if (fp->aux) {
#ifdef CONFIG_BPF_SYSCALL
		bpf_prog_stream_free(fp);
#endif
		mutex_destroy(&fp->aux->used_maps_mutex);
		mutex_destroy(&fp->aux->dst_mutex);
		kfree(fp->aux->poke_tab);
		kfree(fp->aux);
	}
	free_percpu(fp->stats);
	vfree(fp);
}

int bpf_prog_calc_tag(struct bpf_prog *fp)
{
	size_t size = bpf_prog_insn_size(fp);
	struct bpf_insn *dst;
	bool was_ld_map;
	u32 i;

	dst = __vmalloc(size, BPF_VERIFIER_GFP);
	if (!dst)
		return -ENOMEM;

	/* We need to take out the map fd for the digest calculation
	 * since they are unstable from user space side.
	 */
	for (i = 0, was_ld_map = false; i < fp->len; i++) {
		dst[i] = fp->insnsi[i];
		if (!was_ld_map &&
		    dst[i].code == (BPF_LD | BPF_IMM | BPF_DW) &&
		    (dst[i].src_reg == BPF_PSEUDO_MAP_FD ||
		     dst[i].src_reg == BPF_PSEUDO_MAP_VALUE)) {
			was_ld_map = true;
			dst[i].imm = 0;
		} else if (was_ld_map &&
			   dst[i].code == 0 &&
			   dst[i].dst_reg == 0 &&
			   dst[i].src_reg == 0 &&
			   dst[i].off == 0) {
			was_ld_map = false;
			dst[i].imm = 0;
		} else {
			was_ld_map = false;
		}
	}
	sha256((u8 *)dst, size, fp->digest);
	vfree(dst);
	return 0;
}

static int patch_list_reserve_patch(struct bpf_patch_list *pl)
{
	struct bpf_insn_patch *p;
	u32 cap;

	if (pl->cnt < pl->cap)
		return 0;

	cap = max(pl->cap * 2, 16U);
	p = kvrealloc(pl->patches, array_size(cap, sizeof(*p)), BPF_VERIFIER_GFP);
	if (!p)
		return -ENOMEM;
	pl->patches = p;
	pl->cap = cap;
	return 0;
}

static int patch_list_reserve_insns(struct bpf_patch_list *pl, u32 cnt)
{
	struct bpf_insn *insns;
	u32 cap;

	if (pl->insn_cnt + cnt <= pl->insn_cap)
		return 0;

	cap = max3(pl->insn_cap * 2, pl->insn_cnt + cnt, 64U);
	insns = kvrealloc(pl->insns, array_size(cap, sizeof(*insns)), BPF_VERIFIER_GFP);
	if (!insns)
		return -ENOMEM;
	pl->insns = insns;
	pl->insn_cap = cap;
	return 0;
}

/* Extract the pc-relative operand of a jump, a subprog call or a ld_imm64 of a subprog. */
static bool insn_get_rel(const struct bpf_insn *insn, s64 *rel, bool *is_imm)
{
	u8 code = insn->code;

	if (bpf_pseudo_func(insn) || bpf_pseudo_call(insn)) {
		*rel = insn->imm;
		*is_imm = true;
		return true;
	}
	if ((BPF_CLASS(code) != BPF_JMP && BPF_CLASS(code) != BPF_JMP32) ||
	    BPF_OP(code) == BPF_CALL || BPF_OP(code) == BPF_EXIT ||
	    code == (BPF_JMP | BPF_TAIL_CALL) || code == (BPF_JMP | BPF_JA | BPF_X))
		return false;

	*is_imm = bpf_jmp_offset_is_imm(insn);
	*rel = bpf_jmp_offset(insn);
	return true;
}

/* Whether one of the 'len' insns of a patch in front of the last one jumps past it. */
static bool patch_list_jumps_past(const struct bpf_insn *insns, u32 len)
{
	bool is_imm;
	s64 rel;
	u32 k;

	for (k = 0; k + 1 < len; k++)
		if (insn_get_rel(&insns[k], &rel, &is_imm) && (s64)k + rel + 1 >= len)
			return true;
	return false;
}

#define NO_JUMP U32_MAX

/*
 * Where insn 'idx' of patch 'p' goes in the new image. Calls go to the start
 * of a patch, img->new_off[], jumps to img->new_tgt[].
 */
static int patch_insn_target(const struct bpf_patch_image *img, const struct bpf_insn_patch *p,
			     const struct bpf_insn *insn, u32 idx, u32 *pos)
{
	bool is_imm, call = bpf_pseudo_func(insn) || bpf_pseudo_call(insn);
	s64 rel, tgt;

	*pos = NO_JUMP;
	if (!insn_get_rel(insn, &rel, &is_imm))
		return 0;

	if (idx + 1 == p->jmp) {
		tgt = p->jmp_to;
	} else if (idx + 1 == p->jmp2) {
		tgt = p->jmp2_to;
	} else if (idx + 1 == p->jmp3) {
		tgt = p->jmp3_to;
	} else if (idx == p->self) {
		tgt = p->off + rel + 1;
	} else {
		tgt = idx + rel + 1;
		if (tgt < 0)
			return -EFAULT;
		*pos = img->new_off[p->off] + tgt;
		if (tgt < p->len)
			return 0;
		/* the patch pushed what follows 'off' down by len - 1 */
		tgt += (s64)p->off - p->len + 1;
	}
	if (tgt < 0 || tgt > img->cnt)
		return -EFAULT;

	*pos = (call ? img->new_off : img->new_tgt)[tgt];
	if (idx + 1 == p->jmp && p->jmp_back)
		*pos = img->new_off[tgt] - p->jmp_back;
	return 0;
}

/*
 * Queue the replacement of insn 'off' of 'prog' by 'patch[0..len)'. Patches
 * are queued in increasing order of 'off' and applied together, so a pass
 * keeps addressing insns by their index in 'prog'. The last insn of the patch
 * stands for insn 'off': a copy of a jump or a call goes where it went. The
 * others jump inside of the patch, ahead, or see bpf_patch_list_jump().
 * Patching 'off' again replaces the last insn of its patch, and the insns in
 * front of it must not jump past it.
 *
 * Return the copy of the last insn of the patch, which stays valid until the
 * next call.
 *
 * The caller sees to the order, to off < prog->len and to len > 0.
 */
struct bpf_insn *__bpf_patch_list_add(struct bpf_patch_list *pl,
				      const struct bpf_prog *prog, u32 off,
				      const struct bpf_insn *patch, u32 len)
{
	struct bpf_insn_patch *p = pl->cnt ? &pl->patches[pl->cnt - 1] : NULL;
	int err;

	if (p && off == p->off) {
		if (WARN_ON_ONCE(p->self != p->len - 1 ||
				 patch_list_jumps_past(pl->insns + p->start, p->len)))
			return ERR_PTR(-EFAULT);
		err = patch_list_reserve_insns(pl, len - 1);
		if (err)
			return ERR_PTR(err);
		/* the last patch is at the end of pl->insns */
		memcpy(pl->insns + p->start + p->len - 1, patch, len * sizeof(*patch));
		p->len += len - 1;
		p->self = p->len - 1;
		pl->insn_cnt += len - 1;
		return &pl->insns[p->start + p->len - 1];
	}

	err = patch_list_reserve_patch(pl) ?: patch_list_reserve_insns(pl, len);
	if (err)
		return ERR_PTR(err);

	p = &pl->patches[pl->cnt++];
	*p = (struct bpf_insn_patch){
		.off = off,
		.len = len,
		.self = len - 1,
		.start = pl->insn_cnt,
		.orig = prog->insnsi[off],
	};
	memcpy(pl->insns + p->start, patch, len * sizeof(*patch));
	pl->insn_cnt += len;

	return &pl->insns[p->start + len - 1];
}

/* Queue the removal of insn 'off'. Jumps to it land on the next insn that stays. */
int __bpf_patch_list_del(struct bpf_patch_list *pl, const struct bpf_prog *prog,
			 u32 off)
{
	int err = patch_list_reserve_patch(pl);

	if (err)
		return err;
	pl->patches[pl->cnt++] = (struct bpf_insn_patch){ .off = off };
	return 0;
}

/*
 * Queue 'insns[0..cnt)' to go in front of insn 'off'. Jumps to 'off',
 * instruction arrays and poke descriptors still name the insn at 'off', while
 * subprogs, line info, function pointers and calls that start at 'off' start
 * at the first inserted insn. Inserting in front of a queued patch puts the
 * insns in front of it. 'off' is the start of a subprog, so nothing falls
 * through to the inserted insns.
 * Or queue them to go 'behind' insn 'off'. That is the last patch of 'off'.
 */
int __bpf_patch_list_insert(struct bpf_patch_list *pl, const struct bpf_prog *prog,
			    u32 off, const struct bpf_insn *insns, u32 cnt, bool behind)
{
	struct bpf_insn_patch *p = pl->cnt ? &pl->patches[pl->cnt - 1] : NULL;
	struct bpf_insn *insn;
	int err;

	if (!p || off != p->off) {
		insn = __bpf_patch_list_add(pl, prog, off, &prog->insnsi[off], 1);
		if (IS_ERR(insn))
			return PTR_ERR(insn);
		p = &pl->patches[pl->cnt - 1];
	}

	err = patch_list_reserve_insns(pl, cnt);
	if (err)
		return err;

	/* the last patch is at the end of pl->insns */
	insn = pl->insns + p->start;
	if (behind) {
		insn += p->len;
	} else {
		memmove(insn + cnt, insn, p->len * sizeof(*insns));
		p->target += cnt;
		p->self += cnt;
		p->jmp += p->jmp ? cnt : 0;
		p->jmp2 += p->jmp2 ? cnt : 0;
		p->jmp3 += p->jmp3 ? cnt : 0;
	}
	memcpy(insn, insns, cnt * sizeof(*insns));
	p->len += cnt;
	pl->insn_cnt += cnt;
	return 0;
}

/*
 * 'insn' of the last patch goes to insn 'to' of the old image, however far that is.
 * With 'back' it goes to the last insns of the patch of insn 'to - 1'.
 * A patch has three such jumps at most, and only the first one has 'back'.
 */
void bpf_patch_list_jump(struct bpf_patch_list *pl, const struct bpf_insn *insn, u32 to, u32 back)
{
	struct bpf_insn_patch *p = &pl->patches[pl->cnt - 1];
	u32 jmp = insn - &pl->insns[p->start] + 1;

	if (p->jmp) {
		/*
		 * A patch has no room for a fourth jump, nor for 'back' of a later one. Make such a
		 * jump lead out of the program, so that bpf_patch_list_build() fails.
		 */
		if (WARN_ON_ONCE(p->jmp3 || back))
			to = U32_MAX;
		if (p->jmp2) {
			p->jmp3 = jmp;
			p->jmp3_to = to;
		} else {
			p->jmp2 = jmp;
			p->jmp2_to = to;
		}
		return;
	}
	p->jmp = jmp;
	p->jmp_to = to;
	p->jmp_back = back;
}

void bpf_patch_list_release(struct bpf_patch_list *pl)
{
	kvfree(pl->patches);
	kvfree(pl->insns);
	memset(pl, 0, sizeof(*pl));
}

/*
 * Map the index of each line info record to its new one in img->new_linfo[].
 * The record of a removed insn goes away: it gets the index of the next
 * record. The last one before the next insn that stays moves to that insn
 * instead, unless the insn has its own line info.
 */
static int patch_image_map_linfo(struct bpf_patch_image *img, const struct bpf_prog *prog)
{
	const struct bpf_line_info *linfo = prog->aux->linfo;
	u32 i, j, pos, next, nr = prog->aux->nr_linfo;

	img->new_linfo = kvmalloc_array(nr + 1, sizeof(u32), BPF_VERIFIER_GFP);
	if (!img->new_linfo)
		return -ENOMEM;
	img->nr_linfo = nr;

	for (i = 0, j = 0; i < nr; i++) {
		img->new_linfo[i] = j;
		if (bpf_patch_image_deleted(img, linfo[i].insn_off)) {
			pos = bpf_patch_image_remap(img, img->new_off, linfo[i].insn_off);
			next = i + 1 < nr ?
			       bpf_patch_image_remap(img, img->new_off, linfo[i + 1].insn_off) :
			       U32_MAX;
			if (pos >= img->new_cnt || next == pos)
				continue;
		}
		j++;
	}
	img->new_linfo[nr] = j;
	return 0;
}

static bool is_short_jump(const struct bpf_insn *insn)
{
	bool is_imm;
	s64 rel;

	return insn_get_rel(insn, &rel, &is_imm) && !is_imm;
}

/*
 * Some jump is out of its 16-bit range. 'tgt' has the targets of all jumps.
 *
 *   goto far          ->  gotol far
 *
 *   if r1 > r2        ->  if r1 > r2 goto +1     also may_goto, unwind_goto
 *      goto far           goto +1
 *                         gotol far
 *
 * That moves the targets of other jumps away. One pass is enough: take each
 * jump for far that would be far with all jumps that it goes over relaxed.
 */
static int patch_image_relax(struct bpf_patch_image *img, u32 *tgt)
{
	u32 cnt = img->new_cnt, pos, to, lo, hi, n, *map;
	unsigned long *far __free(kvfree) = NULL;
	struct bpf_insn *insns = img->insns;

	far = kvcalloc(BITS_TO_LONGS(cnt), sizeof(long), BPF_VERIFIER_GFP);
	map = img->relaxed = kvmalloc_array(cnt + 1, sizeof(u32), BPF_VERIFIER_GFP);
	if (!far || !map)
		return -ENOMEM;

	for (pos = 0, n = 0; pos <= cnt; pos++) {
		map[pos] = pos + n;
		n += pos < cnt && is_short_jump(&insns[pos]) ? 2 : 0;
	}
	for (pos = 0; pos < cnt; pos++) {
		if (!is_short_jump(&insns[pos]))
			continue;
		lo = min(pos, tgt[pos]);
		hi = max(pos + 1, tgt[pos]);
		if (map[hi] - map[lo] <= S16_MAX)
			continue;
		if (insns[pos].code == (BPF_JMP | BPF_JA))
			insns[pos] = BPF_JMP32_A(0);
		else
			__set_bit(pos, far);
	}
	for (pos = 0, n = 0; pos <= cnt; pos++) {
		map[pos] = pos + n;
		n += pos < cnt && test_bit(pos, far) ? 2 : 0;
	}

	/* like kvmalloc(): the size of a prog fits into 32 bits */
	if (map[cnt] > INT_MAX / sizeof(*insns))
		return -ENOMEM;
	if (map[cnt] > BPF_PROG_MAX_LEN)
		return -E2BIG;
	insns = kvrealloc(insns, array_size(map[cnt], sizeof(*insns)), BPF_VERIFIER_GFP);
	if (!insns)
		return -ENOMEM;
	img->insns = insns;
	for (pos = cnt; pos--;) {
		to = map[pos];
		insns[to] = insns[pos];
		if (!test_bit(pos, far))
			continue;
		insns[to].off = 1;
		insns[to + 1] = BPF_JMP_A(1);
		insns[to + 2] = BPF_JMP32_A(map[tgt[pos]] - to - 3);
		tgt[pos] = NO_JUMP;
	}
	for (pos = 0; pos <= img->cnt; pos++) {
		img->new_off[pos] = map[img->new_off[pos]];
		img->new_tgt[pos] = map[img->new_tgt[pos]];
	}
	img->grow += map[cnt] - cnt;
	img->new_cnt = map[cnt];
	return 0;
}

/*
 * Build the image of 'prog' with the queued patches applied in img->insns,
 * without touching 'prog'. img->new_off[] maps each old insn to the start of
 * its patch, img->new_tgt[] to where jumps to it land, both map a removed insn
 * to the next one that stays. img->new_linfo[] is there when insns are
 * removed, see patch_image_map_linfo(). On -EFAULT, img->bad is the old insn
 * whose jump is wrong. On -E2BIG, the image would have more than
 * BPF_PROG_MAX_LEN insns, and nothing of that size was allocated.
 * No list has both removed and inserted insns.
 */
int bpf_patch_list_build(const struct bpf_patch_list *pl, const struct bpf_prog *prog,
			 struct bpf_patch_image *img)
{
	u32 cnt = prog->len, i, k, n, pos, *map;
	u32 *tgt __free(kvfree) = NULL;
	bool far = false;
	int err;
	s64 rel;

	memset(img, 0, sizeof(*img));
	img->cnt = cnt;
	img->new_off = kvmalloc_array(cnt + 1, sizeof(u32), BPF_VERIFIER_GFP);
	img->new_tgt = kvmalloc_array(cnt + 1, sizeof(u32), BPF_VERIFIER_GFP);
	if (!img->new_off || !img->new_tgt)
		return -ENOMEM;

	for (i = 0, k = 0; i <= cnt; i++) {
		img->new_off[i] = i + img->grow;
		img->new_tgt[i] = img->new_off[i];
		if (k < pl->cnt && pl->patches[k].off == i) {
			img->new_tgt[i] += pl->patches[k].target;
			img->del |= !pl->patches[k].len;
			img->grow += pl->patches[k++].len - 1;
		}
	}
	img->short_cnt = img->new_cnt = cnt + img->grow;
	if (img->new_cnt > BPF_PROG_MAX_LEN)
		return -E2BIG;

	if (img->del && prog->aux->nr_linfo) {
		err = patch_image_map_linfo(img, prog);
		if (err)
			return err;
	}

	img->insns = kvmalloc_array(img->new_cnt, sizeof(*img->insns), BPF_VERIFIER_GFP);
	tgt = kvmalloc_array(img->new_cnt, sizeof(*tgt), BPF_VERIFIER_GFP);
	if (!img->insns || !tgt)
		return -ENOMEM;

	for (i = 0, k = 0, pos = 0; i < cnt; i++) {
		struct bpf_insn_patch none = { .off = i, .len = 1 };
		const struct bpf_insn *src = &prog->insnsi[i];
		const struct bpf_insn_patch *p = &none;

		if (k < pl->cnt && pl->patches[k].off == i) {
			p = &pl->patches[k++];
			src = &pl->insns[p->start];
		}

		for (n = 0; n < p->len; n++, pos++) {
			img->insns[pos] = src[n];
			err = patch_insn_target(img, p, &src[n], n, &tgt[pos]);
			if (err) {
				img->bad = i;
				return err;
			}
			rel = (s64)tgt[pos] - pos - 1;
			far |= is_short_jump(&src[n]) && rel != (s16)rel;
		}
	}

	err = far ? patch_image_relax(img, tgt) : 0;
	if (err)
		return err;

	for (i = 0, map = img->relaxed; i < img->short_cnt; i++) {
		if (tgt[i] == NO_JUMP)
			continue;
		pos = map ? map[i] : i;
		rel = (s64)(map ? map[tgt[i]] : tgt[i]) - pos - 1;
		if (is_short_jump(&img->insns[pos]))
			img->insns[pos].off = rel;
		else
			img->insns[pos].imm = rel;
	}
	return 0;
}

void bpf_patch_image_free(struct bpf_patch_image *img)
{
	kvfree(img->insns);
	kvfree(img->relaxed);
	kvfree(img->new_linfo);
	kvfree(img->new_tgt);
	kvfree(img->new_off);
	memset(img, 0, sizeof(*img));
}

/*
 * Move the poke descriptors and the line info of 'prog' along, then put the
 * new image in 'prog', which has room for it. The new value of an entry
 * depends on its old value and on the maps of 'img' only.
 */
void bpf_patch_image_install(struct bpf_prog *prog, const struct bpf_patch_image *img)
{
	struct bpf_line_info *linfo = prog->aux->linfo;
	u32 i, j;

	for (i = 0; i < prog->aux->size_poke_tab; i++)
		prog->aux->poke_tab[i].insn_idx =
			bpf_patch_image_remap(img, img->new_tgt,
					      prog->aux->poke_tab[i].insn_idx);

	for (i = 0, j = 0; i < prog->aux->nr_linfo; i++) {
		if (img->new_linfo && img->new_linfo[i] == img->new_linfo[i + 1])
			continue;
		linfo[j] = linfo[i];
		linfo[j++].insn_off = bpf_patch_image_remap(img, img->new_off,
							    linfo[i].insn_off);
	}
	prog->aux->nr_linfo = j;

	memcpy(prog->insnsi, img->insns, sizeof(*img->insns) * img->new_cnt);
	prog->len = img->new_cnt;
}

static void bpf_prog_kallsyms_del_subprogs(struct bpf_prog *fp)
{
	int i;

	for (i = 0; i < fp->aux->func_cnt; i++)
		bpf_prog_kallsyms_del(fp->aux->func[i]);
}

void bpf_prog_kallsyms_del_all(struct bpf_prog *fp)
{
	bpf_prog_kallsyms_del_subprogs(fp);
	bpf_prog_kallsyms_del(fp);
}

#ifdef CONFIG_BPF_JIT
/* All BPF JIT sysctl knobs here. */
int bpf_jit_enable   __read_mostly = IS_BUILTIN(CONFIG_BPF_JIT_DEFAULT_ON);
int bpf_jit_kallsyms __read_mostly = IS_BUILTIN(CONFIG_BPF_JIT_DEFAULT_ON);
int bpf_jit_harden   __read_mostly;
long bpf_jit_limit   __read_mostly;
long bpf_jit_limit_max __read_mostly;

static void
bpf_prog_ksym_set_addr(struct bpf_prog *prog)
{
	WARN_ON_ONCE(!bpf_prog_ebpf_jited(prog));

	prog->aux->ksym.start = (unsigned long) prog->bpf_func;
	prog->aux->ksym.end   = prog->aux->ksym.start + prog->jited_len;
}

static void
bpf_prog_ksym_set_name(struct bpf_prog *prog)
{
	char *sym = prog->aux->ksym.name;
	const char *end = sym + KSYM_NAME_LEN;
	const struct btf_type *type;
	const char *func_name;

	BUILD_BUG_ON(sizeof("bpf_prog_") +
		     sizeof(prog->tag) * 2 +
		     /* name has been null terminated.
		      * We should need +1 for the '_' preceding
		      * the name.  However, the null character
		      * is double counted between the name and the
		      * sizeof("bpf_prog_") above, so we omit
		      * the +1 here.
		      */
		     sizeof(prog->aux->name) > KSYM_NAME_LEN);

	sym += snprintf(sym, KSYM_NAME_LEN, "bpf_prog_");
	sym  = bin2hex(sym, prog->tag, sizeof(prog->tag));

	/* prog->aux->name will be ignored if full btf name is available */
	if (prog->aux->func_info_cnt && prog->aux->func_idx < prog->aux->func_info_cnt) {
		type = btf_type_by_id(prog->aux->btf,
				      prog->aux->func_info[prog->aux->func_idx].type_id);
		func_name = btf_name_by_offset(prog->aux->btf, type->name_off);
		snprintf(sym, (size_t)(end - sym), "_%s", func_name);
		/* the name of a function of Rust is not an identifier */
		for (; *sym; sym++)
			if (!isalnum(*sym) && *sym != '_' && *sym != '.')
				*sym = '_';
		return;
	}

	if (prog->aux->name[0])
		snprintf(sym, (size_t)(end - sym), "_%s", prog->aux->name);
	else
		*sym = 0;
}

static unsigned long bpf_get_ksym_start(struct latch_tree_node *n)
{
	return container_of(n, struct bpf_ksym, tnode)->start;
}

static __always_inline bool bpf_tree_less(struct latch_tree_node *a,
					  struct latch_tree_node *b)
{
	return bpf_get_ksym_start(a) < bpf_get_ksym_start(b);
}

static __always_inline int bpf_tree_comp(void *key, struct latch_tree_node *n)
{
	unsigned long val = (unsigned long)key;
	const struct bpf_ksym *ksym;

	ksym = container_of(n, struct bpf_ksym, tnode);

	if (val < ksym->start)
		return -1;
	/* Ensure that we detect return addresses as part of the program, when
	 * the final instruction is a call for a program part of the stack
	 * trace. Therefore, do val > ksym->end instead of val >= ksym->end.
	 */
	if (val > ksym->end)
		return  1;

	return 0;
}

static const struct latch_tree_ops bpf_tree_ops = {
	.less	= bpf_tree_less,
	.comp	= bpf_tree_comp,
};

static int bpf_tree_comp_start(void *key, struct latch_tree_node *n)
{
	unsigned long addr = (unsigned long)key;
	unsigned long start = bpf_get_ksym_start(n);

	if (addr < start)
		return -1;
	if (addr > start)
		return 1;
	return 0;
}

static const struct latch_tree_ops bpf_tree_start_ops = {
	.less	= bpf_tree_less,
	.comp	= bpf_tree_comp_start,
};

static DEFINE_SPINLOCK(bpf_lock);
static LIST_HEAD(bpf_kallsyms);
static struct latch_tree_root bpf_tree __cacheline_aligned;

void bpf_ksym_add(struct bpf_ksym *ksym)
{
	guard(spinlock_irqsave)(&bpf_lock);
	WARN_ON_ONCE(!list_empty(&ksym->lnode));
	list_add_tail_rcu(&ksym->lnode, &bpf_kallsyms);
	latch_tree_insert(&ksym->tnode, &bpf_tree, &bpf_tree_ops);
}

static void __bpf_ksym_del(struct bpf_ksym *ksym)
{
	if (list_empty(&ksym->lnode) || ksym->lnode.prev == LIST_POISON2)
		return;

	latch_tree_erase(&ksym->tnode, &bpf_tree, &bpf_tree_ops);
	list_del_rcu(&ksym->lnode);
}

void bpf_ksym_del(struct bpf_ksym *ksym)
{
	guard(spinlock_irqsave)(&bpf_lock);
	__bpf_ksym_del(ksym);
}

static bool bpf_prog_kallsyms_candidate(const struct bpf_prog *fp)
{
	return fp->jited && !bpf_prog_was_classic(fp);
}

void bpf_prog_kallsyms_add(struct bpf_prog *fp)
{
	if (!bpf_prog_kallsyms_candidate(fp) ||
	    !bpf_token_capable(fp->aux->token, CAP_BPF))
		return;

	bpf_prog_ksym_set_addr(fp);
	bpf_prog_ksym_set_name(fp);
	fp->aux->ksym.prog = true;

	bpf_ksym_add(&fp->aux->ksym);

#ifdef CONFIG_FINEIBT
	/*
	 * When FineIBT, code in the __cfi_foo() symbols can get executed
	 * and hence unwinder needs help.
	 */
	if (cfi_mode != CFI_FINEIBT)
		return;

	snprintf(fp->aux->ksym_prefix.name, KSYM_NAME_LEN,
		 "__cfi_%s", fp->aux->ksym.name);

	fp->aux->ksym_prefix.start = (unsigned long) fp->bpf_func - 16;
	fp->aux->ksym_prefix.end   = (unsigned long) fp->bpf_func;

	bpf_ksym_add(&fp->aux->ksym_prefix);
#endif
}

void bpf_prog_kallsyms_del(struct bpf_prog *fp)
{
	if (!bpf_prog_kallsyms_candidate(fp))
		return;

	bpf_ksym_del(&fp->aux->ksym);
#ifdef CONFIG_FINEIBT
	if (cfi_mode != CFI_FINEIBT)
		return;
	bpf_ksym_del(&fp->aux->ksym_prefix);
#endif
}

static struct bpf_ksym *bpf_ksym_find(unsigned long addr)
{
	struct latch_tree_node *n;

	n = latch_tree_find((void *)addr, &bpf_tree, &bpf_tree_ops);
	return n ? container_of(n, struct bpf_ksym, tnode) : NULL;
}

int bpf_address_lookup(unsigned long addr, unsigned long *size,
		       unsigned long *off, char *sym)
{
	struct bpf_ksym *ksym;
	int ret = 0;

	rcu_read_lock();
	ksym = bpf_ksym_find(addr);
	if (ksym) {
		unsigned long symbol_start = ksym->start;
		unsigned long symbol_end = ksym->end;

		ret = strscpy(sym, ksym->name, KSYM_NAME_LEN);

		if (size)
			*size = symbol_end - symbol_start;
		if (off)
			*off  = addr - symbol_start;
	}
	rcu_read_unlock();

	return ret;
}

bool is_bpf_text_address(unsigned long addr)
{
	bool ret;

	rcu_read_lock();
	ret = bpf_ksym_find(addr) != NULL;
	rcu_read_unlock();

	return ret;
}

struct bpf_prog *bpf_prog_ksym_find(unsigned long addr)
{
	struct bpf_ksym *ksym;

	WARN_ON_ONCE(!rcu_read_lock_held());
	ksym = bpf_ksym_find(addr);

	return ksym && ksym->prog ?
	       container_of(ksym, struct bpf_prog_aux, ksym)->prog :
	       NULL;
}

bool bpf_has_frame_pointer(unsigned long ip)
{
	struct bpf_ksym *ksym;
	unsigned long offset;

	guard(rcu)();

	ksym = bpf_ksym_find(ip);
	if (!ksym || !ksym->fp_start || !ksym->fp_end)
		return false;

	offset = ip - ksym->start;

	return offset >= ksym->fp_start && offset < ksym->fp_end && offset != ksym->fp_ret;
}

const struct exception_table_entry *search_bpf_extables(unsigned long addr)
{
	const struct exception_table_entry *e = NULL;
	struct bpf_prog *prog;

	rcu_read_lock();
	prog = bpf_prog_ksym_find(addr);
	if (!prog)
		goto out;
	if (!prog->aux->num_exentries)
		goto out;

	e = search_extable(prog->aux->extable, prog->aux->num_exentries, addr);
out:
	rcu_read_unlock();
	return e;
}

int bpf_get_kallsym(struct bpf_kallsym_cursor *cursor, loff_t pos,
		    bool first, unsigned long *value, char *type, char *sym)
{
	struct latch_tree_node *node;
	unsigned long addr = 0;
	struct bpf_ksym *ksym;
	int ret = -ERANGE;

	if (!bpf_jit_kallsyms_enabled())
		return ret;

	/* Start at zero for the first position, otherwise resume the walk. */
	if (first)
		goto lookup_ready;

	addr = cursor->addr;
	switch (pos - cursor->pos) {
	case 0: /* Retry the saved address. */
		break;
	case 1: /* Select a start address strictly after the saved one. */
		/* Wraparound impossible, BPF JIT symbols always < ULONG_MAX. */
		addr++;
		break;
	default:
		return -ERANGE;
	}

lookup_ready:
	rcu_read_lock();
	node = latch_tree_find_ge((void *)addr, &bpf_tree, &bpf_tree_start_ops);
	if (node) {
		ksym = container_of(node, struct bpf_ksym, tnode);
		strscpy(sym, ksym->name, KSYM_NAME_LEN);
		cursor->pos = pos;
		cursor->addr = ksym->start;
		*value = cursor->addr;
		*type  = BPF_SYM_ELF_TYPE;
		ret = 0;
	}
	rcu_read_unlock();

	return ret;
}

int bpf_kallsyms_query_name(unsigned int *symnum,
			    const struct kallsyms_name_query *q,
			    unsigned long *value, char *sym)
{
	struct bpf_ksym *ksym;
	unsigned int it = 0;

	if (!bpf_jit_kallsyms_enabled())
		return -ENOENT;

	guard(rcu)();
	list_for_each_entry_rcu(ksym, &bpf_kallsyms, lnode) {
		if (it < *symnum || strncmp(ksym->name, q->name, q->cmp_len)) {
			it++;
			continue;
		}

		strscpy(sym, ksym->name, KSYM_NAME_LEN);
		*value = ksym->start;
		*symnum = it;
		return 0;
	}
	return -ENOENT;
}

int bpf_jit_add_poke_descriptor(struct bpf_prog *prog,
				struct bpf_jit_poke_descriptor *poke)
{
	struct bpf_jit_poke_descriptor *tab = prog->aux->poke_tab;
	static const u32 poke_tab_max = 1024;
	u32 slot = prog->aux->size_poke_tab;
	u32 size = slot + 1;

	if (size > poke_tab_max)
		return -ENOSPC;
	if (poke->tailcall_target || poke->tailcall_target_stable ||
	    poke->tailcall_bypass || poke->adj_off || poke->bypass_addr)
		return -EINVAL;

	switch (poke->reason) {
	case BPF_POKE_REASON_TAIL_CALL:
		if (!poke->tail_call.map)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	tab = krealloc_array(tab, size, sizeof(*poke), GFP_KERNEL);
	if (!tab)
		return -ENOMEM;

	memcpy(&tab[slot], poke, sizeof(*poke));
	prog->aux->size_poke_tab = size;
	prog->aux->poke_tab = tab;

	return slot;
}

/*
 * BPF program pack allocator.
 *
 * Most BPF programs are pretty small. Allocating a hole page for each
 * program is sometime a waste. Many small bpf program also adds pressure
 * to instruction TLB. To solve this issue, we introduce a BPF program pack
 * allocator. The prog_pack allocator uses HPAGE_PMD_SIZE page (2MB on x86)
 * to host BPF programs.
 */
#define BPF_PROG_CHUNK_SHIFT	6
#define BPF_PROG_CHUNK_SIZE	(1 << BPF_PROG_CHUNK_SHIFT)
#define BPF_PROG_CHUNK_MASK	(~(BPF_PROG_CHUNK_SIZE - 1))

struct bpf_prog_pack {
	struct list_head list;
	void *ptr;
	bool unpriv_cbpf; /* Pack used for unprivileged cBPF only */
	/* Chunks that were in use since the last predictor flush */
	unsigned long *dirty_map;
	unsigned long bitmap[];
};

void bpf_jit_fill_hole_with_zero(void *area, unsigned int size)
{
	memset(area, 0, size);
}

DEFINE_STATIC_CALL_NULL(bpf_arch_pred_flush, bpf_arch_pred_flush);

/*
 * Enabled once bpf_arch_pred_flush points at a real flush routine. Lets the
 * pack allocator test "is a predictor flush wired up at all" with a cheap
 * static branch instead of repeatedly querying the static call target.
 */
DEFINE_STATIC_KEY_FALSE(bpf_pred_flush_enabled);

/* This CPU may have predictions into unprivileged cBPF packs */
DEFINE_PER_CPU(bool, bpf_pred_dirty);

#define BPF_PROG_SIZE_TO_NBITS(size)	(round_up(size, BPF_PROG_CHUNK_SIZE) / BPF_PROG_CHUNK_SIZE)

static DEFINE_MUTEX(pack_mutex);
static LIST_HEAD(pack_list);
/* Never freed, since a new cBPF pack interrupts all CPUs; for systems with nohz_full= CPUs */
static struct bpf_prog_pack *first_cbpf_pack;

/*
 * Held by the readers of dirty_map. The map is cleaned before the flush,
 * so they have to wait until the flush is done. Nests outside of pack_mutex.
 */
static DEFINE_MUTEX(pack_flush_mutex);

/* PMD_SIZE is not available in some special config, e.g. ARCH=arm with
 * CONFIG_MMU=n. Use PAGE_SIZE in these cases.
 */
#ifdef PMD_SIZE
/* PMD_SIZE is really big for some archs. It doesn't make sense to
 * reserve too much memory in one allocation. Hardcode BPF_PROG_PACK_SIZE to
 * 2MiB * num_possible_nodes(). On most architectures PMD_SIZE will be
 * greater than or equal to 2MB.
 */
#define BPF_PROG_PACK_SIZE (SZ_2M * num_possible_nodes())
#else
#define BPF_PROG_PACK_SIZE PAGE_SIZE
#endif

#define BPF_PROG_CHUNK_COUNT (BPF_PROG_PACK_SIZE / BPF_PROG_CHUNK_SIZE)

static bool bpf_jit_mem_is_rox(void)
{
	return execmem_is_rox(EXECMEM_BPF);
}

static struct bpf_prog_pack *alloc_new_pack(bpf_jit_fill_hole_t bpf_fill_ill_insns)
{
	struct bpf_prog_pack *pack;
	int err;

	pack = kzalloc_flex(*pack, bitmap, 2 * BITS_TO_LONGS(BPF_PROG_CHUNK_COUNT));
	if (!pack)
		return NULL;
	pack->dirty_map = pack->bitmap + BITS_TO_LONGS(BPF_PROG_CHUNK_COUNT);
	pack->ptr = bpf_jit_alloc_exec(BPF_PROG_PACK_SIZE);
	if (!pack->ptr)
		goto out;
	bitmap_zero(pack->bitmap, BPF_PROG_PACK_SIZE / BPF_PROG_CHUNK_SIZE);
	bitmap_fill(pack->dirty_map, BPF_PROG_CHUNK_COUNT);

	if (!bpf_jit_mem_is_rox()) {
		bpf_fill_ill_insns(pack->ptr, BPF_PROG_PACK_SIZE);
		set_vm_flush_reset_perms(pack->ptr);
		err = set_memory_rox((unsigned long)pack->ptr,
				     BPF_PROG_PACK_SIZE / PAGE_SIZE);
		if (err)
			goto out;
	}
	list_add_tail(&pack->list, &pack_list);
	return pack;

out:
	bpf_jit_free_exec(pack->ptr);
	kfree(pack);
	return NULL;
}

void *bpf_prog_pack_alloc(u32 size, bpf_jit_fill_hole_t bpf_fill_ill_insns, bool was_classic)
{
	bool unpriv_cbpf;
	unsigned int nbits = BPF_PROG_SIZE_TO_NBITS(size);
	struct bpf_prog_pack *pack, *p;
	bool flush = false;
	unsigned long pos;
	void *ptr = NULL;
	int cpu;

	/* Flush only for unprivileged cBPF as it may contain a crafted gadget */
	unpriv_cbpf = was_classic && static_branch_unlikely(&bpf_pred_flush_enabled) &&
		      !capable_noaudit(CAP_SYS_ADMIN);
	if (unpriv_cbpf)
		mutex_lock(&pack_flush_mutex);

	mutex_lock(&pack_mutex);
	if (size > BPF_PROG_PACK_SIZE) {
		/*
		 * Allocations larger than a pack get their own pages, and
		 * predictors are not flushed for such allocation. This is only
		 * safe because cBPF programs (the unprivileged attack surface)
		 * are bounded well below a pack size.
		 */
		if (unpriv_cbpf)
			pr_warn_once("BPF: Predictors not flushed for allocations greater than BPF_PROG_PACK_SIZE\n");
		size = round_up(size, PAGE_SIZE);
		ptr = bpf_jit_alloc_exec(size);
		if (ptr && !bpf_jit_mem_is_rox()) {
			int err;

			bpf_fill_ill_insns(ptr, size);
			set_vm_flush_reset_perms(ptr);
			err = set_memory_rox((unsigned long)ptr,
					     size / PAGE_SIZE);
			if (err) {
				bpf_jit_free_exec(ptr);
				ptr = NULL;
			}
		}
		goto out;
	}

	if (unpriv_cbpf) {
		/* Prefer a clean area over a flush */
		list_for_each_entry(pack, &pack_list, list) {
			if (!pack->unpriv_cbpf)
				continue;
			pos = bitmap_find_next_zero_area(pack->dirty_map, BPF_PROG_CHUNK_COUNT, 0,
							 nbits, 0);
			if (pos < BPF_PROG_CHUNK_COUNT)
				goto found_clean_area;
		}
	}

	list_for_each_entry(pack, &pack_list, list) {
		if (pack->unpriv_cbpf != unpriv_cbpf)
			continue;
		pos = bitmap_find_next_zero_area(pack->bitmap, BPF_PROG_CHUNK_COUNT, 0, nbits, 0);
		if (pos < BPF_PROG_CHUNK_COUNT)
			goto found_free_area;
	}

	pack = alloc_new_pack(bpf_fill_ill_insns);
	if (!pack)
		goto out;

	pos = 0;
	if (unpriv_cbpf) {
		pack->unpriv_cbpf = true;
		if (housekeeping_enabled(HK_TYPE_KERNEL_NOISE) && !first_cbpf_pack)
			first_cbpf_pack = pack;
		/* Any CPU could have run eBPF or a module at these addresses */
		for_each_possible_cpu(cpu)
			WRITE_ONCE(per_cpu(bpf_pred_dirty, cpu), true);
	}

found_free_area:
	if (unpriv_cbpf) {
		/*
		 * The flush below covers all chunks that are free now. Chunks in
		 * use stay dirty, the rest become clean.
		 */
		list_for_each_entry(p, &pack_list, list)
			bitmap_copy(p->dirty_map, p->bitmap, BPF_PROG_CHUNK_COUNT);
		flush = true;
	}

found_clean_area:
	bitmap_set(pack->dirty_map, pos, nbits);
	bitmap_set(pack->bitmap, pos, nbits);
	ptr = (void *)(pack->ptr) + (pos << BPF_PROG_CHUNK_SHIFT);

out:
	mutex_unlock(&pack_mutex);

	if (flush)
		static_call_cond(bpf_arch_pred_flush)();

	if (unpriv_cbpf)
		mutex_unlock(&pack_flush_mutex);

	return ptr;
}

void bpf_prog_pack_free(void *ptr, u32 size)
{
	struct bpf_prog_pack *pack = NULL, *tmp;
	unsigned int nbits;
	unsigned long pos;

	if (size > BPF_PROG_PACK_SIZE) {
		bpf_jit_free_exec(ptr);
		return;
	}

	/* The caller owns the chunks until bitmap_clear() */
	WARN_ONCE(bpf_arch_text_invalidate(ptr, size),
		  "bpf_prog_pack bug: missing bpf_arch_text_invalidate?\n");

	mutex_lock(&pack_mutex);
	list_for_each_entry(tmp, &pack_list, list) {
		if (ptr >= tmp->ptr && (tmp->ptr + BPF_PROG_PACK_SIZE) > ptr) {
			pack = tmp;
			break;
		}
	}

	if (WARN_ONCE(!pack, "bpf_prog_pack bug\n"))
		goto out;

	nbits = BPF_PROG_SIZE_TO_NBITS(size);
	pos = ((unsigned long)ptr - (unsigned long)pack->ptr) >> BPF_PROG_CHUNK_SHIFT;

	bitmap_clear(pack->bitmap, pos, nbits);

	if (pack != first_cbpf_pack &&
	    bitmap_find_next_zero_area(pack->bitmap, BPF_PROG_CHUNK_COUNT, 0,
				       BPF_PROG_CHUNK_COUNT, 0) == 0) {
		list_del(&pack->list);
		bpf_jit_free_exec(pack->ptr);
		kfree(pack);
	}
out:
	mutex_unlock(&pack_mutex);
}

static atomic_long_t bpf_jit_current;

/* Can be overridden by an arch's JIT compiler if it has a custom,
 * dedicated BPF backend memory area, or if neither of the two
 * below apply.
 */
u64 __weak bpf_jit_alloc_exec_limit(void)
{
#if defined(MODULES_VADDR)
	return MODULES_END - MODULES_VADDR;
#else
	return VMALLOC_END - VMALLOC_START;
#endif
}

static int __init bpf_jit_charge_init(void)
{
	/* Only used as heuristic here to derive limit. */
	bpf_jit_limit_max = bpf_jit_alloc_exec_limit();
	bpf_jit_limit = min_t(u64, round_up(bpf_jit_limit_max >> 1,
					    PAGE_SIZE), LONG_MAX);
	return 0;
}
pure_initcall(bpf_jit_charge_init);

int bpf_jit_charge_modmem(u32 size)
{
	if (atomic_long_add_return(size, &bpf_jit_current) > READ_ONCE(bpf_jit_limit)) {
		if (!bpf_capable()) {
			atomic_long_sub(size, &bpf_jit_current);
			return -EPERM;
		}
	}

	return 0;
}

void bpf_jit_uncharge_modmem(u32 size)
{
	atomic_long_sub(size, &bpf_jit_current);
}

void *bpf_jit_alloc_exec(unsigned long size)
{
	return execmem_alloc(EXECMEM_BPF, size);
}

void bpf_jit_free_exec(void *addr)
{
	execmem_free(addr);
}

struct bpf_binary_header *
bpf_jit_binary_alloc(unsigned int proglen, u8 **image_ptr,
		     unsigned int alignment,
		     bpf_jit_fill_hole_t bpf_fill_ill_insns)
{
	struct bpf_binary_header *hdr;
	u32 size, hole, start;

	WARN_ON_ONCE(!is_power_of_2(alignment) ||
		     alignment > BPF_IMAGE_ALIGNMENT);

	/* Most of BPF filters are really small, but if some of them
	 * fill a page, allow at least 128 extra bytes to insert a
	 * random section of illegal instructions.
	 */
	size = round_up(proglen + sizeof(*hdr) + 128, PAGE_SIZE);

	if (bpf_jit_charge_modmem(size))
		return NULL;
	hdr = bpf_jit_alloc_exec(size);
	if (!hdr) {
		bpf_jit_uncharge_modmem(size);
		return NULL;
	}

	/* Fill space with illegal/arch-dep instructions. */
	bpf_fill_ill_insns(hdr, size);

	hdr->size = size;
	hole = min_t(unsigned int, size - (proglen + sizeof(*hdr)),
		     PAGE_SIZE - sizeof(*hdr));
	start = get_random_u32_below(hole) & ~(alignment - 1);

	/* Leave a random number of instructions before BPF code. */
	*image_ptr = &hdr->image[start];

	return hdr;
}

void bpf_jit_binary_free(struct bpf_binary_header *hdr)
{
	u32 size = hdr->size;

	bpf_jit_free_exec(hdr);
	bpf_jit_uncharge_modmem(size);
}

/* Allocate jit binary from bpf_prog_pack allocator.
 * Since the allocated memory is RO+X, the JIT engine cannot write directly
 * to the memory. To solve this problem, a RW buffer is also allocated at
 * as the same time. The JIT engine should calculate offsets based on the
 * RO memory address, but write JITed program to the RW buffer. Once the
 * JIT engine finishes, it calls bpf_jit_binary_pack_finalize, which copies
 * the JITed program to the RO memory.
 */
struct bpf_binary_header *
bpf_jit_binary_pack_alloc(unsigned int proglen, u8 **image_ptr,
			  unsigned int alignment,
			  struct bpf_binary_header **rw_header,
			  u8 **rw_image,
			  bpf_jit_fill_hole_t bpf_fill_ill_insns,
			  bool was_classic)
{
	struct bpf_binary_header *ro_header;
	u32 size, hole, start;

	WARN_ON_ONCE(!is_power_of_2(alignment) ||
		     alignment > BPF_IMAGE_ALIGNMENT);

	/* add 16 bytes for a random section of illegal instructions */
	size = round_up(proglen + sizeof(*ro_header) + 16, BPF_PROG_CHUNK_SIZE);

	if (bpf_jit_charge_modmem(size))
		return NULL;
	ro_header = bpf_prog_pack_alloc(size, bpf_fill_ill_insns, was_classic);
	if (!ro_header) {
		bpf_jit_uncharge_modmem(size);
		return NULL;
	}

	*rw_header = kvmalloc(size, GFP_KERNEL);
	if (!*rw_header) {
		bpf_prog_pack_free(ro_header, size);
		bpf_jit_uncharge_modmem(size);
		return NULL;
	}

	/* Fill space with illegal/arch-dep instructions. */
	bpf_fill_ill_insns(*rw_header, size);
	(*rw_header)->size = size;

	hole = min_t(unsigned int, size - (proglen + sizeof(*ro_header)),
		     BPF_PROG_CHUNK_SIZE - sizeof(*ro_header));
	start = get_random_u32_below(hole) & ~(alignment - 1);

	*image_ptr = &ro_header->image[start];
	*rw_image = &(*rw_header)->image[start];

	return ro_header;
}

/* Copy JITed text from rw_header to its final location, the ro_header. */
int bpf_jit_binary_pack_finalize(struct bpf_binary_header *ro_header,
				 struct bpf_binary_header *rw_header)
{
	void *ptr;

	ptr = bpf_arch_text_copy(ro_header, rw_header, rw_header->size);

	kvfree(rw_header);

	if (IS_ERR(ptr)) {
		bpf_prog_pack_free(ro_header, ro_header->size);
		return PTR_ERR(ptr);
	}
	return 0;
}

/* bpf_jit_binary_pack_free is called in two different scenarios:
 *   1) when the program is freed after;
 *   2) when the JIT engine fails (before bpf_jit_binary_pack_finalize).
 * For case 2), we need to free both the RO memory and the RW buffer.
 *
 * bpf_jit_binary_pack_free requires proper ro_header->size. However,
 * bpf_jit_binary_pack_alloc does not set it. Therefore, ro_header->size
 * must be set with either bpf_jit_binary_pack_finalize (normal path) or
 * bpf_arch_text_copy (when jit fails).
 */
void bpf_jit_binary_pack_free(struct bpf_binary_header *ro_header,
			      struct bpf_binary_header *rw_header)
{
	u32 size = ro_header->size;

	bpf_prog_pack_free(ro_header, size);
	kvfree(rw_header);
	bpf_jit_uncharge_modmem(size);
}

struct bpf_binary_header *
bpf_jit_binary_pack_hdr(const struct bpf_prog *fp)
{
	unsigned long real_start = (unsigned long)fp->bpf_func;
	unsigned long addr;

	addr = real_start & BPF_PROG_CHUNK_MASK;
	return (void *)addr;
}

static inline struct bpf_binary_header *
bpf_jit_binary_hdr(const struct bpf_prog *fp)
{
	unsigned long real_start = (unsigned long)fp->bpf_func;
	unsigned long addr;

	addr = real_start & PAGE_MASK;
	return (void *)addr;
}

/* This symbol is only overridden by archs that have different
 * requirements than the usual eBPF JITs, f.e. when they only
 * implement cBPF JIT, do not set images read-only, etc.
 */
void __weak bpf_jit_free(struct bpf_prog *fp)
{
	if (fp->jited) {
		struct bpf_binary_header *hdr = bpf_jit_binary_hdr(fp);

		bpf_jit_binary_free(hdr);
		WARN_ON_ONCE(!bpf_prog_kallsyms_verify_off(fp));
	}

	bpf_prog_unlock_free(fp);
}

int bpf_jit_get_func_addr(const struct bpf_prog *prog,
			  const struct bpf_insn *insn, bool extra_pass,
			  u64 *func_addr, bool *func_addr_fixed)
{
	s32 imm = insn->imm;
	u8 *addr;
	int err;

	*func_addr_fixed = insn->src_reg != BPF_PSEUDO_CALL;
	if (!*func_addr_fixed) {
		/* Place-holder address till the last pass has collected
		 * all addresses for JITed subprograms in which case we
		 * can pick them up from prog->aux.
		 */
		if (!extra_pass)
			addr = NULL;
		else if (prog->aux->func &&
			 imm >= 0 && imm < prog->aux->func_cnt)
			addr = (u8 *)prog->aux->func[imm]->bpf_func;
		else
			return -EINVAL;
	} else if (insn->src_reg == BPF_PSEUDO_KFUNC_CALL &&
		   bpf_jit_supports_far_kfunc_call()) {
		err = bpf_get_kfunc_addr(prog, insn->imm, insn->off, &addr);
		if (err)
			return err;
	} else {
		/* Address of a BPF helper call. Since part of the core
		 * kernel, it's always at a fixed location. __bpf_call_base
		 * and the helper with imm relative to it are both in core
		 * kernel.
		 */
		addr = (u8 *)__bpf_call_base + imm;
	}

	*func_addr = (unsigned long)addr;
	return 0;
}

const char *bpf_jit_get_prog_name(struct bpf_prog *prog)
{
	if (prog->aux->ksym.prog)
		return prog->aux->ksym.name;
	return prog->aux->name;
}

static int bpf_jit_blind_insn(const struct bpf_insn *from,
			      const struct bpf_insn *aux,
			      struct bpf_insn *to_buff,
			      bool emit_zext)
{
	struct bpf_insn *to = to_buff;
	u32 imm_rnd = get_random_u32();

	BUILD_BUG_ON(BPF_REG_PARAMS + 3 != MAX_BPF_JIT_REG);
	BUILD_BUG_ON(BPF_REG_ARENA_SP + 2 != MAX_BPF_JIT_REG);
	BUILD_BUG_ON(BPF_REG_AX + 1 != MAX_BPF_JIT_REG);

	/* Constraints on AX register:
	 *
	 * AX register is inaccessible from user space. It is mapped in
	 * all JITs, and used here for constant blinding rewrites. It is
	 * typically "stateless" meaning its contents are only valid within
	 * the executed instruction, but not across several instructions.
	 * There are a few exceptions however which are further detailed
	 * below.
	 *
	 * Constant blinding is only used by JITs, not in the interpreter.
	 * The interpreter uses AX in some occasions as a local temporary
	 * register e.g. in DIV or MOD instructions.
	 *
	 * In restricted circumstances, the verifier can also use the AX
	 * register for rewrites as long as they do not interfere with
	 * the above cases!
	 */
	if (from->dst_reg == BPF_REG_AX || from->src_reg == BPF_REG_AX)
		goto out;

	if (from->imm == 0 &&
	    (from->code == (BPF_ALU   | BPF_MOV | BPF_K) ||
	     from->code == (BPF_ALU64 | BPF_MOV | BPF_K))) {
		*to++ = BPF_ALU64_REG(BPF_XOR, from->dst_reg, from->dst_reg);
		goto out;
	}

	switch (from->code) {
	case BPF_ALU | BPF_ADD | BPF_K:
	case BPF_ALU | BPF_SUB | BPF_K:
	case BPF_ALU | BPF_AND | BPF_K:
	case BPF_ALU | BPF_OR  | BPF_K:
	case BPF_ALU | BPF_XOR | BPF_K:
	case BPF_ALU | BPF_MUL | BPF_K:
	case BPF_ALU | BPF_MOV | BPF_K:
	case BPF_ALU | BPF_DIV | BPF_K:
	case BPF_ALU | BPF_MOD | BPF_K:
		*to++ = BPF_ALU32_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ from->imm);
		*to++ = BPF_ALU32_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_ALU32_REG_OFF(from->code, from->dst_reg, BPF_REG_AX, from->off);
		break;

	case BPF_ALU64 | BPF_ADD | BPF_K:
	case BPF_ALU64 | BPF_SUB | BPF_K:
	case BPF_ALU64 | BPF_AND | BPF_K:
	case BPF_ALU64 | BPF_OR  | BPF_K:
	case BPF_ALU64 | BPF_XOR | BPF_K:
	case BPF_ALU64 | BPF_MUL | BPF_K:
	case BPF_ALU64 | BPF_MOV | BPF_K:
	case BPF_ALU64 | BPF_DIV | BPF_K:
	case BPF_ALU64 | BPF_MOD | BPF_K:
		*to++ = BPF_ALU64_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ from->imm);
		*to++ = BPF_ALU64_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_ALU64_REG_OFF(from->code, from->dst_reg, BPF_REG_AX, from->off);
		break;

	case BPF_JMP | BPF_JEQ  | BPF_K:
	case BPF_JMP | BPF_JNE  | BPF_K:
	case BPF_JMP | BPF_JGT  | BPF_K:
	case BPF_JMP | BPF_JLT  | BPF_K:
	case BPF_JMP | BPF_JGE  | BPF_K:
	case BPF_JMP | BPF_JLE  | BPF_K:
	case BPF_JMP | BPF_JSGT | BPF_K:
	case BPF_JMP | BPF_JSLT | BPF_K:
	case BPF_JMP | BPF_JSGE | BPF_K:
	case BPF_JMP | BPF_JSLE | BPF_K:
	case BPF_JMP | BPF_JSET | BPF_K:
		*to++ = BPF_ALU64_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ from->imm);
		*to++ = BPF_ALU64_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_JMP_REG(from->code, from->dst_reg, BPF_REG_AX, from->off);
		break;

	case BPF_JMP32 | BPF_JEQ  | BPF_K:
	case BPF_JMP32 | BPF_JNE  | BPF_K:
	case BPF_JMP32 | BPF_JGT  | BPF_K:
	case BPF_JMP32 | BPF_JLT  | BPF_K:
	case BPF_JMP32 | BPF_JGE  | BPF_K:
	case BPF_JMP32 | BPF_JLE  | BPF_K:
	case BPF_JMP32 | BPF_JSGT | BPF_K:
	case BPF_JMP32 | BPF_JSLT | BPF_K:
	case BPF_JMP32 | BPF_JSGE | BPF_K:
	case BPF_JMP32 | BPF_JSLE | BPF_K:
	case BPF_JMP32 | BPF_JSET | BPF_K:
		*to++ = BPF_ALU32_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ from->imm);
		*to++ = BPF_ALU32_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_JMP32_REG(from->code, from->dst_reg, BPF_REG_AX, from->off);
		break;

	case BPF_LD | BPF_IMM | BPF_DW:
		*to++ = BPF_ALU64_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ aux[1].imm);
		*to++ = BPF_ALU64_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_ALU64_IMM(BPF_LSH, BPF_REG_AX, 32);
		*to++ = BPF_ALU64_REG(BPF_MOV, aux[0].dst_reg, BPF_REG_AX);
		break;
	case 0: /* Part 2 of BPF_LD | BPF_IMM | BPF_DW. */
		*to++ = BPF_ALU32_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ aux[0].imm);
		*to++ = BPF_ALU32_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		if (emit_zext)
			*to++ = BPF_ZEXT_REG(BPF_REG_AX);
		*to++ = BPF_ALU64_REG(BPF_OR,  aux[0].dst_reg, BPF_REG_AX);
		break;

	case BPF_ST | BPF_MEM | BPF_DW:
	case BPF_ST | BPF_MEM | BPF_W:
	case BPF_ST | BPF_MEM | BPF_H:
	case BPF_ST | BPF_MEM | BPF_B:
		*to++ = BPF_ALU64_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^ from->imm);
		*to++ = BPF_ALU64_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		*to++ = BPF_STX_MEM(from->code, from->dst_reg, BPF_REG_AX, from->off);
		break;

	case BPF_ST | BPF_PROBE_MEM32 | BPF_DW:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_W:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_H:
	case BPF_ST | BPF_PROBE_MEM32 | BPF_B:
		*to++ = BPF_ALU64_IMM(BPF_MOV, BPF_REG_AX, imm_rnd ^
				      from->imm);
		*to++ = BPF_ALU64_IMM(BPF_XOR, BPF_REG_AX, imm_rnd);
		/*
		 * Cannot use BPF_STX_MEM() macro here as it
		 * hardcodes BPF_MEM mode, losing PROBE_MEM32
		 * and breaking arena addressing in the JIT.
		 */
		*to++ = (struct bpf_insn) {
			.code  = BPF_STX | BPF_PROBE_MEM32 |
				 BPF_SIZE(from->code),
			.dst_reg = from->dst_reg,
			.src_reg = BPF_REG_AX,
			.off   = from->off,
		};
		break;
	}
out:
	return to - to_buff;
}

static struct bpf_prog *bpf_prog_clone_create(struct bpf_prog *fp_other,
					      gfp_t gfp_extra_flags)
{
	gfp_t gfp_flags = GFP_KERNEL | __GFP_ZERO | gfp_extra_flags;
	struct bpf_prog *fp;

	fp = __vmalloc(fp_other->pages * PAGE_SIZE, gfp_flags);
	if (fp != NULL) {
		/* aux->prog still points to the fp_other one, so
		 * when promoting the clone to the real program,
		 * this still needs to be adapted.
		 */
		memcpy(fp, fp_other, fp_other->pages * PAGE_SIZE);
	}

	return fp;
}

static void bpf_prog_clone_free(struct bpf_prog *fp)
{
	/* aux was stolen by the other clone, so we cannot free
	 * it from this path! It will be freed eventually by the
	 * other program on release.
	 *
	 * At this point, we don't need a deferred release since
	 * clone is guaranteed to not be locked.
	 */
	fp->aux = NULL;
	fp->stats = NULL;
	__bpf_prog_free(fp);
}

void bpf_jit_prog_release_other(struct bpf_prog *fp, struct bpf_prog *fp_other)
{
	struct bpf_prog_aux *aux = fp->aux;
	u32 i;

	/* The line info moved with the blinded insns, move it back. */
	if (aux->linfo_unblinded && !fp->blinded) {
		for (i = 0; i < aux->nr_linfo; i++)
			aux->linfo[i].insn_off = aux->linfo_unblinded[i];
	}
	kvfree(aux->linfo_unblinded);
	aux->linfo_unblinded = NULL;

	/* We have to repoint aux->prog to self, as we don't
	 * know whether fp here is the clone or the original.
	 */
	fp->aux->prog = fp;
	bpf_prog_dev_bound_moved(fp);
	bpf_prog_clone_free(fp_other);
}

/*
 * Apply the patches queued for 'prog' without a verifier env, which can't
 * remove insns. Return the patched program, which may have moved.
 */
static struct bpf_prog *bpf_patch_list_apply(struct bpf_prog *prog, struct bpf_patch_list *pl)
{
	struct bpf_patch_image img;
	struct bpf_prog *new;
	int err;

	if (!pl->cnt)
		return prog;

	err = bpf_patch_list_build(pl, prog, &img);
	if (!err && WARN_ON_ONCE(img.del))
		err = -EINVAL;
	if (!err) {
		new = bpf_prog_realloc(prog, bpf_prog_size(img.new_cnt), GFP_USER);
		if (new) {
			prog = new;
			bpf_patch_image_install(prog, &img);
		} else {
			err = -ENOMEM;
		}
	}

	bpf_patch_image_free(&img);
	bpf_patch_list_release(pl);
	return err ? ERR_PTR(err) : prog;
}

/*
 * Now this function is used only to blind the main prog and must be invoked only when
 * bpf_prog_need_blind() returns true.
 */
struct bpf_prog *bpf_jit_blind_constants(struct bpf_verifier_env *env, struct bpf_prog *prog)
{
	struct bpf_insn insn_buff[16], aux[2], *last;
	u32 *linfo_unblinded = NULL, nr_linfo;
	struct bpf_patch_list pl = {};
	struct bpf_prog *clone, *tmp;
	struct bpf_insn *insn;
	int i, insn_cnt, rewritten, err = 0;

	if (WARN_ON_ONCE(env && env->prog != prog))
		return ERR_PTR(-EINVAL);

	/* keep where the line info is, for a fallback to 'prog' */
	nr_linfo = prog->aux->nr_linfo;
	if (nr_linfo) {
		linfo_unblinded = kvmalloc_array(nr_linfo, sizeof(*linfo_unblinded),
						 GFP_USER);
		if (!linfo_unblinded)
			return ERR_PTR(-ENOMEM);
		for (i = 0; i < nr_linfo; i++)
			linfo_unblinded[i] = prog->aux->linfo[i].insn_off;
	}

	clone = bpf_prog_clone_create(prog, GFP_USER);
	if (!clone) {
		kvfree(linfo_unblinded);
		return ERR_PTR(-ENOMEM);
	}

	/* make sure the patches go to the clone */
	if (env)
		env->prog = clone;

	insn_cnt = clone->len;
	insn = clone->insnsi;

	for (i = 0; i < insn_cnt; i++, insn++) {
		if (bpf_pseudo_func(insn)) {
			/* ld_imm64 with an address of bpf subprog is not
			 * a user controlled constant. Don't randomize it,
			 * since it will conflict with jit_subprogs() logic.
			 */
			insn++;
			i++;
			continue;
		}

		/* We temporarily need to hold the original ld64 insn
		 * so that we can still access the first part in the
		 * second blinding run.
		 */
		if (insn[0].code == (BPF_LD | BPF_IMM | BPF_DW) &&
		    insn[1].code == 0)
			memcpy(aux, insn, sizeof(aux));

		rewritten = bpf_jit_blind_insn(insn, aux, insn_buff,
						clone->aux->verifier_zext);
		if (!rewritten)
			continue;

		last = env ? bpf_patch_list_add(env, i, insn_buff, rewritten) :
			     __bpf_patch_list_add(&pl, clone, i, insn_buff, rewritten);
		if (IS_ERR(last)) {
			err = PTR_ERR(last);
			break;
		}
	}

	if (!err && env) {
		err = bpf_patch_list_commit(env);
		tmp = env->prog;
	} else if (!err) {
		tmp = bpf_patch_list_apply(clone, &pl);
		err = PTR_ERR_OR_ZERO(tmp);
	}

	if (err) {
		if (env) {
			bpf_patch_list_free(env);
			/* restore the original prog */
			env->prog = prog;
		}
		bpf_patch_list_release(&pl);
		/*
		 * The clone is reallocated when nothing else can fail, so
		 * 'clone' is still valid.
		 */
		bpf_jit_prog_release_other(prog, clone);
		kvfree(linfo_unblinded);
		if (env && fatal_signal_pending(current))
			return ERR_PTR(-EINTR);
		return ERR_PTR(err);
	}

	tmp->aux->linfo_unblinded = linfo_unblinded;
	tmp->blinded = 1;
	return tmp;
}

bool bpf_insn_is_indirect_target(const struct bpf_verifier_env *env, const struct bpf_prog *prog,
				 int insn_idx)
{
	if (!env)
		return false;
	insn_idx += prog->aux->subprog_start;
	return env->insn_aux_data[insn_idx].indirect_target;
}

/* Does a fault in the access to arena at @insn_idx of @prog lead to bpf_prog_fault_pad()? */
bool bpf_insn_fault_unwinds(const struct bpf_verifier_env *env, const struct bpf_prog *prog,
			    int insn_idx)
{
	if (!env)
		return false;
	insn_idx += prog->aux->subprog_start;
	return env->insn_aux_data[insn_idx].fault_unwinds;
}

bool bpf_insn_maybe_misaligned(const struct bpf_verifier_env *env, const struct bpf_prog *prog,
			       int insn_idx)
{
	/* sanitize_dead_code() can replace a marked insn with a jump */
	if (!env || BPF_CLASS(prog->insnsi[insn_idx].code) != BPF_STX)
		return false;
	insn_idx += prog->aux->subprog_start;
	return env->insn_aux_data[insn_idx].maybe_misaligned;
}

/* The first insn of the landing pad of @prog that releases nothing, or 0 if it has none */
int bpf_prog_fault_pad(const struct bpf_verifier_env *env, const struct bpf_prog *prog)
{
	u32 pad = env ? env->subprog_info[prog->aux->func_idx].fault_pad : 0;

	return pad ? pad - prog->aux->subprog_start : 0;
}

u16 bpf_out_stack_arg_cnt(const struct bpf_verifier_env *env, const struct bpf_prog *prog)
{
	const struct bpf_subprog_info *sub;

	if (!env)
		return 0;
	sub = &env->subprog_info[prog->aux->func_idx];
	return sub->stack_arg_cnt - bpf_in_stack_arg_cnt(sub);
}

/* The function that has the type of main prog @prog. NULL if all progs have that type. */
void *bpf_prog_cfi_stub(struct bpf_verifier_env *env, const struct bpf_prog *prog)
{
	const struct bpf_prog_aux *aux;

	if (!env || bpf_is_subprog(prog) || !bpf_prog_has_args(env->prog))
		return NULL;
	aux = bpf_subprog_main_prog(env, prog->aux->func_idx)->aux;
	return *(void **)(aux->st_ops->cfi_stubs + aux->attach_st_ops_member_off);
}
#endif /* CONFIG_BPF_JIT */

/* Base function for offset calculation. Needs to go into .text section,
 * therefore keeping it non-static as well; will also be used by JITs
 * anyway later on, so do not let the compiler omit it. This also needs
 * to go into kallsyms for correlation from e.g. bpftool, so naming
 * must not change.
 */
noinline u64 __bpf_call_base(u64 r1, u64 r2, u64 r3, u64 r4, u64 r5)
{
	return 0;
}

/* All UAPI available opcodes. */
#define BPF_INSN_MAP(INSN_2, INSN_3)		\
	/* 32 bit ALU operations. */		\
	/*   Register based. */			\
	INSN_3(ALU, ADD,  X),			\
	INSN_3(ALU, SUB,  X),			\
	INSN_3(ALU, AND,  X),			\
	INSN_3(ALU, OR,   X),			\
	INSN_3(ALU, LSH,  X),			\
	INSN_3(ALU, RSH,  X),			\
	INSN_3(ALU, XOR,  X),			\
	INSN_3(ALU, MUL,  X),			\
	INSN_3(ALU, MOV,  X),			\
	INSN_3(ALU, ARSH, X),			\
	INSN_3(ALU, DIV,  X),			\
	INSN_3(ALU, MOD,  X),			\
	INSN_2(ALU, NEG),			\
	INSN_3(ALU, END, TO_BE),		\
	INSN_3(ALU, END, TO_LE),		\
	/*   Immediate based. */		\
	INSN_3(ALU, ADD,  K),			\
	INSN_3(ALU, SUB,  K),			\
	INSN_3(ALU, AND,  K),			\
	INSN_3(ALU, OR,   K),			\
	INSN_3(ALU, LSH,  K),			\
	INSN_3(ALU, RSH,  K),			\
	INSN_3(ALU, XOR,  K),			\
	INSN_3(ALU, MUL,  K),			\
	INSN_3(ALU, MOV,  K),			\
	INSN_3(ALU, ARSH, K),			\
	INSN_3(ALU, DIV,  K),			\
	INSN_3(ALU, MOD,  K),			\
	/* 64 bit ALU operations. */		\
	/*   Register based. */			\
	INSN_3(ALU64, ADD,  X),			\
	INSN_3(ALU64, SUB,  X),			\
	INSN_3(ALU64, AND,  X),			\
	INSN_3(ALU64, OR,   X),			\
	INSN_3(ALU64, LSH,  X),			\
	INSN_3(ALU64, RSH,  X),			\
	INSN_3(ALU64, XOR,  X),			\
	INSN_3(ALU64, MUL,  X),			\
	INSN_3(ALU64, MOV,  X),			\
	INSN_3(ALU64, ARSH, X),			\
	INSN_3(ALU64, DIV,  X),			\
	INSN_3(ALU64, MOD,  X),			\
	INSN_2(ALU64, NEG),			\
	INSN_3(ALU64, END, TO_LE),		\
	/*   Immediate based. */		\
	INSN_3(ALU64, ADD,  K),			\
	INSN_3(ALU64, SUB,  K),			\
	INSN_3(ALU64, AND,  K),			\
	INSN_3(ALU64, OR,   K),			\
	INSN_3(ALU64, LSH,  K),			\
	INSN_3(ALU64, RSH,  K),			\
	INSN_3(ALU64, XOR,  K),			\
	INSN_3(ALU64, MUL,  K),			\
	INSN_3(ALU64, MOV,  K),			\
	INSN_3(ALU64, ARSH, K),			\
	INSN_3(ALU64, DIV,  K),			\
	INSN_3(ALU64, MOD,  K),			\
	/* Call instruction. */			\
	INSN_2(JMP, CALL),			\
	/* Exit instruction. */			\
	INSN_2(JMP, EXIT),			\
	/* 32-bit Jump instructions. */		\
	/*   Register based. */			\
	INSN_3(JMP32, JEQ,  X),			\
	INSN_3(JMP32, JNE,  X),			\
	INSN_3(JMP32, JGT,  X),			\
	INSN_3(JMP32, JLT,  X),			\
	INSN_3(JMP32, JGE,  X),			\
	INSN_3(JMP32, JLE,  X),			\
	INSN_3(JMP32, JSGT, X),			\
	INSN_3(JMP32, JSLT, X),			\
	INSN_3(JMP32, JSGE, X),			\
	INSN_3(JMP32, JSLE, X),			\
	INSN_3(JMP32, JSET, X),			\
	/*   Immediate based. */		\
	INSN_3(JMP32, JEQ,  K),			\
	INSN_3(JMP32, JNE,  K),			\
	INSN_3(JMP32, JGT,  K),			\
	INSN_3(JMP32, JLT,  K),			\
	INSN_3(JMP32, JGE,  K),			\
	INSN_3(JMP32, JLE,  K),			\
	INSN_3(JMP32, JSGT, K),			\
	INSN_3(JMP32, JSLT, K),			\
	INSN_3(JMP32, JSGE, K),			\
	INSN_3(JMP32, JSLE, K),			\
	INSN_3(JMP32, JSET, K),			\
	/* Jump instructions. */		\
	/*   Register based. */			\
	INSN_3(JMP, JEQ,  X),			\
	INSN_3(JMP, JNE,  X),			\
	INSN_3(JMP, JGT,  X),			\
	INSN_3(JMP, JLT,  X),			\
	INSN_3(JMP, JGE,  X),			\
	INSN_3(JMP, JLE,  X),			\
	INSN_3(JMP, JSGT, X),			\
	INSN_3(JMP, JSLT, X),			\
	INSN_3(JMP, JSGE, X),			\
	INSN_3(JMP, JSLE, X),			\
	INSN_3(JMP, JSET, X),			\
	/*   Immediate based. */		\
	INSN_3(JMP, JEQ,  K),			\
	INSN_3(JMP, JNE,  K),			\
	INSN_3(JMP, JGT,  K),			\
	INSN_3(JMP, JLT,  K),			\
	INSN_3(JMP, JGE,  K),			\
	INSN_3(JMP, JLE,  K),			\
	INSN_3(JMP, JSGT, K),			\
	INSN_3(JMP, JSLT, K),			\
	INSN_3(JMP, JSGE, K),			\
	INSN_3(JMP, JSLE, K),			\
	INSN_3(JMP, JSET, K),			\
	INSN_2(JMP, JA),			\
	INSN_2(JMP32, JA),			\
	/* Atomic operations. */		\
	INSN_3(STX, ATOMIC, B),			\
	INSN_3(STX, ATOMIC, H),			\
	INSN_3(STX, ATOMIC, W),			\
	INSN_3(STX, ATOMIC, DW),		\
	/* Store instructions. */		\
	/*   Register based. */			\
	INSN_3(STX, MEM,  B),			\
	INSN_3(STX, MEM,  H),			\
	INSN_3(STX, MEM,  W),			\
	INSN_3(STX, MEM,  DW),			\
	/*   Immediate based. */		\
	INSN_3(ST, MEM, B),			\
	INSN_3(ST, MEM, H),			\
	INSN_3(ST, MEM, W),			\
	INSN_3(ST, MEM, DW),			\
	/* Load instructions. */		\
	/*   Register based. */			\
	INSN_3(LDX, MEM, B),			\
	INSN_3(LDX, MEM, H),			\
	INSN_3(LDX, MEM, W),			\
	INSN_3(LDX, MEM, DW),			\
	INSN_3(LDX, MEMSX, B),			\
	INSN_3(LDX, MEMSX, H),			\
	INSN_3(LDX, MEMSX, W),			\
	/*   Immediate based. */		\
	INSN_3(LD, IMM, DW)

bool bpf_opcode_in_insntable(u8 code)
{
#define BPF_INSN_2_TBL(x, y)    [BPF_##x | BPF_##y] = true
#define BPF_INSN_3_TBL(x, y, z) [BPF_##x | BPF_##y | BPF_##z] = true
	static const bool public_insntable[256] = {
		[0 ... 255] = false,
		/* Now overwrite non-defaults ... */
		BPF_INSN_MAP(BPF_INSN_2_TBL, BPF_INSN_3_TBL),
		/* UAPI exposed, but rewritten opcodes. cBPF carry-over. */
		[BPF_LD | BPF_ABS | BPF_B] = true,
		[BPF_LD | BPF_ABS | BPF_H] = true,
		[BPF_LD | BPF_ABS | BPF_W] = true,
		[BPF_LD | BPF_IND | BPF_B] = true,
		[BPF_LD | BPF_IND | BPF_H] = true,
		[BPF_LD | BPF_IND | BPF_W] = true,
		[BPF_JMP | BPF_JA | BPF_X] = true,
		[BPF_JMP | BPF_CALL | BPF_X] = true,
		[BPF_JMP | BPF_JCOND] = true,
	};
#undef BPF_INSN_3_TBL
#undef BPF_INSN_2_TBL
	return public_insntable[code];
}

#ifndef CONFIG_BPF_JIT_ALWAYS_ON
/* Absolute value of s32 without undefined behavior for S32_MIN */
static u32 abs_s32(s32 x)
{
	return x >= 0 ? (u32)x : -(u32)x;
}

static u64 (*interpreters_args[])(u64 r1, u64 r2, u64 r3, u64 r4, u64 r5,
				  const struct bpf_insn *insn);

/**
 *	___bpf_prog_run - run eBPF program on a given context
 *	@regs: is the array of MAX_BPF_EXT_REG eBPF pseudo-registers
 *	@insn: is the array of eBPF instructions
 *
 * Decode and execute eBPF instructions.
 *
 * Return: whatever value is in %BPF_R0 at program exit
 */
static u64 ___bpf_prog_run(u64 *regs, const struct bpf_insn *insn)
{
#define BPF_INSN_2_LBL(x, y)    [BPF_##x | BPF_##y] = &&x##_##y
#define BPF_INSN_3_LBL(x, y, z) [BPF_##x | BPF_##y | BPF_##z] = &&x##_##y##_##z
	static const void * const jumptable[256] __annotate_jump_table = {
		[0 ... 255] = &&default_label,
		/* Now overwrite non-defaults ... */
		BPF_INSN_MAP(BPF_INSN_2_LBL, BPF_INSN_3_LBL),
		/* Non-UAPI available opcodes. */
		[BPF_JMP | BPF_CALL_ARGS] = &&JMP_CALL_ARGS,
		[BPF_JMP | BPF_TAIL_CALL] = &&JMP_TAIL_CALL,
		[BPF_ST  | BPF_NOSPEC] = &&ST_NOSPEC,
		[BPF_LDX | BPF_PROBE_MEM | BPF_B] = &&LDX_PROBE_MEM_B,
		[BPF_LDX | BPF_PROBE_MEM | BPF_H] = &&LDX_PROBE_MEM_H,
		[BPF_LDX | BPF_PROBE_MEM | BPF_W] = &&LDX_PROBE_MEM_W,
		[BPF_LDX | BPF_PROBE_MEM | BPF_DW] = &&LDX_PROBE_MEM_DW,
		[BPF_LDX | BPF_PROBE_MEMSX | BPF_B] = &&LDX_PROBE_MEMSX_B,
		[BPF_LDX | BPF_PROBE_MEMSX | BPF_H] = &&LDX_PROBE_MEMSX_H,
		[BPF_LDX | BPF_PROBE_MEMSX | BPF_W] = &&LDX_PROBE_MEMSX_W,
	};
#undef BPF_INSN_3_LBL
#undef BPF_INSN_2_LBL
	u32 tail_call_cnt = 0;

#define CONT	 ({ insn++; goto select_insn; })
#define CONT_JMP ({ insn++; goto select_insn; })

select_insn:
	goto *jumptable[insn->code];

	/* Explicitly mask the register-based shift amounts with 63 or 31
	 * to avoid undefined behavior. Normally this won't affect the
	 * generated code, for example, in case of native 64 bit archs such
	 * as x86-64 or arm64, the compiler is optimizing the AND away for
	 * the interpreter. In case of JITs, each of the JIT backends compiles
	 * the BPF shift operations to machine instructions which produce
	 * implementation-defined results in such a case; the resulting
	 * contents of the register may be arbitrary, but program behaviour
	 * as a whole remains defined. In other words, in case of JIT backends,
	 * the AND must /not/ be added to the emitted LSH/RSH/ARSH translation.
	 */
	/* ALU (shifts) */
#define SHT(OPCODE, OP)					\
	ALU64_##OPCODE##_X:				\
		DST = DST OP (SRC & 63);		\
		CONT;					\
	ALU_##OPCODE##_X:				\
		DST = (u32) DST OP ((u32) SRC & 31);	\
		CONT;					\
	ALU64_##OPCODE##_K:				\
		DST = DST OP IMM;			\
		CONT;					\
	ALU_##OPCODE##_K:				\
		DST = (u32) DST OP (u32) IMM;		\
		CONT;
	/* ALU (rest) */
#define ALU(OPCODE, OP)					\
	ALU64_##OPCODE##_X:				\
		DST = DST OP SRC;			\
		CONT;					\
	ALU_##OPCODE##_X:				\
		DST = (u32) DST OP (u32) SRC;		\
		CONT;					\
	ALU64_##OPCODE##_K:				\
		DST = DST OP IMM;			\
		CONT;					\
	ALU_##OPCODE##_K:				\
		DST = (u32) DST OP (u32) IMM;		\
		CONT;
	ALU(ADD,  +)
	ALU(SUB,  -)
	ALU(AND,  &)
	ALU(OR,   |)
	ALU(XOR,  ^)
	/*
	 * MUL needs explicit handlers because ALU64 insn->off selects
	 * low-half, unsigned high-half, or signed high-half multiplication.
	 */
	ALU64_MUL_X:
		switch (OFF) {
		case 0:
			DST = DST * SRC;
			break;
		case BPF_UHMUL:
			DST = bpf_uhmul64(DST, SRC);
			break;
		case BPF_SHMUL:
			DST = bpf_shmul64((s64)DST, (s64)SRC);
			break;
		default:
			goto default_label;
		}
		CONT;
	ALU_MUL_X:
		DST = (u32) DST * (u32) SRC;
		CONT;
	ALU64_MUL_K:
		switch (OFF) {
		case 0:
			DST = DST * IMM;
			break;
		case BPF_UHMUL:
			DST = bpf_uhmul64(DST, (u64)IMM);
			break;
		case BPF_SHMUL:
			DST = bpf_shmul64((s64)DST, (s32)IMM);
			break;
		default:
			goto default_label;
		}
		CONT;
	ALU_MUL_K:
		DST = (u32) DST * (u32) IMM;
		CONT;
	SHT(LSH, <<)
	SHT(RSH, >>)
#undef SHT
#undef ALU
	ALU_NEG:
		DST = (u32) -DST;
		CONT;
	ALU64_NEG:
		DST = -DST;
		CONT;
	ALU_MOV_X:
		switch (OFF) {
		case 0:
			DST = (u32) SRC;
			break;
		case 8:
			DST = (u32)(s8) SRC;
			break;
		case 16:
			DST = (u32)(s16) SRC;
			break;
		}
		CONT;
	ALU_MOV_K:
		DST = (u32) IMM;
		CONT;
	ALU64_MOV_X:
		switch (OFF) {
		case 0:
			DST = SRC;
			break;
		case 8:
			DST = (s8) SRC;
			break;
		case 16:
			DST = (s16) SRC;
			break;
		case 32:
			DST = (s32) SRC;
			break;
		}
		CONT;
	ALU64_MOV_K:
		DST = IMM;
		CONT;
	LD_IMM_DW:
		DST = (u64) (u32) insn[0].imm | ((u64) (u32) insn[1].imm) << 32;
		insn++;
		CONT;
	ALU_ARSH_X:
		DST = (u64) (u32) (((s32) DST) >> (SRC & 31));
		CONT;
	ALU_ARSH_K:
		DST = (u64) (u32) (((s32) DST) >> IMM);
		CONT;
	ALU64_ARSH_X:
		(*(s64 *) &DST) >>= (SRC & 63);
		CONT;
	ALU64_ARSH_K:
		(*(s64 *) &DST) >>= IMM;
		CONT;
	ALU64_MOD_X:
		switch (OFF) {
		case 0:
			div64_u64_rem(DST, SRC, &AX);
			DST = AX;
			break;
		case 1:
			AX = div64_s64(DST, SRC);
			DST = DST - AX * SRC;
			break;
		}
		CONT;
	ALU_MOD_X:
		switch (OFF) {
		case 0:
			AX = (u32) DST;
			DST = do_div(AX, (u32) SRC);
			break;
		case 1:
			AX = abs_s32((s32)DST);
			AX = do_div(AX, abs_s32((s32)SRC));
			if ((s32)DST < 0)
				DST = (u32)-AX;
			else
				DST = (u32)AX;
			break;
		}
		CONT;
	ALU64_MOD_K:
		switch (OFF) {
		case 0:
			div64_u64_rem(DST, IMM, &AX);
			DST = AX;
			break;
		case 1:
			AX = div64_s64(DST, IMM);
			DST = DST - AX * IMM;
			break;
		}
		CONT;
	ALU_MOD_K:
		switch (OFF) {
		case 0:
			AX = (u32) DST;
			DST = do_div(AX, (u32) IMM);
			break;
		case 1:
			AX = abs_s32((s32)DST);
			AX = do_div(AX, abs_s32((s32)IMM));
			if ((s32)DST < 0)
				DST = (u32)-AX;
			else
				DST = (u32)AX;
			break;
		}
		CONT;
	ALU64_DIV_X:
		switch (OFF) {
		case 0:
			DST = div64_u64(DST, SRC);
			break;
		case 1:
			DST = div64_s64(DST, SRC);
			break;
		}
		CONT;
	ALU_DIV_X:
		switch (OFF) {
		case 0:
			AX = (u32) DST;
			do_div(AX, (u32) SRC);
			DST = (u32) AX;
			break;
		case 1:
			AX = abs_s32((s32)DST);
			do_div(AX, abs_s32((s32)SRC));
			if (((s32)DST < 0) == ((s32)SRC < 0))
				DST = (u32)AX;
			else
				DST = (u32)-AX;
			break;
		}
		CONT;
	ALU64_DIV_K:
		switch (OFF) {
		case 0:
			DST = div64_u64(DST, IMM);
			break;
		case 1:
			DST = div64_s64(DST, IMM);
			break;
		}
		CONT;
	ALU_DIV_K:
		switch (OFF) {
		case 0:
			AX = (u32) DST;
			do_div(AX, (u32) IMM);
			DST = (u32) AX;
			break;
		case 1:
			AX = abs_s32((s32)DST);
			do_div(AX, abs_s32((s32)IMM));
			if (((s32)DST < 0) == ((s32)IMM < 0))
				DST = (u32)AX;
			else
				DST = (u32)-AX;
			break;
		}
		CONT;
	ALU_END_TO_BE:
		switch (IMM) {
		case 16:
			DST = (__force u16) cpu_to_be16(DST);
			break;
		case 32:
			DST = (__force u32) cpu_to_be32(DST);
			break;
		case 64:
			DST = (__force u64) cpu_to_be64(DST);
			break;
		}
		CONT;
	ALU_END_TO_LE:
		switch (IMM) {
		case 16:
			DST = (__force u16) cpu_to_le16(DST);
			break;
		case 32:
			DST = (__force u32) cpu_to_le32(DST);
			break;
		case 64:
			DST = (__force u64) cpu_to_le64(DST);
			break;
		}
		CONT;
	ALU64_END_TO_LE:
		switch (IMM) {
		case 16:
			DST = (__force u16) __swab16(DST);
			break;
		case 32:
			DST = (__force u32) __swab32(DST);
			break;
		case 64:
			DST = (__force u64) __swab64(DST);
			break;
		}
		CONT;

	/* CALL */
	JMP_CALL:
		/* Function call scratches BPF_R1-BPF_R5 registers,
		 * preserves BPF_R6-BPF_R9, and stores return value
		 * into BPF_R0.
		 */
		BPF_R0 = (__bpf_call_base + insn->imm)(BPF_R1, BPF_R2, BPF_R3,
						       BPF_R4, BPF_R5);
		CONT;

	JMP_CALL_ARGS:
		BPF_R0 = interpreters_args[insn->off](BPF_R1, BPF_R2, BPF_R3,
						      BPF_R4, BPF_R5,
						      insn + insn->imm + 1);
		CONT;

	JMP_TAIL_CALL: {
		struct bpf_map *map = (struct bpf_map *) (unsigned long) BPF_R2;
		struct bpf_array *array = container_of(map, struct bpf_array, map);
		struct bpf_prog *prog;
		u32 index = BPF_R3;

		if (unlikely(index >= array->map.max_entries))
			goto out;

		if (unlikely(tail_call_cnt >= MAX_TAIL_CALL_CNT))
			goto out;

		prog = READ_ONCE(array->ptrs[index]);
		if (!prog)
			goto out;

		tail_call_cnt++;

		/* ARG1 at this point is guaranteed to point to CTX from
		 * the verifier side due to the fact that the tail call is
		 * handled like a helper, that is, bpf_tail_call_proto,
		 * where arg1_type is ARG_PTR_TO_CTX.
		 */
		insn = prog->insnsi;
		goto select_insn;
out:
		CONT;
	}
	JMP_JA:
		insn += insn->off;
		CONT;
	JMP32_JA:
		insn += insn->imm;
		CONT;
	JMP_EXIT:
		return BPF_R0;
	/* JMP */
#define COND_JMP(SIGN, OPCODE, CMP_OP)				\
	JMP_##OPCODE##_X:					\
		if ((SIGN##64) DST CMP_OP (SIGN##64) SRC) {	\
			insn += insn->off;			\
			CONT_JMP;				\
		}						\
		CONT;						\
	JMP32_##OPCODE##_X:					\
		if ((SIGN##32) DST CMP_OP (SIGN##32) SRC) {	\
			insn += insn->off;			\
			CONT_JMP;				\
		}						\
		CONT;						\
	JMP_##OPCODE##_K:					\
		if ((SIGN##64) DST CMP_OP (SIGN##64) IMM) {	\
			insn += insn->off;			\
			CONT_JMP;				\
		}						\
		CONT;						\
	JMP32_##OPCODE##_K:					\
		if ((SIGN##32) DST CMP_OP (SIGN##32) IMM) {	\
			insn += insn->off;			\
			CONT_JMP;				\
		}						\
		CONT;
	COND_JMP(u, JEQ, ==)
	COND_JMP(u, JNE, !=)
	COND_JMP(u, JGT, >)
	COND_JMP(u, JLT, <)
	COND_JMP(u, JGE, >=)
	COND_JMP(u, JLE, <=)
	COND_JMP(u, JSET, &)
	COND_JMP(s, JSGT, >)
	COND_JMP(s, JSLT, <)
	COND_JMP(s, JSGE, >=)
	COND_JMP(s, JSLE, <=)
#undef COND_JMP
	/* ST, STX and LDX*/
	ST_NOSPEC:
		/* Speculation barrier for mitigating Speculative Store Bypass,
		 * Bounds-Check Bypass and Type Confusion. In case of arm64, we
		 * rely on the firmware mitigation as controlled via the ssbd
		 * kernel parameter. Whenever the mitigation is enabled, it
		 * works for all of the kernel code with no need to provide any
		 * additional instructions here. In case of x86, we use 'lfence'
		 * insn for mitigation. We reuse preexisting logic from Spectre
		 * v1 mitigation that happens to produce the required code on
		 * x86 for v4 as well.
		 */
		barrier_nospec();
		CONT;
#define LDST(SIZEOP, SIZE)						\
	STX_MEM_##SIZEOP:						\
		*(SIZE *)(unsigned long) (DST + insn->off) = SRC;	\
		CONT;							\
	ST_MEM_##SIZEOP:						\
		*(SIZE *)(unsigned long) (DST + insn->off) = IMM;	\
		CONT;							\
	LDX_MEM_##SIZEOP:						\
		DST = *(SIZE *)(unsigned long) (SRC + insn->off);	\
		CONT;							\
	LDX_PROBE_MEM_##SIZEOP:						\
		bpf_probe_read_kernel_common(&DST, sizeof(SIZE),	\
			      (const void *)(long) (SRC + insn->off));	\
		DST = *((SIZE *)&DST);					\
		CONT;

	LDST(B,   u8)
	LDST(H,  u16)
	LDST(W,  u32)
	LDST(DW, u64)
#undef LDST

#define LDSX(SIZEOP, SIZE)						\
	LDX_MEMSX_##SIZEOP:						\
		DST = *(SIZE *)(unsigned long) (SRC + insn->off);	\
		CONT;							\
	LDX_PROBE_MEMSX_##SIZEOP:					\
		bpf_probe_read_kernel_common(&DST, sizeof(SIZE),		\
				      (const void *)(long) (SRC + insn->off));	\
		DST = *((SIZE *)&DST);					\
		CONT;

	LDSX(B,   s8)
	LDSX(H,  s16)
	LDSX(W,  s32)
#undef LDSX

#define ATOMIC_ALU_OP(BOP, KOP)						\
		case BOP:						\
			if (BPF_SIZE(insn->code) == BPF_W)		\
				atomic_##KOP((u32) SRC, (atomic_t *)(unsigned long) \
					     (DST + insn->off));	\
			else if (BPF_SIZE(insn->code) == BPF_DW)	\
				atomic64_##KOP((u64) SRC, (atomic64_t *)(unsigned long) \
					       (DST + insn->off));	\
			else						\
				goto default_label;			\
			break;						\
		case BOP | BPF_FETCH:					\
			if (BPF_SIZE(insn->code) == BPF_W)		\
				SRC = (u32) atomic_fetch_##KOP(		\
					(u32) SRC,			\
					(atomic_t *)(unsigned long) (DST + insn->off)); \
			else if (BPF_SIZE(insn->code) == BPF_DW)	\
				SRC = (u64) atomic64_fetch_##KOP(	\
					(u64) SRC,			\
					(atomic64_t *)(unsigned long) (DST + insn->off)); \
			else						\
				goto default_label;			\
			break;

	STX_ATOMIC_DW:
	STX_ATOMIC_W:
	STX_ATOMIC_H:
	STX_ATOMIC_B:
		switch (IMM) {
		/* Atomic read-modify-write instructions support only W and DW
		 * size modifiers.
		 */
		ATOMIC_ALU_OP(BPF_ADD, add)
		ATOMIC_ALU_OP(BPF_AND, and)
		ATOMIC_ALU_OP(BPF_OR, or)
		ATOMIC_ALU_OP(BPF_XOR, xor)
#undef ATOMIC_ALU_OP

		case BPF_XCHG:
			if (BPF_SIZE(insn->code) == BPF_W)
				SRC = (u32) atomic_xchg(
					(atomic_t *)(unsigned long) (DST + insn->off),
					(u32) SRC);
			else if (BPF_SIZE(insn->code) == BPF_DW)
				SRC = (u64) atomic64_xchg(
					(atomic64_t *)(unsigned long) (DST + insn->off),
					(u64) SRC);
			else
				goto default_label;
			break;
		case BPF_CMPXCHG:
			if (BPF_SIZE(insn->code) == BPF_W)
				BPF_R0 = (u32) atomic_cmpxchg(
					(atomic_t *)(unsigned long) (DST + insn->off),
					(u32) BPF_R0, (u32) SRC);
			else if (BPF_SIZE(insn->code) == BPF_DW)
				BPF_R0 = (u64) atomic64_cmpxchg(
					(atomic64_t *)(unsigned long) (DST + insn->off),
					(u64) BPF_R0, (u64) SRC);
			else
				goto default_label;
			break;
		/* Atomic load and store instructions support all size
		 * modifiers.
		 */
		case BPF_LOAD_ACQ:
			switch (BPF_SIZE(insn->code)) {
#define LOAD_ACQUIRE(SIZEOP, SIZE)				\
			case BPF_##SIZEOP:			\
				DST = (SIZE)smp_load_acquire(	\
					(SIZE *)(unsigned long)(SRC + insn->off));	\
				break;
			LOAD_ACQUIRE(B,   u8)
			LOAD_ACQUIRE(H,  u16)
			LOAD_ACQUIRE(W,  u32)
#ifdef CONFIG_64BIT
			LOAD_ACQUIRE(DW, u64)
#endif
#undef LOAD_ACQUIRE
			default:
				goto default_label;
			}
			break;
		case BPF_STORE_REL:
			switch (BPF_SIZE(insn->code)) {
#define STORE_RELEASE(SIZEOP, SIZE)			\
			case BPF_##SIZEOP:		\
				smp_store_release(	\
					(SIZE *)(unsigned long)(DST + insn->off), (SIZE)SRC);	\
				break;
			STORE_RELEASE(B,   u8)
			STORE_RELEASE(H,  u16)
			STORE_RELEASE(W,  u32)
#ifdef CONFIG_64BIT
			STORE_RELEASE(DW, u64)
#endif
#undef STORE_RELEASE
			default:
				goto default_label;
			}
			break;

		default:
			goto default_label;
		}
		CONT;

	default_label:
		/* If we ever reach this, we have a bug somewhere. Die hard here
		 * instead of just returning 0; we could be somewhere in a subprog,
		 * so execution could continue otherwise which we do /not/ want.
		 *
		 * Note, verifier whitelists all opcodes in bpf_opcode_in_insntable().
		 */
		pr_warn("BPF interpreter: unknown opcode %02x (imm: 0x%x)\n",
			insn->code, insn->imm);
		BUG_ON(1);
		return 0;
}

#define PROG_NAME(stack_size) __bpf_prog_run##stack_size
#define DEFINE_BPF_PROG_RUN(stack_size) \
static unsigned int PROG_NAME(stack_size)(const void *ctx, const struct bpf_insn *insn) \
{ \
	u64 stack[stack_size / sizeof(u64)]; \
	u64 regs[MAX_BPF_EXT_REG] = {}; \
\
	kmsan_unpoison_memory(stack, sizeof(stack)); \
	FP = (u64) (unsigned long) &stack[ARRAY_SIZE(stack)]; \
	ARG1 = (u64) (unsigned long) ctx; \
	return ___bpf_prog_run(regs, insn); \
}

#define PROG_NAME_ARGS(stack_size) __bpf_prog_run_args##stack_size
#define DEFINE_BPF_PROG_RUN_ARGS(stack_size) \
static u64 PROG_NAME_ARGS(stack_size)(u64 r1, u64 r2, u64 r3, u64 r4, u64 r5, \
				      const struct bpf_insn *insn) \
{ \
	u64 stack[stack_size / sizeof(u64)]; \
	u64 regs[MAX_BPF_EXT_REG]; \
\
	kmsan_unpoison_memory(stack, sizeof(stack)); \
	FP = (u64) (unsigned long) &stack[ARRAY_SIZE(stack)]; \
	BPF_R1 = r1; \
	BPF_R2 = r2; \
	BPF_R3 = r3; \
	BPF_R4 = r4; \
	BPF_R5 = r5; \
	return ___bpf_prog_run(regs, insn); \
}

#define EVAL1(FN, X) FN(X)
#define EVAL2(FN, X, Y...) FN(X) EVAL1(FN, Y)
#define EVAL3(FN, X, Y...) FN(X) EVAL2(FN, Y)
#define EVAL4(FN, X, Y...) FN(X) EVAL3(FN, Y)
#define EVAL5(FN, X, Y...) FN(X) EVAL4(FN, Y)
#define EVAL6(FN, X, Y...) FN(X) EVAL5(FN, Y)

EVAL6(DEFINE_BPF_PROG_RUN, 32, 64, 96, 128, 160, 192);
EVAL6(DEFINE_BPF_PROG_RUN, 224, 256, 288, 320, 352, 384);
EVAL4(DEFINE_BPF_PROG_RUN, 416, 448, 480, 512);

EVAL6(DEFINE_BPF_PROG_RUN_ARGS, 32, 64, 96, 128, 160, 192);
EVAL6(DEFINE_BPF_PROG_RUN_ARGS, 224, 256, 288, 320, 352, 384);
EVAL4(DEFINE_BPF_PROG_RUN_ARGS, 416, 448, 480, 512);

#define PROG_NAME_LIST(stack_size) PROG_NAME(stack_size),

static unsigned int (*interpreters[])(const void *ctx,
				      const struct bpf_insn *insn) = {
EVAL6(PROG_NAME_LIST, 32, 64, 96, 128, 160, 192)
EVAL6(PROG_NAME_LIST, 224, 256, 288, 320, 352, 384)
EVAL4(PROG_NAME_LIST, 416, 448, 480, 512)
};
#undef PROG_NAME_LIST
#define PROG_NAME_LIST(stack_size) PROG_NAME_ARGS(stack_size),
static __maybe_unused
u64 (*interpreters_args[])(u64 r1, u64 r2, u64 r3, u64 r4, u64 r5,
			   const struct bpf_insn *insn) = {
EVAL6(PROG_NAME_LIST, 32, 64, 96, 128, 160, 192)
EVAL6(PROG_NAME_LIST, 224, 256, 288, 320, 352, 384)
EVAL4(PROG_NAME_LIST, 416, 448, 480, 512)
};
#undef PROG_NAME_LIST

#ifdef CONFIG_BPF_SYSCALL
int bpf_patch_call_args(struct bpf_insn *insn, u32 stack_depth)
{
	stack_depth = max_t(u32, stack_depth, 1);
	/* Prevent out-of-bounds read to interpreters_args */
	if (stack_depth > MAX_BPF_STACK)
		return -EINVAL;
	insn->off = (round_up(stack_depth, 32) / 32) - 1;
	insn->code = BPF_JMP | BPF_CALL_ARGS;
	return 0;
}

s32 bpf_call_args_imm(s16 idx)
{
	if (WARN_ON_ONCE(idx < 0 || idx >= ARRAY_SIZE(interpreters_args)))
		return 0;
	return BPF_CALL_IMM(interpreters_args[idx]);
}
#endif
#endif

static unsigned int __bpf_prog_ret0_warn(const void *ctx,
					 const struct bpf_insn *insn)
{
	/* If this handler ever gets executed, then BPF_JIT_ALWAYS_ON
	 * is not working properly, so warn about it!
	 */
	WARN_ON_ONCE(1);
	return 0;
}

/* What the verifier took from the hook, next to its prototype */
static u64 bpf_prog_hook_key(const struct bpf_prog *fp)
{
	if (IS_ENABLED(CONFIG_BPF_SYSCALL) && fp->aux->attach_btf_trace)
		return btf_raw_tp_null_mask(fp);
	if (fp->type == BPF_PROG_TYPE_TRACING && fp->expected_attach_type != BPF_TRACE_ITER)
		return fp->aux->saved_dst_ctx_type;
	if (fp->type == BPF_PROG_TYPE_TRACING || fp->type == BPF_PROG_TYPE_LSM)
		return fp->aux->attach_btf_id;
	return 0;
}

static bool __bpf_prog_map_compatible(struct bpf_map *map,
				      const struct bpf_prog *fp)
{
	enum bpf_attach_type attach_type = fp->expected_attach_type;
	enum bpf_prog_type prog_type = resolve_prog_type(fp);
	struct bpf_prog_aux *aux = fp->aux;
	enum bpf_cgroup_storage_type i;
	u64 cookie, hook_key = bpf_prog_hook_key(fp);
	bool ret = false;

	if (fp->kprobe_override)
		return ret;

	if (fp->type == BPF_PROG_TYPE_EXT)
		attach_type = aux->saved_dst_attach_type;

	spin_lock(&map->owner_lock);
	/* There's no owner yet where we could check for compatibility. */
	if (!map->owner) {
		map->owner = bpf_map_owner_alloc(map);
		if (!map->owner)
			goto err;
		map->owner->type  = prog_type;
		map->owner->jited = fp->jited;
		map->owner->xdp_has_frags = aux->xdp_has_frags;
		map->owner->sleepable = fp->sleepable;
		map->owner->expected_attach_type = attach_type;
		map->owner->attach_func_proto = aux->attach_func_proto;
		map->owner->st_ops = aux->st_ops;
		map->owner->hook_key = hook_key;
		for_each_cgroup_storage_type(i) {
			map->owner->storage_cookie[i] =
				aux->cgroup_storage[i] ?
				aux->cgroup_storage[i]->cookie : 0;
		}
		ret = true;
	} else {
		ret = map->owner->type  == prog_type &&
		      map->owner->jited == fp->jited &&
		      map->owner->xdp_has_frags == aux->xdp_has_frags &&
		      map->owner->sleepable == fp->sleepable &&
		      map->owner->st_ops == aux->st_ops &&
		      map->owner->hook_key == hook_key;
		if (ret &&
		    map->map_type == BPF_MAP_TYPE_PROG_ARRAY &&
		    map->owner->expected_attach_type != attach_type)
			ret = false;
		for_each_cgroup_storage_type(i) {
			if (!ret)
				break;
			cookie = aux->cgroup_storage[i] ?
				 aux->cgroup_storage[i]->cookie : 0;
			ret = map->owner->storage_cookie[i] == cookie ||
			      (!cookie && !aux->tail_call_reachable);
		}
		if (ret &&
		    map->owner->attach_func_proto != aux->attach_func_proto) {
			switch (prog_type) {
			case BPF_PROG_TYPE_TRACING:
			case BPF_PROG_TYPE_LSM:
			case BPF_PROG_TYPE_EXT:
			case BPF_PROG_TYPE_STRUCT_OPS:
				ret = false;
				break;
			default:
				break;
			}
		}
	}
err:
	spin_unlock(&map->owner_lock);
	return ret;
}

bool bpf_prog_map_compatible(struct bpf_map *map, const struct bpf_prog *fp)
{
	/* XDP programs inserted into maps are not guaranteed to run on
	 * a particular netdev (and can run outside driver context entirely
	 * in the case of devmap and cpumap). Until device checks
	 * are implemented, prohibit adding dev-bound programs to program maps.
	 */
	if (bpf_prog_is_dev_bound(fp->aux))
		return false;

	return __bpf_prog_map_compatible(map, fp);
}

static int bpf_check_tail_call(const struct bpf_prog *fp)
{
	struct bpf_prog_aux *aux = fp->aux;
	int i, ret = 0;

	mutex_lock(&aux->used_maps_mutex);
	for (i = 0; i < aux->used_map_cnt; i++) {
		struct bpf_map *map = aux->used_maps[i];

		if (!map_type_contains_progs(map))
			continue;

		if (!__bpf_prog_map_compatible(map, fp)) {
			ret = -EINVAL;
			goto out;
		}
	}

out:
	mutex_unlock(&aux->used_maps_mutex);
	return ret;
}

static bool bpf_prog_select_interpreter(struct bpf_prog *fp)
{
	bool select_interpreter = false;
#ifndef CONFIG_BPF_JIT_ALWAYS_ON
	/* The target of a tail call runs in the frame of the caller */
	u32 min_depth = fp->aux->tail_call_reachable ? MAX_BPF_STACK : 1;
	u32 stack_depth = max(fp->aux->stack_depth, min_depth);
	u32 idx = (round_up(stack_depth, 32) / 32) - 1;

	/* may_goto may cause stack size > 512, leading to idx out-of-bounds.
	 * But for non-JITed programs, we don't need bpf_func, so no bounds
	 * check needed.
	 */
	if (idx < ARRAY_SIZE(interpreters)) {
		fp->bpf_func = interpreters[idx];
		select_interpreter = true;
	} else {
		fp->bpf_func = __bpf_prog_ret0_warn;
	}
#else
	fp->bpf_func = __bpf_prog_ret0_warn;
#endif
	return select_interpreter;
}

/*
 * Whether a function has an insn that works with the arena base, which a JIT
 * sets up in the prologue when bpf_prog_sets_arena_base() says so. Decided on
 * the final insns of the function: an access through an arena pointer has been
 * rewritten to a BPF_PROBE_MEM32 form by then, a cast to the user address
 * space keeps BPF_ADDR_SPACE_CAST, and a kfunc call with an __arena argument,
 * which the JIT rebases, has a function model that says so. A load of an
 * __arena struct member is rewritten with an immediate and needs none;
 * dereferencing the result does.
 */
bool bpf_prog_has_arena_insns(const struct bpf_prog *prog)
{
	const struct bpf_insn *insn = prog->insnsi;
	const struct btf_func_model *m;
	int i, j;

	if (!prog->aux->arena)
		return false;

	for (i = 0; i < prog->len; i++, insn++) {
		switch (BPF_CLASS(insn->code)) {
		case BPF_LDX:
			if (BPF_MODE(insn->code) == BPF_PROBE_MEM32 ||
			    BPF_MODE(insn->code) == BPF_PROBE_MEM32SX)
				return true;
			break;
		case BPF_ST:
			if (BPF_MODE(insn->code) == BPF_PROBE_MEM32)
				return true;
			break;
		case BPF_STX:
			if (BPF_MODE(insn->code) == BPF_PROBE_MEM32 ||
			    BPF_MODE(insn->code) == BPF_PROBE_ATOMIC)
				return true;
			break;
		case BPF_ALU64:
			if (BPF_OP(insn->code) == BPF_MOV && BPF_SRC(insn->code) == BPF_X &&
			    insn->off == BPF_ADDR_SPACE_CAST)
				return true;
			break;
		case BPF_JMP:
			if (!bpf_pseudo_kfunc_call(insn))
				break;
			m = bpf_jit_find_kfunc_model(prog, insn);
			if (!m)
				break;
			for (j = 0; j < m->nr_args; j++)
				if (m->arg_flags[j] & BTF_FMODEL_ARENA_ARG)
					return true;
			break;
		}
	}
	return false;
}

static struct bpf_prog *bpf_prog_jit_compile(struct bpf_verifier_env *env, struct bpf_prog *prog)
{
#ifdef CONFIG_BPF_JIT
	struct bpf_prog *orig_prog;

	/*
	 * A JIT without subprog tail calls can run the target in the frame of
	 * the caller. On top of MAX_BPF_STACK the target needs 8 bytes for
	 * may_goto and 24 bytes for inlined bpf_loop().
	 */
	if (prog->aux->tail_call_reachable && !bpf_jit_supports_subprog_tailcalls())
		prog->aux->stack_depth = MAX_BPF_STACK + 32;

	prog->aux->uses_arena_insns = bpf_prog_has_arena_insns(prog);
	if (!bpf_prog_need_blind(prog))
		return bpf_int_jit_compile(env, prog);

	orig_prog = prog;
	prog = bpf_jit_blind_constants(env, prog);
	/*
	 * Fall back to the interpreter after blinding failures, except when
	 * the load has to stop or has no memory.
	 */
	if (IS_ERR(prog)) {
		if (PTR_ERR(prog) == -EINTR || (env && PTR_ERR(prog) == -ENOMEM))
			return prog;
		goto out_restore;
	}

	prog = bpf_int_jit_compile(env, prog);
	if (prog->jited) {
		bpf_jit_prog_release_other(prog, orig_prog);
		return prog;
	}

	bpf_jit_prog_release_other(orig_prog, prog);

out_restore:
	prog = orig_prog;
#endif
	return prog;
}

struct bpf_prog *__bpf_prog_select_runtime(struct bpf_verifier_env *env, struct bpf_prog *fp,
					   int *err)
{
	struct bpf_prog *jit_prog;

	/* In case of BPF to BPF calls, verifier did all the prep
	 * work with regards to JITing, etc.
	 */
	bool jit_needed = fp->jit_required;

	if (fp->bpf_func)
		goto finalize;

	if (!bpf_prog_select_interpreter(fp))
		jit_needed = true;

	/* eBPF JITs can rewrite the program in case constant
	 * blinding is active. However, in case of error during
	 * blinding, bpf_int_jit_compile() must always return a
	 * valid program, which in this case would simply not
	 * be JITed, but falls back to the interpreter.
	 */
	if (!bpf_prog_is_offloaded(fp->aux)) {
		*err = bpf_prog_alloc_jited_linfo(fp);
		if (*err)
			return fp;

		jit_prog = bpf_prog_jit_compile(env, fp);
		if (IS_ERR(jit_prog)) {
			*err = PTR_ERR(jit_prog);
			return fp;
		}
		fp = jit_prog;
		bpf_prog_jit_attempt_done(fp);
		if (!fp->jited && jit_needed) {
			*err = -ENOTSUPP;
			return fp;
		}
	} else {
		*err = bpf_prog_offload_compile(fp);
		if (*err)
			return fp;
	}

finalize:
	*err = bpf_prog_lock_ro(fp);
	if (*err)
		return fp;

	/* The tail call compatibility check can only be done at
	 * this late stage as we need to determine, if we deal
	 * with JITed or non JITed program concatenations and not
	 * all eBPF JITs might immediately support all features.
	 */
	*err = bpf_check_tail_call(fp);

	return fp;
}

/**
 *	bpf_prog_select_runtime - select exec runtime for BPF program
 *	@fp: bpf_prog populated with BPF program
 *	@err: pointer to error variable
 *
 * Try to JIT eBPF program, if JIT is not available, use interpreter.
 * The BPF program will be executed via bpf_prog_run() function.
 *
 * Return: the &fp argument along with &err set to 0 for success or
 * a negative errno code on failure
 */
struct bpf_prog *bpf_prog_select_runtime(struct bpf_prog *fp, int *err)
{
	return __bpf_prog_select_runtime(NULL, fp, err);
}

static unsigned int __bpf_prog_ret1(const void *ctx,
				    const struct bpf_insn *insn)
{
	return 1;
}

static struct bpf_prog_dummy {
	struct bpf_prog prog;
} dummy_bpf_prog = {
	.prog = {
		.bpf_func = __bpf_prog_ret1,
	},
};

struct bpf_prog_array bpf_empty_prog_array = {
	.items = {
		{ .prog = NULL },
	},
};
EXPORT_SYMBOL(bpf_empty_prog_array);

struct bpf_prog_array *bpf_prog_array_alloc(u32 prog_cnt, gfp_t flags)
{
	struct bpf_prog_array *p;

	if (prog_cnt)
		p = kzalloc_flex(*p, items, prog_cnt + 1, flags);
	else
		p = &bpf_empty_prog_array;

	return p;
}

void bpf_prog_array_free(struct bpf_prog_array *progs)
{
	if (!progs || progs == &bpf_empty_prog_array)
		return;
	kfree_rcu(progs, rcu);
}

static void __bpf_prog_array_free_sleepable_cb(struct rcu_head *rcu)
{
	struct bpf_prog_array *progs;

	/*
	 * RCU Tasks Trace grace period implies RCU grace period, there is no
	 * need to call kfree_rcu(), just call kfree() directly.
	 */
	progs = container_of(rcu, struct bpf_prog_array, rcu);
	kfree(progs);
}

void bpf_prog_array_free_sleepable(struct bpf_prog_array *progs)
{
	if (!progs || progs == &bpf_empty_prog_array)
		return;
	call_rcu_tasks_trace(&progs->rcu, __bpf_prog_array_free_sleepable_cb);
}

struct bpf_prog *bpf_prog_dummy(void)
{
	return &dummy_bpf_prog.prog;
}

int bpf_prog_array_length(struct bpf_prog_array *array)
{
	struct bpf_prog_array_item *item;
	u32 cnt = 0;

	for (item = array->items; item->prog; item++)
		if (item->prog != &dummy_bpf_prog.prog)
			cnt++;
	return cnt;
}

bool bpf_prog_array_is_empty(struct bpf_prog_array *array)
{
	struct bpf_prog_array_item *item;

	for (item = array->items; item->prog; item++)
		if (item->prog != &dummy_bpf_prog.prog)
			return false;
	return true;
}

static bool bpf_prog_array_copy_core(struct bpf_prog_array *array,
				     u32 *prog_ids,
				     u32 request_cnt)
{
	struct bpf_prog_array_item *item;
	int i = 0;

	for (item = array->items; item->prog; item++) {
		if (item->prog == &dummy_bpf_prog.prog)
			continue;
		prog_ids[i] = item->prog->aux->id;
		if (++i == request_cnt) {
			item++;
			break;
		}
	}

	return !!(item->prog);
}

int bpf_prog_array_copy_to_user(struct bpf_prog_array *array,
				__u32 __user *prog_ids, u32 cnt)
{
	unsigned long err = 0;
	bool nospc;
	u32 *ids;

	/* users of this function are doing:
	 * cnt = bpf_prog_array_length();
	 * if (cnt > 0)
	 *     bpf_prog_array_copy_to_user(..., cnt);
	 * so below kcalloc doesn't need extra cnt > 0 check.
	 */
	ids = kzalloc_objs(u32, cnt, GFP_USER | __GFP_NOWARN);
	if (!ids)
		return -ENOMEM;
	nospc = bpf_prog_array_copy_core(array, ids, cnt);
	err = copy_to_user(prog_ids, ids, cnt * sizeof(u32));
	kfree(ids);
	if (err)
		return -EFAULT;
	if (nospc)
		return -ENOSPC;
	return 0;
}

void bpf_prog_array_delete_safe(struct bpf_prog_array *array,
				struct bpf_prog *old_prog)
{
	struct bpf_prog_array_item *item;

	for (item = array->items; item->prog; item++)
		if (item->prog == old_prog) {
			WRITE_ONCE(item->prog, &dummy_bpf_prog.prog);
			break;
		}
}

/**
 * bpf_prog_array_delete_safe_at() - Replaces the program at the given
 *                                   index into the program array with
 *                                   a dummy no-op program.
 * @array: a bpf_prog_array
 * @index: the index of the program to replace
 *
 * Skips over dummy programs, by not counting them, when calculating
 * the position of the program to replace.
 *
 * Return:
 * * 0		- Success
 * * -EINVAL	- Invalid index value. Must be a non-negative integer.
 * * -ENOENT	- Index out of range
 */
int bpf_prog_array_delete_safe_at(struct bpf_prog_array *array, int index)
{
	return bpf_prog_array_update_at(array, index, &dummy_bpf_prog.prog);
}

/**
 * bpf_prog_array_update_at() - Updates the program at the given index
 *                              into the program array.
 * @array: a bpf_prog_array
 * @index: the index of the program to update
 * @prog: the program to insert into the array
 *
 * Skips over dummy programs, by not counting them, when calculating
 * the position of the program to update.
 *
 * Return:
 * * 0		- Success
 * * -EINVAL	- Invalid index value. Must be a non-negative integer.
 * * -ENOENT	- Index out of range
 */
int bpf_prog_array_update_at(struct bpf_prog_array *array, int index,
			     struct bpf_prog *prog)
{
	struct bpf_prog_array_item *item;

	if (unlikely(index < 0))
		return -EINVAL;

	for (item = array->items; item->prog; item++) {
		if (item->prog == &dummy_bpf_prog.prog)
			continue;
		if (!index) {
			WRITE_ONCE(item->prog, prog);
			return 0;
		}
		index--;
	}
	return -ENOENT;
}

int bpf_prog_array_copy(struct bpf_prog_array *old_array,
			struct bpf_prog *exclude_prog,
			struct bpf_prog *include_prog,
			u64 bpf_cookie,
			struct bpf_prog_array **new_array)
{
	int new_prog_cnt, carry_prog_cnt = 0;
	struct bpf_prog_array_item *existing, *new;
	struct bpf_prog_array *array;
	bool found_exclude = false;

	/* Figure out how many existing progs we need to carry over to
	 * the new array.
	 */
	if (old_array) {
		existing = old_array->items;
		for (; existing->prog; existing++) {
			if (existing->prog == exclude_prog) {
				found_exclude = true;
				continue;
			}
			if (existing->prog != &dummy_bpf_prog.prog)
				carry_prog_cnt++;
			if (existing->prog == include_prog)
				return -EEXIST;
		}
	}

	if (exclude_prog && !found_exclude)
		return -ENOENT;

	/* How many progs (not NULL) will be in the new array? */
	new_prog_cnt = carry_prog_cnt;
	if (include_prog)
		new_prog_cnt += 1;

	/* Do we have any prog (not NULL) in the new array? */
	if (!new_prog_cnt) {
		*new_array = NULL;
		return 0;
	}

	/* +1 as the end of prog_array is marked with NULL */
	array = bpf_prog_array_alloc(new_prog_cnt + 1, GFP_KERNEL);
	if (!array)
		return -ENOMEM;
	new = array->items;

	/* Fill in the new prog array */
	if (carry_prog_cnt) {
		existing = old_array->items;
		for (; existing->prog; existing++) {
			if (existing->prog == exclude_prog ||
			    existing->prog == &dummy_bpf_prog.prog)
				continue;

			new->prog = existing->prog;
			new->bpf_cookie = existing->bpf_cookie;
			new++;
		}
	}
	if (include_prog) {
		new->prog = include_prog;
		new->bpf_cookie = bpf_cookie;
		new++;
	}
	new->prog = NULL;
	*new_array = array;
	return 0;
}

int bpf_prog_array_copy_info(struct bpf_prog_array *array,
			     u32 *prog_ids, u32 request_cnt,
			     u32 *prog_cnt)
{
	u32 cnt = 0;

	if (array)
		cnt = bpf_prog_array_length(array);

	*prog_cnt = cnt;

	/* return early if user requested only program count or nothing to copy */
	if (!request_cnt || !cnt)
		return 0;

	/* this function is called under trace/bpf_trace.c: bpf_event_mutex */
	return bpf_prog_array_copy_core(array, prog_ids, request_cnt) ? -ENOSPC
								     : 0;
}

void __bpf_free_used_maps(struct bpf_prog_aux *aux,
			  struct bpf_map **used_maps, u32 len)
{
	struct bpf_map *map;
	bool sleepable;
	u32 i;

	sleepable = bpf_prog_runs_sleepable(aux->prog);
	for (i = 0; i < len; i++) {
		map = used_maps[i];
		if (map->ops->map_poke_untrack)
			map->ops->map_poke_untrack(map, aux);
		if (sleepable)
			atomic64_dec(&map->sleepable_refcnt);
		/*
		 * The program that didn't load is not a user of the map. libbpf
		 * loads the program again to get the log of the verifier.
		 */
		cmpxchg(&map->user, (unsigned long)aux, 0);
		bpf_map_put(map);
	}
}

static void bpf_free_used_maps(struct bpf_prog_aux *aux)
{
	__bpf_free_used_maps(aux, aux->used_maps, aux->used_map_cnt);
	kvfree(aux->used_maps);
}

void __bpf_free_used_btfs(struct btf_mod_pair *used_btfs, u32 len)
{
#ifdef CONFIG_BPF_SYSCALL
	struct btf_mod_pair *btf_mod;
	u32 i;

	for (i = 0; i < len; i++) {
		btf_mod = &used_btfs[i];
		if (btf_mod->module)
			module_put(btf_mod->module);
		btf_put(btf_mod->btf);
	}
#endif
}

static void bpf_free_used_btfs(struct bpf_prog_aux *aux)
{
	__bpf_free_used_btfs(aux->used_btfs, aux->used_btf_cnt);
	kvfree(aux->used_btfs);
}

struct workqueue_struct *bpf_prog_free_wq __ro_after_init;

static int __init bpf_prog_free_wq_init(void)
{
	bpf_prog_free_wq = alloc_workqueue("bpf_prog_free", WQ_PERCPU, 1);
	if (!bpf_prog_free_wq)
		panic("Failed to allocate BPF program free workqueue\n");
	return 0;
}
early_initcall(bpf_prog_free_wq_init);

static void bpf_prog_free_images(struct work_struct *work)
{
	struct bpf_prog_aux *aux;
	int i;

	aux = container_of(to_rcu_work(work), struct bpf_prog_aux, rwork);
	for (i = 0; i < aux->func_cnt; i++) {
		/* We can just unlink the subprog poke descriptor table as
		 * it was originally linked to the main program and is also
		 * released along with it.
		 */
		aux->func[i]->aux->poke_tab = NULL;
		bpf_jit_free(aux->func[i]);
	}
	if (aux->func_cnt) {
		kvfree(aux->func);
		bpf_prog_unlock_free(aux->prog);
	} else if (aux->is_entry) {
		if (aux->main_prog_aux != aux)
			bpf_prog_put(aux->main_prog_aux->prog);
		bpf_prog_unlock_free(aux->prog);
	} else {
		bpf_jit_free(aux->prog);
	}
}

/* Nobody calls the function any more. The image goes with the owner */
static void bpf_prog_kallsyms_del_entry(struct bpf_prog *entry)
{
	struct bpf_prog *code;

	guard(rcu)();
	/* ksym_prefix ends at the first byte */
	code = bpf_prog_ksym_find((unsigned long)entry->bpf_func + 1);
	if (!code)
		return;
	WRITE_ONCE(code->aux->entry, NULL);
	bpf_prog_kallsyms_del(code);
}

static void bpf_prog_free_deferred(struct work_struct *work)
{
	struct bpf_prog_aux *aux;
	bool ksyms;

	aux = container_of(work, struct bpf_prog_aux, work);
	/*
	 * A prog that still runs when its last reference goes needs its symbols,
	 * by which its exception table is found.  It has ended by now.
	 */
	ksyms = aux->func_cnt || !list_empty(&aux->ksym.lnode);
	bpf_prog_kallsyms_del_all(aux->prog);
	if (aux->is_entry && aux->main_prog_aux != aux)
		bpf_prog_kallsyms_del_entry(aux->prog);
#ifdef CONFIG_BPF_SYSCALL
	bpf_free_kfunc_btf_tab(aux->kfunc_btf_tab);
#endif
#ifdef CONFIG_CGROUP_BPF
	if (aux->cgroup_atype != CGROUP_BPF_ATTACH_TYPE_INVALID)
		bpf_cgroup_atype_put(aux->cgroup_atype);
#endif
	bpf_free_used_maps(aux);
	bpf_free_used_btfs(aux);
	bpf_prog_disassoc_struct_ops(aux->prog);
	if (bpf_prog_is_dev_bound(aux))
		bpf_prog_dev_bound_destroy(aux->prog);
#ifdef CONFIG_PERF_EVENTS
	if (aux->prog->has_callchain_buf)
		put_callchain_buffers();
#endif
	if (aux->dst_trampoline)
		bpf_trampoline_put(aux->dst_trampoline);
	/* The symbols are looked up under rcu_read_lock() */
	INIT_RCU_WORK(&aux->rwork, bpf_prog_free_images);
	if (ksyms)
		queue_rcu_work(bpf_prog_free_wq, &aux->rwork);
	else
		bpf_prog_free_images(&aux->rwork.work);
}

void bpf_prog_free(struct bpf_prog *fp)
{
	struct bpf_prog_aux *aux = fp->aux;

	if (aux->dst_prog)
		bpf_prog_put(aux->dst_prog);
	bpf_token_put(aux->token);
	INIT_WORK(&aux->work, bpf_prog_free_deferred);
	/*
	 * Free BPF programs on a dedicated workqueue to avoid blocking or slowing
	 * down the system workqueue.
	 */
	queue_work(bpf_prog_free_wq, &aux->work);
}

/* RNG for unprivileged user space with separated state from prandom_u32(). */
static DEFINE_PER_CPU(struct rnd_state, bpf_user_rnd_state);

void bpf_user_rnd_init_once(void)
{
	prandom_init_once(&bpf_user_rnd_state);
}

BPF_CALL_0(bpf_user_rnd_u32)
{
	/* Should someone ever have the rather unwise idea to use some
	 * of the registers passed into this function, then note that
	 * this function is called from native eBPF and classic-to-eBPF
	 * transformations. Register assignments from both sides are
	 * different, f.e. classic always sets fn(ctx, A, X) here.
	 */
	struct rnd_state *state;
	u32 res;

	state = &get_cpu_var(bpf_user_rnd_state);
	res = prandom_u32_state(state);
	put_cpu_var(bpf_user_rnd_state);

	return res;
}

BPF_CALL_0(bpf_get_raw_cpu_id)
{
	return raw_smp_processor_id();
}

/* Weak definitions of helper functions in case we don't have bpf syscall. */
const struct bpf_func_proto bpf_map_lookup_elem_proto __weak;
const struct bpf_func_proto bpf_map_update_elem_proto __weak;
const struct bpf_func_proto bpf_map_delete_elem_proto __weak;
const struct bpf_func_proto bpf_map_push_elem_proto __weak;
const struct bpf_func_proto bpf_map_pop_elem_proto __weak;
const struct bpf_func_proto bpf_map_peek_elem_proto __weak;
const struct bpf_func_proto bpf_map_lookup_percpu_elem_proto __weak;
const struct bpf_func_proto bpf_spin_lock_proto __weak;
const struct bpf_func_proto bpf_spin_unlock_proto __weak;
const struct bpf_func_proto bpf_jiffies64_proto __weak;

const struct bpf_func_proto bpf_get_prandom_u32_proto __weak;
const struct bpf_func_proto bpf_get_smp_processor_id_proto __weak;
const struct bpf_func_proto bpf_get_numa_node_id_proto __weak;
const struct bpf_func_proto bpf_ktime_get_ns_proto __weak;
const struct bpf_func_proto bpf_ktime_get_boot_ns_proto __weak;
const struct bpf_func_proto bpf_ktime_get_coarse_ns_proto __weak;
const struct bpf_func_proto bpf_ktime_get_tai_ns_proto __weak;

const struct bpf_func_proto bpf_get_current_pid_tgid_proto __weak;
const struct bpf_func_proto bpf_get_current_uid_gid_proto __weak;
const struct bpf_func_proto bpf_get_current_comm_proto __weak;
const struct bpf_func_proto bpf_get_current_cgroup_id_proto __weak;
const struct bpf_func_proto bpf_get_current_ancestor_cgroup_id_proto __weak;
const struct bpf_func_proto bpf_get_local_storage_proto __weak;
const struct bpf_func_proto bpf_get_ns_current_pid_tgid_proto __weak;
const struct bpf_func_proto bpf_snprintf_btf_proto __weak;
const struct bpf_func_proto bpf_seq_printf_btf_proto __weak;
const struct bpf_func_proto bpf_set_retval_proto __weak;
const struct bpf_func_proto bpf_get_retval_proto __weak;

const struct bpf_func_proto * __weak bpf_get_trace_printk_proto(void)
{
	return NULL;
}

const struct bpf_func_proto * __weak bpf_get_trace_vprintk_proto(void)
{
	return NULL;
}

const struct bpf_func_proto * __weak bpf_get_perf_event_read_value_proto(void)
{
	return NULL;
}

u64 __weak
bpf_event_output(struct bpf_map *map, u64 flags, void *meta, u64 meta_size,
		 void *ctx, u64 ctx_size, bpf_ctx_copy_t ctx_copy)
{
	return -ENOTSUPP;
}
EXPORT_SYMBOL_GPL(bpf_event_output);

/* Always built-in helper functions. */
const struct bpf_func_proto bpf_tail_call_proto = {
	/* func is unused for tail_call, we set it to pass the
	 * get_helper_proto check
	 */
	.func		= BPF_PTR_POISON,
	.gpl_only	= false,
	.ret_type	= RET_VOID,
	.arg1_type	= ARG_PTR_TO_CTX,
	.arg2_type	= ARG_CONST_MAP_PTR,
	.arg3_type	= ARG_ANYTHING,
};

/* Stub for JITs that only support cBPF. eBPF programs are interpreted.
 * It is encouraged to implement bpf_int_jit_compile() instead, so that
 * eBPF and implicitly also cBPF can get JITed!
 */
struct bpf_prog * __weak bpf_int_jit_compile(struct bpf_verifier_env *env, struct bpf_prog *prog)
{
	return prog;
}

/* Stub for JITs that support eBPF. All cBPF code gets transformed into
 * eBPF by the kernel and is later compiled by bpf_int_jit_compile().
 */
void __weak bpf_jit_compile(struct bpf_prog *prog)
{
}

bool __weak bpf_helper_changes_pkt_data(enum bpf_func_id func_id)
{
	return false;
}

/* Return TRUE if the JIT backend wants verifier to enable sub-register usage
 * analysis code and wants explicit zero extension inserted by verifier.
 * Otherwise, return FALSE.
 *
 * The verifier inserts an explicit zero extension after BPF_CMPXCHGs even if
 * you don't override this. JITs that don't want these extra insns can detect
 * them using insn_is_zext.
 */
bool __weak bpf_jit_needs_zext(void)
{
	return false;
}

/* By default, enable the verifier's mitigations against Spectre v1 and v4 for
 * all archs. The value returned must not change at runtime as there is
 * currently no support for reloading programs that were loaded without
 * mitigations.
 */
bool __weak bpf_jit_bypass_spec_v1(void)
{
	return false;
}

bool __weak bpf_jit_bypass_spec_v4(void)
{
	return false;
}

/* Return true if the JIT inlines the call to the helper corresponding to
 * the imm.
 *
 * The verifier will not patch the insn->imm for the call to the helper if
 * this returns true.
 */
bool __weak bpf_jit_inlines_helper_call(s32 imm)
{
	return false;
}

/* Return TRUE if the JIT backend supports mixing bpf2bpf and tailcalls. */
bool __weak bpf_jit_supports_subprog_tailcalls(void)
{
	return false;
}

bool __weak bpf_jit_supports_percpu_insn(void)
{
	return false;
}

bool __weak bpf_jit_supports_kfunc_call(void)
{
	return false;
}

/* Return TRUE if the JIT backend supports callx (indirect call) instruction. */
bool __weak bpf_jit_supports_callx(void)
{
	return false;
}

bool __weak bpf_jit_supports_kfunc_ret_reg_pair(void)
{
	return false;
}

/* unwind_goto and unwind_exit */
bool __weak bpf_jit_supports_unwind(void)
{
	return false;
}

/* uhmul and shmul */
bool __weak bpf_jit_supports_hmul(void)
{
	return false;
}

/*
 * Where unwind_exit returns to: the target of the unwind_goto after the call if the caller has
 * one, and where exit returns to otherwise. A JIT that supports unwinding overrides this. Without
 * such a JIT no callback unwinds, so no helper asks.
 */
u64 __weak bpf_unwind_target(u64 ret_addr)
{
	return ret_addr;
}

/*
 * The same for cancel_exit and the cancel_goto after the call. Without a JIT that overrides this
 * the verifier emits no cancel_exit.
 */
u64 __weak bpf_cancel_target(u64 ret_addr)
{
	return ret_addr;
}

/*
 * Where the program continues after a fault in an access to arena whose native code ends at @end:
 * at the target of the unwind_goto after the access, or at @end, which skips the access. A JIT
 * that cancels the program at a fault overrides this.
 */
u64 __weak bpf_fault_unwind_target(u64 end)
{
	return end;
}

/*
 * How this arch places a by-value kfunc argument, or NULL for one that has
 * not opted in and so only takes an argument of a single eightbyte, which
 * every convention places in slot order.
 */
const struct bpf_jit_arg_abi * __weak bpf_jit_arg_abi(void)
{
	return NULL;
}

u32 bpf_jit_place_args(const struct bpf_jit_arg_abi *abi,
		       const struct btf_func_model *fm, u8 *pos_of_slot)
{
	u32 i, k, nslots, slot = 0, nregs_used = 0, stack_off = 0;
	bool on_stack = false;

	for (i = 0; i < fm->nr_args; i++) {
		bool align16 = fm->arg_flags[i] & BTF_FMODEL_ALIGN16_ARG;
		u32 pos;

		nslots = btf_func_model_arg_slots(fm, i);

		if (align16 && abi->even_reg_align)
			nregs_used = round_up(nregs_used, 2);

		if (!on_stack && nregs_used + nslots <= abi->nr_arg_regs) {
			/* wholly in registers */
			pos = nregs_used;
			nregs_used += nslots;
		} else if (!on_stack && abi->split_at_boundary) {
			/* the last registers hold what fits, the stack the rest */
			pos = nregs_used;
			stack_off = (nregs_used + nslots - abi->nr_arg_regs) * BPF_REG_SIZE;
			nregs_used = abi->nr_arg_regs;
			on_stack = true;
		} else {
			/* wholly on the stack */
			if (align16 && abi->even_stack_align)
				stack_off = round_up(stack_off, 2 * BPF_REG_SIZE);
			pos = abi->nr_arg_regs + stack_off / BPF_REG_SIZE;
			stack_off += nslots * BPF_REG_SIZE;
			if (!abi->backfill_after_stack)
				on_stack = true;
		}

		for (k = 0; k < nslots; k++)
			pos_of_slot[slot + k] = pos + k;
		slot += nslots;
	}

	return slot;
}

/* Are the arguments of a C function where a BPF function has its own? */
bool bpf_jit_has_native_args(const struct btf_func_model *fm)
{
	const struct bpf_jit_arg_abi *abi = bpf_jit_arg_abi();
	u8 pos_of_slot[MAX_BPF_FUNC_ARG_SLOTS];
	u32 nslots, i;

	if (!abi)
		return false;
	nslots = bpf_jit_place_args(abi, fm, pos_of_slot);
	for (i = 0; i < nslots; i++)
		if (pos_of_slot[i] != i)
			return false;
	return true;
}

u32 bpf_jit_plan_arg_moves(const struct bpf_jit_arg_abi *abi,
			   const struct btf_func_model *fm,
			   struct bpf_jit_arg_move *moves)
{
	u8 pos_of_slot[MAX_BPF_FUNC_ARG_SLOTS];
	u32 nslots, n = 0, s, back;

	nslots = bpf_jit_place_args(abi, fm, pos_of_slot);
	back = nslots;

	/*
	 * An argument is two eightbytes at most, so it frees one register at
	 * most and only one argument ever moves down. Its destination is
	 * still in use, so carry it in the scratch. Only a lower slot can
	 * take the one it leaves, so the walk reaches it first.
	 */
	for (s = nslots; s > 0; s--) {
		u8 slot = s - 1, pos = pos_of_slot[slot];

		if (pos == slot)
			continue;

		if (pos < slot) {
			moves[n].dst = BPF_JIT_ARG_TMP;
			back = slot;
		} else {
			moves[n].dst = pos;
		}
		moves[n].src = slot;
		n++;
	}

	if (back < nslots) {
		moves[n].dst = pos_of_slot[back];
		moves[n].src = BPF_JIT_ARG_TMP;
		n++;
	}

	return n;
}

bool __weak bpf_jit_supports_stack_args(void)
{
	return false;
}

bool __weak bpf_jit_supports_arena_args(void)
{
	return false;
}

bool __weak bpf_jit_supports_far_kfunc_call(void)
{
	return false;
}

bool __weak bpf_jit_supports_arena(void)
{
	return false;
}

bool __weak bpf_jit_supports_insn(struct bpf_insn *insn, bool in_arena)
{
	return false;
}

bool __weak bpf_jit_supports_fsession(void)
{
	return false;
}

u64 __weak bpf_arch_uaddress_limit(void)
{
#if defined(CONFIG_64BIT) && defined(CONFIG_ARCH_HAS_NON_OVERLAPPING_ADDRESS_SPACE)
	return TASK_SIZE;
#else
	return 0;
#endif
}

/* Return TRUE if the JIT backend satisfies the following two conditions:
 * 1) JIT backend supports atomic_xchg() on pointer-sized words.
 * 2) Under the specific arch, the implementation of xchg() is the same
 *    as atomic_xchg() on pointer-sized words.
 */
bool __weak bpf_jit_supports_ptr_xchg(void)
{
	return false;
}

/* To execute LD_ABS/LD_IND instructions __bpf_prog_run() may call
 * skb_copy_bits(), so provide a weak definition of it for NET-less config.
 */
int __weak skb_copy_bits(const struct sk_buff *skb, int offset, void *to,
			 int len)
{
	return -EFAULT;
}

int __weak bpf_arch_text_poke(void *ip, enum bpf_text_poke_type old_t,
			      enum bpf_text_poke_type new_t, void *old_addr,
			      void *new_addr)
{
	return -ENOTSUPP;
}

void * __weak bpf_arch_text_copy(void *dst, void *src, size_t len)
{
	return ERR_PTR(-ENOTSUPP);
}

int __weak bpf_arch_text_invalidate(void *dst, size_t len)
{
	return -ENOTSUPP;
}

bool __weak bpf_jit_supports_private_stack(void)
{
	return false;
}

/* Whether JIT supports BPF_ATOMIC_LOCAL */
bool __weak bpf_jit_supports_local_atomics(void)
{
	return false;
}

/* Whether JIT supports BPF_REG_ARENA_SP */
bool __weak bpf_jit_supports_arena_stack(void)
{
	return false;
}

/*
 * Return TRUE if the JIT lays out frames of up to MAX_BPF_STACK_JIT bytes.
 * Its prologue, epilogue and tail call sequences must encode such frame
 * sizes and a private stack must be sized from the program's depth. The
 * budget is only granted alongside bpf_jit_supports_subprog_tailcalls(),
 * whose tail calls land before the target sets up its own frame; see
 * bpf_prog_stack_limit().
 */
bool __weak bpf_jit_supports_large_stack(void)
{
	return false;
}

void __weak arch_bpf_stack_walk(bool (*consume_fn)(void *cookie, u64 ip, u64 sp, u64 bp), void *cookie)
{
}

bool __weak bpf_jit_supports_timed_may_goto(void)
{
	return false;
}

bool __weak bpf_jit_supports_may_goto_insn(void)
{
	return false;
}

u64 __weak arch_bpf_timed_may_goto(void)
{
	return 0;
}

static noinline void bpf_prog_report_may_goto_violation(void)
{
#ifdef CONFIG_BPF_SYSCALL
	struct bpf_stream_stage ss;
	struct bpf_prog *prog;

	prog = bpf_prog_find_from_stack();
	if (!prog)
		return;
	bpf_stream_stage(ss, prog, BPF_STDERR, ({
		bpf_stream_printk(ss, "ERROR: Timeout detected for may_goto instruction\n");
		bpf_stream_dump_stack(ss);
	}));
#endif
}

/* The atomic insn at @ip took a fault and is skipped */
void bpf_prog_report_misaligned(unsigned long ip)
{
#ifdef CONFIG_BPF_SYSCALL
	struct bpf_stream_stage ss;
	struct bpf_prog *prog;

	guard(rcu)();
	prog = bpf_prog_ksym_find(ip);
	if (!prog)
		return;
	prog = bpf_prog_find_main(prog);
	bpf_stream_stage(ss, prog, BPF_STDERR, ({
		bpf_stream_printk(ss, "ERROR: Misaligned or invalid atomic access\n");
		bpf_stream_dump_stack(ss);
	}));
#endif
}

/* Called by a recursive subprog that finds no room, see bpf_insert_recursion_checks() */
u64 bpf_prog_report_recursion(void)
{
#ifdef CONFIG_BPF_SYSCALL
	struct bpf_stream_stage ss;
	struct bpf_prog *prog;

	prog = bpf_prog_find_from_stack();
	/* The calls that follow get here too. One report is enough until user space reads it. */
	if (!prog || atomic_read(&prog->aux->stream[BPF_STDERR - 1]->capacity))
		return 0;
	bpf_stream_stage(ss, prog, BPF_STDERR, ({
		bpf_stream_printk(ss, "ERROR: No room in the stack for a call of a recursive function\n");
		bpf_stream_dump_stack(ss);
	}));
#endif
	return 0;
}

/*
 * Tell the struct_ops that its program was cancelled. A landing pad that ends the program with
 * exit calls this after all frames have released what they held. Only a program of a struct_ops
 * that has ->cancelled() gets the call, see pad_reports() in pads.c. It runs in the context of the
 * program, with the locks of the kernel code that called the program.
 */
BPF_CALL_1(bpf_prog_report_cancelled, struct bpf_prog_aux *, aux)
{
	aux->st_ops->cancelled(aux->prog);
	return 0;
}

/*
 * Tell the struct_ops that its program was cancelled, where cancel_exit returns to the kernel.
 * bpf_cancel_target() of a JIT calls this when it finds no cancel_goto and no unwind label of a
 * helper at the return address of the frame, and that address is in no program. The frame is an
 * async callback that may also have callers in the program. Its landing pads end in cancel_exit
 * for every caller, so they cannot make the call, see pad_reports() in pads.c. Together with
 * bpf_prog_report_cancelled(), a cancellation that ends a program calls ->cancelled() exactly once.
 *
 * @ip is in the code that asked. If that is a helper, in bpf_unwind_leave(), nothing is done. An
 * unwind_exit of the program that returns to the kernel does not get here: the program chose that
 * way out, as it chooses exit. Kernel code that calls a program with bpf_call_cb() and does not
 * pass a cancellation on has to call ->cancelled() itself.
 */
void bpf_prog_cancelled_to_kernel(unsigned long ip)
{
	const struct bpf_struct_ops *st_ops;
	struct bpf_prog *prog;

	scoped_guard(rcu)
		prog = bpf_prog_ksym_find(ip);
	if (!prog)
		return;
	/* The frame keeps the program alive. The struct_ops is that of the main program. */
	prog = prog->aux->main_prog_aux->prog;
	st_ops = prog->aux->st_ops;
	if (st_ops && st_ops->cancelled)
		st_ops->cancelled(prog);
}

/* The count in @state ran out. Bit 1 of the state is 2^22 ns. The time slice is 256 ms. */
u64 bpf_may_goto_slowpath(u64 state)
{
	u32 mask = BPF_MAY_GOTO_CNT_ONE - 1, start = state & mask, now;

	if (state & BPF_MAY_GOTO_EXPIRED)
		return BPF_MAY_GOTO_EXPIRED;
	now = (ktime_get_mono_fast_ns() >> 22 << 1) & mask;
	if (!start)
		return BPF_MAY_GOTO_INIT_STATE | now;
	/* Both times are rounded down. The clock of another cpu can be one step behind. */
	if (((now - start + 2) & mask) < (((NSEC_PER_SEC / 4) >> 22) + 3) << 1)
		return BPF_MAY_GOTO_INIT_STATE | start;
	bpf_prog_report_may_goto_violation();
	return BPF_MAY_GOTO_EXPIRED;
}

/* A report is too slow for BPF_MAX_TIMED_LOOPS trips. The next may_goto reads the clock. */
void bpf_may_goto_clear_cnt(const struct bpf_prog *prog)
{
	if (prog->aux->main_prog_aux->has_may_goto)
		current->bpf_may_goto_state &= BPF_MAY_GOTO_CNT_ONE - 1;
}

/* for configs without MMU or 32-bit */
__weak const struct bpf_map_ops arena_map_ops;
__weak u64 bpf_arena_get_user_vm_start(struct bpf_arena *arena)
{
	return 0;
}
__weak u64 bpf_arena_get_kern_vm_start(struct bpf_arena *arena)
{
	return 0;
}

__weak int bpf_arena_stack_init(struct bpf_arena *arena)
{
	return -EOPNOTSUPP;
}

__weak void __percpu *bpf_arena_stack_percpu(struct bpf_arena *arena)
{
	return NULL;
}

__weak u64 bpf_arena_stack_get(struct bpf_prog_aux *aux, u64 busy)
{
	return 0;
}

__weak void bpf_arena_stack_put(struct bpf_prog_aux *aux, u32 base)
{
}

#ifdef CONFIG_BPF_SYSCALL
__weak bool bpf_arena_handle_page_fault(unsigned long addr, bool is_write,
					unsigned long fault_ip)
{
	return false;
}

static int __init bpf_global_ma_init(void)
{
	int ret;

	ret = bpf_mem_alloc_init(&bpf_global_ma, 0, false);
	bpf_global_ma_set = !ret;
	return ret;
}
late_initcall(bpf_global_ma_init);
#endif

DEFINE_STATIC_KEY_FALSE(bpf_stats_enabled_key);
EXPORT_SYMBOL(bpf_stats_enabled_key);

/* All definitions of tracepoints related to BPF. */
#define CREATE_TRACE_POINTS
#include <linux/bpf_trace.h>

EXPORT_TRACEPOINT_SYMBOL_GPL(xdp_exception);
EXPORT_TRACEPOINT_SYMBOL_GPL(xdp_bulk_tx);

#ifdef CONFIG_BPF_SYSCALL

void bpf_get_linfo_source(struct btf *btf, const struct bpf_line_info *linfo,
			  struct bpf_linfo_source *src)
{
	src->file = kbasename(btf_name_by_offset(btf, linfo->file_name_off));
	src->line = btf_name_by_offset(btf, linfo->line_off);
	src->file_name_off = linfo->file_name_off;
	src->line_num = BPF_LINE_INFO_LINE_NUM(linfo->line_col);
	src->line_col = BPF_LINE_INFO_LINE_COL(linfo->line_col);
}

const struct bpf_line_info *bpf_find_linfo(const struct bpf_prog *prog, u32 insn_off)
{
	const struct bpf_line_info *linfo;
	u32 nr_linfo;
	int l, r, m;

	nr_linfo = prog->aux->nr_linfo;
	if (!nr_linfo || insn_off >= prog->len)
		return NULL;

	linfo = prog->aux->linfo;
	/* Loop invariant: linfo[l].insn_off <= insns_off.
	 * linfo[0].insn_off == 0 which always satisfies above condition.
	 * Binary search is searching for rightmost linfo entry that satisfies
	 * the above invariant, giving us the desired record that covers given
	 * instruction offset.
	 */
	l = 0;
	r = nr_linfo - 1;
	while (l < r) {
		/* (r - l + 1) / 2 means we break a tie to the right, so if:
		 * l=1, r=2, linfo[l].insn_off <= insn_off, linfo[r].insn_off > insn_off,
		 * then m=2, we see that linfo[m].insn_off > insn_off, and so
		 * r becomes 1 and we exit the loop with correct l==1.
		 * If the tie was broken to the left, m=1 would end us up in
		 * an endless loop where l and m stay at 1 and r stays at 2.
		 */
		m = l + (r - l + 1) / 2;
		if (linfo[m].insn_off <= insn_off)
			l = m;
		else
			r = m - 1;
	}

	return &linfo[l];
}

int bpf_prog_get_file_line(struct bpf_prog *prog, unsigned long ip, const char **filep,
			   const char **linep, int *nump)
{
	struct bpf_linfo_source src;
	int idx = -1, insn_start, insn_end, len;
	struct bpf_line_info *linfo;
	void **jited_linfo;
	struct btf *btf;
	int nr_linfo;

	btf = prog->aux->btf;
	linfo = prog->aux->linfo;
	jited_linfo = prog->aux->jited_linfo;

	if (!btf || !linfo || !jited_linfo)
		return -EINVAL;
	len = prog->aux->func ? prog->aux->func[prog->aux->func_idx]->len : prog->len;

	linfo = &prog->aux->linfo[prog->aux->linfo_idx];
	jited_linfo = &prog->aux->jited_linfo[prog->aux->linfo_idx];

	insn_start = linfo[0].insn_off;
	insn_end = insn_start + len;
	nr_linfo = prog->aux->nr_linfo - prog->aux->linfo_idx;

	for (int i = 0; i < nr_linfo &&
	     linfo[i].insn_off >= insn_start && linfo[i].insn_off < insn_end; i++) {
		if (jited_linfo[i] >= (void *)ip)
			break;
		idx = i;
	}

	if (idx == -1)
		return -ENOENT;

	bpf_get_linfo_source(btf, &linfo[idx], &src);
	while (isspace(*src.line))
		src.line++;
	if (filep)
		*filep = src.file;
	if (linep)
		*linep = src.line;
	if (nump)
		*nump = src.line_num;
	return 0;
}

struct walk_stack_ctx {
	struct bpf_prog *prog;
	bool async_cb;
};

static bool find_from_stack_cb(void *cookie, u64 ip, u64 sp, u64 bp)
{
	struct walk_stack_ctx *ctxp = cookie;
	struct bpf_prog *prog;

	/*
	 * The RCU read lock is held to safely traverse the latch tree, but we
	 * don't need its protection when accessing the prog, since it has an
	 * active stack frame on the current stack trace, and won't disappear.
	 */
	rcu_read_lock();
	prog = bpf_prog_ksym_find(ip);
	rcu_read_unlock();
	/* What an async callback has interrupted did not call it */
	if (!prog)
		return !ctxp->async_cb;
	if (ctxp->prog && ctxp->prog->aux != prog->aux->main_prog_aux)
		return false;
	/* Make sure we return the main prog if we found a subprog */
	ctxp->prog = READ_ONCE(prog->aux->entry) ?: prog->aux->main_prog_aux->prog;
	ctxp->async_cb = prog->aux->async_cb;
	return ctxp->prog->aux->entry_cnt;
}

static struct bpf_prog *find_from_stack(struct bpf_prog *prog)
{
	struct walk_stack_ctx ctx = { prog };

	arch_bpf_stack_walk(find_from_stack_cb, &ctx);
	return ctx.prog;
}

struct bpf_prog *bpf_prog_find_from_stack(void)
{
	return find_from_stack(NULL);
}

/* The code of @prog runs. For which entry? It's the owner if there is none in the stack */
struct bpf_prog *bpf_prog_find_main(const struct bpf_prog *prog)
{
	struct bpf_prog *owner = prog->aux->main_prog_aux->prog;

	return owner->aux->entry_cnt ? find_from_stack(owner) : owner;
}

#endif
