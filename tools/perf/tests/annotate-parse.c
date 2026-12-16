// SPDX-License-Identifier: GPL-2.0
/*
 * Tests for the instruction operand parser behind 'perf annotate'.
 */
#include "tests.h"
#include "util/annotate.h"
#include "util/debug.h"
#include "util/disasm.h"

#include <elf.h>
#include <linux/compiler.h>
#include <linux/kernel.h>
#include <linux/zalloc.h>
#include <stdlib.h>
#include <string.h>

/* Just enough of an x86 arch for the parser: its e_machine and
 * the objdump syntax chars.
 */
static struct arch arch_x86 = {
	.name = "x86",
	.id.e_machine = EM_X86_64,
	.insn_suffix = "bwlq",
	.objdump = {
		.comment_char	= '#',
		.register_char	= '%',
		.memory_ref_char = '(',
		.imm_char	= '$',
	},
};

struct operand_case {
	const char *raw;
	const char *source;
	const char *target;
	bool source_multi_regs;
	bool target_multi_regs;
	const char *printed;
};

/* mov__scnprintf() renders source and target joined by a comma. */
#define OPS(_raw, _source, _target, _src_multi, _tgt_multi)		\
	{ .raw = _raw, .source = _source, .target = _target,		\
	  .source_multi_regs = _src_multi,				\
	  .target_multi_regs = _tgt_multi,				\
	  .printed = "mov  " _source "," _target }

#define OPS_P(_raw, _source, _target, _src_multi, _tgt_multi, _printed)	\
	{ .raw = _raw, .source = _source, .target = _target,		\
	  .source_multi_regs = _src_multi,				\
	  .target_multi_regs = _tgt_multi,				\
	  .printed = _printed }

static const struct operand_case mov_ops_cases[] = {
	/*
	 * Verbatim three-operand shapes from vmlinux first: the test
	 * aborts at the first failing case, so a pre-fix run prints the
	 * kernel failure. tpm1_get_timeouts.cold (tpm1-cmd.c) and
	 * hibernation_debug_sleep (hibernate.c, RIP-relative).
	 */
	OPS("$0x3e8,0x8a8(%rbx),%rax",	"$0x3e8,0x8a8(%rbx)",	"%rax",	false, false),
	OPS_P("$0x3e8,0x2a7366e(%rip),%ebx # 83c889c0 <pm_test_delay>",
	      "$0x3e8,0x2a7366e(%rip)", "%ebx", false, false,
	      "mov  $0x3e8,pm_test_delay,%ebx"),
	/* Two operands: split on the only separator. */
	OPS("%rax,%rbx",		"%rax",		"%rbx",			false, false),
	OPS("0x8(%rdx),%rax",		"0x8(%rdx)",	"%rax",			false, false),
	OPS("%rax,0x8(%rdx)",		"%rax",		"0x8(%rdx)",		false, false),
	/* SIB separators are not operand separators. */
	OPS("0x8(%rax,%rcx,4),%rdx",	"0x8(%rax,%rcx,4)",	"%rdx",		true,  false),
	OPS("%rdx,0x8(%rax,%rcx,4)",	"%rdx",		"0x8(%rax,%rcx,4)",	false, true),
	/*
	 * Three operands: the memory reference is a source even though it is
	 * not the first operand, and stays in the source slot with the others.
	 */
	OPS("$0x3e8,0x8(%rdx),%rax",		"$0x3e8,0x8(%rdx)",	"%rax",	false, false),
	OPS("$0x3e8,0x8(%rdx,%rcx,4),%rax",	"$0x3e8,0x8(%rdx,%rcx,4)", "%rax", true, false),
	/*
	 * A register operand after the memory reference is not part of its
	 * addressing mode: multi_regs counts only the regs inside the parens.
	 */
	OPS("0x8(%rdx),%xmm1,%xmm0",	"0x8(%rdx),%xmm1",	"%xmm0",	false, false),
	/* The symbol replaces only the RIP-relative operand. */
	OPS_P("0x1234(%rip),%xmm1,%xmm0 # 405000 <foo>",
	      "0x1234(%rip),%xmm1", "%xmm0", false, false,
	      "mov  foo,%xmm1,%xmm0"),
	OPS_P("$0x3e8,0x1234(%rip),%rax # 405000 <foo>",
	      "$0x3e8,0x1234(%rip)", "%rax", false, false,
	      "mov  $0x3e8,foo,%rax"),
	/*
	 * No memory reference, so multi_regs stays false even though the
	 * re-split left a comma here.
	 */
	OPS("$0x3e8,%rdx,%rax",		"$0x3e8,%rdx",	"%rax",			false, false),
	OPS("%ymm1,%ymm2,%ymm3",	"%ymm1,%ymm2",	"%ymm3",		false, false),
	/* Here the memory operand really is the destination: stays a store. */
	OPS("$0x4,%rax,0x8(%rbx)",	"$0x4,%rax",	"0x8(%rbx)",		false, false),
	/*
	 * GNU objdump and llvm-objdump differ on the space after the comma,
	 * both spellings parse the same.
	 */
	OPS("$0x3e8, 0x8(%rdx), %rax",	"$0x3e8,0x8(%rdx)",	"%rax",		false, false),
	OPS("0x8(%rdx), %rax",		"0x8(%rdx)",		"%rax",		false, false),
};

