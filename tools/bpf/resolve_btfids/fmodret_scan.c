// SPDX-License-Identifier: GPL-2.0-only
/*
 * Find the errors which a function of an image returns, in the machine code:
 * the constants -MAX_ERRNO..-1 which an instruction loads into a register and
 * which copies may carry from there to the return value register at a return.
 *
 * This file brings the function into the form which the analysis in text_flow.c
 * takes, and collects the results.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/bits.h>

#include "fmodret_scan.h"
#include "text_flow.h"

#define MAX_ERRNO	4095
#define MAX_SUBFUNCS	3
/* More gain little, and each takes the address space of a stack and of a malloc arena */
#define MAX_THREADS	8

static int cmp_func(const void *va, const void *vb)
{
	const struct func *a = va, *b = vb;

	return a->addr > b->addr ? 1 : a->addr < b->addr ? -1 : 0;
}

/* Of two names for ADDR always the same one is found */
struct func *scan_func_at(const struct scan *s, uint64_t addr)
{
	const struct func key = { .addr = addr };

	return bsearch(&key, s->funcs, s->img->nr_funcs, sizeof(key), cmp_func);
}

void scan_set_proto(struct scan *s, const struct image_func *f, unsigned int pointers,
		    const struct btf_type *proto)
{
	struct func *callee = scan_func_at(s, f->addr);
	unsigned int i;

	callee->sym = f;
	callee->proto = proto;
	callee->pointers = 0;
	for (i = 0; i < s->flow.arch->nr_args; i++)
		if (pointers & BIT(i))
			callee->pointers |= BIT(s->flow.arch->args[i]);
}

/* Append the instructions of SIZE bytes at ADDR */
static int decode(struct scan *s, uint64_t addr, uint64_t size)
{
	struct text_flow *flow = &s->flow;
	const unsigned char *code;
	uint64_t off;
	size_t avail;

	code = image_bytes(s->img, addr, &avail);
	if (!code || avail < size)
		return -EINVAL;
	for (off = 0; off < size; off += flow->insns[flow->nr_insns++].len) {
		const struct image_reloc *reloc;
		const struct func *callee;
		struct text_insn *insn;

		if (flow->nr_insns == s->max_insns) {
			size_t max = s->max_insns ? 2 * s->max_insns : 1024;
			struct text_facts *facts = realloc(flow->facts, max * sizeof(*facts));
			struct text_reach *reach;

			if (!facts)
				return -ENOMEM;
			flow->facts = facts;
			reach = realloc(flow->reach, max * sizeof(*reach));
			if (!reach)
				return -ENOMEM;
			flow->reach = reach;
			insn = realloc(flow->insns, max * sizeof(*insn));
			if (!insn)
				return -ENOMEM;
			flow->insns = insn;
			s->max_insns = max;
		}
		insn = &flow->insns[flow->nr_insns];
		if (flow->arch->decode(code + off, size - off, addr + off, insn) < 0)
			return -EINVAL;
		insn->addr = addr + off;

		if (insn->kind < TEXT_BRANCH || !insn->imm)
			continue;
		/* The field is relative to its own address, and 0 in a relocatable file */
		reloc = image_reloc(s->img, insn->addr, insn->len);
		if (reloc)
			insn->imm += reloc->target - reloc->addr;
		if (insn->kind == TEXT_BRANCH && insn->imm == s->return_thunk)
			insn->kind = TEXT_RETURN;
		/* ftrace makes it a nop when the kernel boots */
		if (insn->kind == TEXT_CALL && insn->imm == s->entry_hook) {
			insn->kind = TEXT_OTHER;
			insn->nop = true;
		}
		if (insn->kind != TEXT_CALL)
			continue;
		callee = scan_func_at(s, insn->imm);
		if (callee && returns_void(callee))
			insn->pointers = callee->pointers;
	}
	return 0;
}

static int cmp_addr(const void *va, const void *vb)
{
	const struct image_func * const *a = va, * const *b = vb;

	return (*a)->addr > (*b)->addr ? 1 : (*a)->addr < (*b)->addr ? -1 : 0;
}

/*
 * Decode F and its cold subfunctions: compilers move unlikely blocks of F to a
 * symbol of their own, F.cold or F.__part.1. By name they follow F.
 */
static int decode_func(struct scan *s, const struct image_func *f)
{
	const struct image_func *funcs[1 + MAX_SUBFUNCS] = { f }, *g;
	const struct image_func *end = s->img->funcs + s->img->nr_funcs;
	size_t len = strlen(f->name);
	unsigned int nr = 1, i;
	int err = 0;

	for (g = f + 1; g < end && !strncmp(g->name, f->name, len) && g->name[len] == '.'; g++)
		if (nr <= MAX_SUBFUNCS &&
		    (!strncmp(g->name + len, ".cold", 5) || !strncmp(g->name + len, ".__part.", 8)))
			funcs[nr++] = g;
	qsort(funcs, nr, sizeof(*funcs), cmp_addr);
	s->flow.nr_insns = 0;
	for (i = 0; !err && i < nr; i++)
		err = decode(s, funcs[i]->addr, funcs[i]->size);
	return err;
}

/*
 * ftrace, and with it a BPF trampoline, attaches to a function through the nop
 * which the compiler leaves at ENTRY, or behind a landing pad: endbr64 and bti c
 * have 4 bytes.
 */