static int test__mov_ops_parse(struct test_suite *t __maybe_unused, int subtest __maybe_unused)
{
	for (size_t i = 0; i < ARRAY_SIZE(mov_ops_cases); i++) {
		const struct operand_case *c = &mov_ops_cases[i];
		struct ins_operands ops = { .raw = strdup(c->raw) };
		int err;

		TEST_ASSERT_VAL("out of memory", ops.raw != NULL);

		err = mov_ops.parse(&arch_x86, &ops, NULL, NULL);

		if (err == 0 && (!ops.source.raw || !ops.target.raw)) {
			pr_debug("FAILED %s: unparsed operand\n", c->raw);
			err = -1;
		}

		if (err == 0 && strcmp(ops.source.raw, c->source)) {
			pr_debug("FAILED %s: source \"%s\" != \"%s\"\n",
				 c->raw, ops.source.raw, c->source);
			err = -1;
		}

		if (err == 0 && strcmp(ops.target.raw, c->target)) {
			pr_debug("FAILED %s: target \"%s\" != \"%s\"\n",
				 c->raw, ops.target.raw, c->target);
			err = -1;
		}

		if (err == 0 && ops.source.multi_regs != c->source_multi_regs) {
			pr_debug("FAILED %s: source multi_regs %d != %d\n",
				 c->raw, ops.source.multi_regs, c->source_multi_regs);
			err = -1;
		}

		if (err == 0 && ops.target.multi_regs != c->target_multi_regs) {
			pr_debug("FAILED %s: target multi_regs %d != %d\n",
				 c->raw, ops.target.multi_regs, c->target_multi_regs);
			err = -1;
		}

		/* Printing must not depend on where the operand list was split. */
		if (err == 0) {
			char bf[256];
			struct ins ins = { .name = "mov" };

			mov__scnprintf(&ins, bf, sizeof(bf), &ops, 4);

			if (strcmp(bf, c->printed)) {
				pr_debug("FAILED %s: printed \"%s\" != \"%s\"\n",
					 c->raw, bf, c->printed);
				err = -1;
			}
		}

		zfree(&ops.source.raw);
		zfree(&ops.source.name);
		zfree(&ops.target.raw);
		zfree(&ops.target.name);
		free(ops.raw);

		TEST_ASSERT_VAL("wrong operand split", err == 0);
	}

	/* Unbalanced parens must fail the parse, not crash it. */
	{
		struct ins_operands ops = { .raw = strdup("((a),b,c") };
		int err;

		TEST_ASSERT_VAL("out of memory", ops.raw != NULL);
		err = mov_ops.parse(&arch_x86, &ops, NULL, NULL);
		zfree(&ops.source.raw);
		zfree(&ops.source.name);
		zfree(&ops.target.raw);
		zfree(&ops.target.name);
		free(ops.raw);
		TEST_ASSERT_VAL("unbalanced parens must not crash", err != 0);
	}

	return 0;
}

/*
 * A %gs: per-CPU operand that is not the first source operand must still
 * be located as a segment access, as it was when the re-split put it in
 * the target slot.
 */
static int test__mov_ops_gs_segment(struct test_suite *t __maybe_unused, int subtest __maybe_unused)
{
	struct e_machine_and_e_flags id = { .e_machine = EM_X86_64 };
	const struct arch *arch = arch__new_x86(&id, NULL);
	struct disasm_line dl;
	struct annotated_insn_loc loc;
	struct annotated_op_loc *src;
	int err;

	memset(&dl, 0, sizeof(dl));
	dl.ins.name = "imul";
	dl.ins.ops = &mov_ops;
	dl.ops.raw = strdup("$0x3e8,%gs:0x1234,%rax");

	/*
	 * Setup failures must not return early: TEST_ASSERT_VAL() would
	 * bypass the free((void *)arch) cleanup below.
	 */
	err = arch != NULL && arch->extract_op_location != NULL &&
	      dl.ops.raw != NULL ? 0 : -1;
	if (err == 0) {
		err = mov_ops.parse(arch, &dl.ops, NULL, NULL);
		if (err == 0)
			err = annotate_get_insn_location(arch, &dl, &loc);
	} else {
		pr_debug("FAILED no x86 arch, extract_op_location or out of memory\n");
	}

	/* arch__new_x86() with cpuid == NULL allocates only the struct. */
	free((void *)arch);

	src = &loc.ops[INSN_OP_SOURCE];
	if (err == 0 && (src->segment != INSN_SEG_X86_GS ||
			 src->offset != 0x1234 || !src->imm)) {
		pr_debug("FAILED %%gs segment: segment %d offset %#x imm %d\n",
			 src->segment, src->offset, src->imm);
		err = -1;
	}

	zfree(&dl.ops.source.raw);
	zfree(&dl.ops.source.name);
	zfree(&dl.ops.target.raw);
	zfree(&dl.ops.target.name);
	free(dl.ops.raw);

	TEST_ASSERT_VAL("wrong %gs segment location", err == 0);
	return 0;
}

/*
 * The three-operand re-split is x86-only: a non-x86 arch sharing
 * mov_ops (alpha/sparc) keeps the plain two-operand split. Give
 * the stub the x86 syntax chars under a sparc name so the test
 * pins the arch gate, not just the syntax chars.
 */
static struct arch arch_nonx86 = {
	.name = "sparc",
	.id.e_machine = EM_SPARCV9,
	.objdump = {
		.comment_char	= '#',
		.register_char	= '%',
		.memory_ref_char = '(',
		.imm_char	= '$',
	},
};

static int test__mov_ops_no_resplit_non_x86(struct test_suite *t __maybe_unused,
					    int subtest __maybe_unused)
{
	struct ins_operands ops = { .raw = strdup("$0x3e8,0x8(%rdx),%rax") };
	int err;

	TEST_ASSERT_VAL("out of memory", ops.raw != NULL);
	err = mov_ops.parse(&arch_nonx86, &ops, NULL, NULL);
	if (err == 0 && (strcmp(ops.source.raw, "$0x3e8") ||
			 strcmp(ops.target.raw, "0x8(%rdx),%rax"))) {
		pr_debug("FAILED non-x86 re-split: source \"%s\" target \"%s\"\n",
			 ops.source.raw, ops.target.raw);
		err = -1;
	}
	zfree(&ops.source.raw);
	zfree(&ops.source.name);
	zfree(&ops.target.raw);
	zfree(&ops.target.name);
	free(ops.raw);

	TEST_ASSERT_VAL("non-x86 arch must not re-split", err == 0);
	return 0;
}

static struct test_case tests__annotate_parse[] = {
	TEST_CASE("x86 mov_ops operand parsing", mov_ops_parse),
	TEST_CASE("x86 mov_ops %gs segment operand", mov_ops_gs_segment),
	TEST_CASE("non-x86 mov_ops keeps two-operand split", mov_ops_no_resplit_non_x86),
	{ .name = NULL, }
};

struct test_suite suite__annotate_parse = {
	.desc = "annotate instruction operand parsing",
	.test_cases = tests__annotate_parse,
};