static bool has_entry_nop(const struct text_flow *flow, uint64_t entry)
{
	u32 i;

	for (i = 0; i < flow->nr_insns; i++)
		if (flow->insns[i].nop && flow->insns[i].addr - entry <= 4)
			return true;
	return false;
}

/* The return value register may hold V */
static int add_value(struct func *f, int64_t v)
{
	int64_t *values;
	size_t i;

	if ((int32_t)v < -MAX_ERRNO || (int32_t)v >= 0)
		return 0;
	for (i = 0; i < f->nr_values; i++)
		if (f->values[i] == v)
			return 0;
	values = realloc(f->values, (f->nr_values + 1) * sizeof(*values));
	if (!values)
		return -ENOMEM;
	f->values = values;
	f->values[f->nr_values++] = v;
	return 0;
}

static int analyze_func(struct scan *s, struct func *f)
{
	const struct text_flow *flow = &s->flow;
	int err = decode_func(s, f->sym);
	u32 i;

	if (err)
		return err;
	if (!has_entry_nop(flow, f->addr))
		return 0;
	s->flow.entry = f->addr;
	s->flow.args = f->pointers;
	text_flow_fold(&s->flow);
	text_flow_solve(&s->flow);

	for (i = 0; i < flow->nr_insns && !err; i++) {
		const struct text_insn *insn = &flow->insns[i];
		uint64_t imm[2] = { insn->imm, insn->imm2 };
		struct text_facts out;
		unsigned int n;

		if (insn->kind != TEXT_MOV_IMM && insn->kind != TEXT_SELECT_IMM)
			continue;
		/* -EINPROGRESS of the kernel, not of the build host */
		f->async |= (int32_t)imm[0] == -115 || (int32_t)imm[1] == -115;
		if (flow->reach[i].path == TEXT_EFFECT_PATH)
			continue;
		out = text_flow_out(flow, i);
		for (n = 0; n < 2 && !err; n++) {
			if (out.same & BIT(insn->dst))
				err = add_value(f, imm[n]);
			if (!err && out.zext & BIT(insn->dst))
				err = add_value(f, (uint32_t)imm[n]);
			if (!err && out.sext & BIT(insn->dst))
				err = add_value(f, (int32_t)imm[n]);
		}
	}
	return err;
}

/* A thread writes only to the functions which it takes, so their order does not matter */
static void *scan_thread(void *arg)
{
	struct scan s = *(struct scan *)arg;
	size_t i;

	while ((i = __atomic_fetch_add(s.next_func, 1, __ATOMIC_RELAXED)) < s.img->nr_funcs) {
		struct func *f = &s.funcs[i];

		if (f->proto && !returns_void(f))
			f->err = analyze_func(&s, f);
	}
	free(s.flow.insns);
	free(s.flow.facts);
	free(s.flow.reach);
	return NULL;
}

int scan_run(struct scan *s)
{
	pthread_t threads[MAX_THREADS];
	int nr_threads = 1, n;
	size_t next_func = 0;
	cpu_set_t cpus;
	struct func *f;

	/* The build waits for vmlinux, while make does the modules in parallel */
	if (!s->img->relocatable && !sched_getaffinity(0, sizeof(cpus), &cpus))
		nr_threads = CPU_COUNT(&cpus);
	s->next_func = &next_func;
	/* This one is thread 0. If another one does not start it only takes longer */
	for (n = 1; n < nr_threads && n < MAX_THREADS; n++)
		if (pthread_create(&threads[n], NULL, scan_thread, s))
			break;
	scan_thread(s);
	while (--n)
		pthread_join(threads[n], NULL);
	s->next_func = NULL;

	for_each_func(s, f)
		if (f->err == -ENOMEM)
			return f->err;
	return 0;
}

int scan_func(struct scan *s, const struct image_func *sym, const int64_t **values, bool *async)
{
	const struct func *f = scan_func_at(s, sym->addr);

	*values = f->values;
	*async = f->async;
	return f->err ?: (int)f->nr_values;
}

struct scan *scan_open(const struct image *img)
{
	struct scan *s = calloc(1, sizeof(*s));
	GElf_Ehdr ehdr;
	size_t i;

	if (!s || !gelf_getehdr(img->elf, &ehdr))
		goto err;
	s->flow.arch = text_arch_init(ehdr.e_machine);
	if (!s->flow.arch) {
		fprintf(stderr, "FAILED: no decoder for the code of ELF machine %u\n", ehdr.e_machine);
		goto err;
	}
	s->img = img;
	if (s->flow.arch->return_thunk)
		s->return_thunk = image_symbol(img, s->flow.arch->return_thunk);
	if (s->flow.arch->entry_hook)
		s->entry_hook = image_symbol(img, s->flow.arch->entry_hook);
	s->funcs = calloc(img->nr_funcs, sizeof(*s->funcs));
	if (!s->funcs)
		goto err;
	for (i = 0; i < img->nr_funcs; i++)
		s->funcs[i] = (struct func){ .addr = img->funcs[i].addr, .sym = &img->funcs[i] };
	qsort(s->funcs, img->nr_funcs, sizeof(*s->funcs), cmp_func);
	return s;
err:
	free(s);
	return NULL;
}

void scan_close(struct scan *s)
{
	struct func *f;

	if (!s)
		return;
	for_each_func(s, f)
		free(f->values);
	free(s->funcs);
	free(s);
}
