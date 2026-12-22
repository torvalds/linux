// SPDX-License-Identifier: GPL-2.0-only
/* x86-64 for text_mc.cpp */

#include <elf.h>
#include <linux/bits.h>

#include "text_mc.h"

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11 };

#define I	MC_IMPLICIT
/* From operand N on: base, scale, index, displacement. The index and the segment are ignored */
#define MEM(n)	ADDRESS(n, n + 3, 1)

static const struct mc_pattern x86_patterns[] = {
	/* A 64-bit immediate, MOV64ri, may be a runtime constant, which the kernel patches */
	{ "MOV32ri",		TEXT_MOV_IMM, .imm = 1 },
	{ "MOV64ri32",		TEXT_MOV_IMM, .imm = 1 },
	{ "OR32ri8",		TEXT_MOV_IMM, .imm = 2, .predicates = { IMM(2, -1) } },
	{ "OR64ri8",		TEXT_MOV_IMM, .imm = 2, .predicates = { IMM(2, -1) } },
	{ "XOR32rr",		TEXT_MOV_IMM, VALUE(0), .predicates = { SAME_REG(1, 2) } },
	{ "MOV32rr",		TEXT_MOV, .src = 1 },
	{ "MOV64rr",		TEXT_MOV, .src = 1 },
	{ "MOVSX64rr32",	TEXT_SEXT32, .src = 1 },
	{ "CDQE",		TEXT_SEXT32, .dst = I, .src = I },
	{ "CMOV32rr",		TEXT_SELECT, .src = 2, .src2 = 1 },
	{ "CMOV64rr",		TEXT_SELECT, .src = 2, .src2 = 1 },
	/* All bits of the result are equal */
	{ "SBB32rr",		TEXT_MOV_IMM, VALUE(-1), .or_zero = true, .predicates = { SAME_REG(1, 2) } },
	{ "SBB64rr",		TEXT_MOV_IMM, VALUE(-1), .or_zero = true, .predicates = { SAME_REG(1, 2) } },
	{ "SAR32ri",		TEXT_MOV_IMM, VALUE(-1), .or_zero = true, .predicates = { IMM(2, 31) } },
	{ "AND32ri8",		TEXT_ALU_IMM, .src = 1, .imm = 2, .op = TEXT_AND },
	{ "AND64ri8",		TEXT_ALU_IMM, .src = 1, .imm = 2, .op = TEXT_AND },
	{ "SUB32ri8",		TEXT_ALU_IMM, .src = 1, .imm = 2, .op = TEXT_SUB },
	{ "SUB64ri8",		TEXT_ALU_IMM, .src = 1, .imm = 2, .op = TEXT_SUB },
	{ "NOT32r",		TEXT_ALU_IMM, .src = 1, .op = TEXT_XOR, VALUE(-1) },
	{ "AND32rr",		TEXT_AND_REG, .src = 2, VALUE(0) },
	/* The compares of IS_ERR() */
	{ "CMP64ri32",		TEXT_CMP_IMM, .imm = 1 },
	{ "CMP64i32",		TEXT_CMP_IMM, .dst = I, .src = I },
	/* The compares with 0 and with an error, and what depends on them */
	{ "CMP64ri8",		TEXT_CMP_IMM, .imm = 1 },
	{ "CMP32ri8",		TEXT_CMP_IMM, .imm = 1 },
	{ "CMP32ri",		TEXT_CMP_IMM, .imm = 1 },
	{ "CMP32i32",		TEXT_CMP_IMM, .dst = I, .src = I },
	{ "TEST32rr",		TEXT_CMP_IMM, VALUE(0), .predicates = { SAME_REG(0, 1) } },
	{ "TEST64rr",		TEXT_CMP_IMM, VALUE(0), .predicates = { SAME_REG(0, 1) } },
	{ "JCC_1", COND(1) }, { "JCC_4", COND(1) },
	{ "CMOV32rr", COND(3) }, { "CMOV64rr", COND(3) },
	{ "MOV32rm", MEM(1) }, { "MOV64rm", MEM(1) }, { "MOVSX64rm32", MEM(1) },
	{ "MOV32mr", MEM(0) }, { "MOV64mr", MEM(0) },
	{ "MOV32mi", MEM(0) }, { "MOV64mi32", MEM(0) },
	{ "MOV8mr", MEM(0) }, { "MOV16mr", MEM(0) }, { "MOV8mi", MEM(0) }, { "MOV16mi", MEM(0) },
	{ "CALL64m", MEM(0) }, { "JMP64m", MEM(0) }, { "LEA64r", MEM(1) },
	{ "ADD64ri8", ADDRESS(1, 2, 1) }, { "ADD64ri32", ADDRESS(1, 2, 1) },
	{ "LOCK_PREFIX",	TEXT_OTHER },
	{ "NOOPL",		TEXT_OTHER, .nop = true },
	{ "NOOPW",		TEXT_OTHER, .nop = true },
	/* A rep prefix is not a part of the MCInst */
	{ "STOSQ",		TEXT_OTHER, .defs = BIT(RCX) },
	{ "RET64",		TEXT_RETURN },
	{}
};

#define T(code, insn_kind, ...)	{ code, { .kind = insn_kind, __VA_ARGS__ } }
#define IMMS(a, b)		.imm = a, .imm2 = b
#define SRC(reg)		.src = reg, .src2 = reg

/* Each kind of pattern, and what must not match it */
static const struct mc_test x86_tests[] = {
	T("b8 ea ff ff ff",	  TEXT_MOV_IMM, .is32 = true, IMMS(0xffffffea, 0xffffffea)), /* mov $-22, %eax */
	T("48 c7 c3 ea ff ff ff", TEXT_MOV_IMM, .dst = RBX, IMMS(-22, -22)),	/* mov $-22, %rbx */
	T("83 c8 ff",		  TEXT_MOV_IMM, .is32 = true, IMMS(0xffffffff, 0xffffffff)), /* or $-1, %eax */
	T("48 83 c8 ff",	  TEXT_MOV_IMM, IMMS(-1, -1)),			/* or $-1, %rax */
	T("83 c8 f0",		  TEXT_OTHER, .defs = BIT(RAX)),		/* or $-16, %eax */
	T("48 83 c8 f0",	  TEXT_OTHER, .defs = BIT(RAX)),		/* or $-16, %rax */
	T("31 c0",		  TEXT_MOV_IMM, .is32 = true),			/* xor %eax, %eax */
	T("19 c0",		  TEXT_MOV_IMM, .is32 = true, IMMS(0xffffffff, 0)),	/* sbb %eax, %eax */
	T("48 19 c0",		  TEXT_MOV_IMM, IMMS(-1, 0)),			/* sbb %rax, %rax */
	T("19 d8",		  TEXT_OTHER, .defs = BIT(RAX)),		/* sbb %ebx, %eax */
	T("48 19 d8",		  TEXT_OTHER, .defs = BIT(RAX)),		/* sbb %rbx, %rax */
	T("c1 f8 1f",		  TEXT_MOV_IMM, .is32 = true, IMMS(0xffffffff, 0)),	/* sar $31, %eax */
	T("c1 f8 1e",		  TEXT_OTHER, .defs = BIT(RAX)),		/* sar $30, %eax */
	T("89 d8",		  TEXT_MOV, .is32 = true, SRC(RBX)),		/* mov %ebx, %eax */
	T("4c 89 e0",		  TEXT_MOV, SRC(12)),				/* mov %r12, %rax */
	T("48 63 c3",		  TEXT_SEXT32, SRC(RBX)),			/* movslq %ebx, %rax */
	T("48 98",		  TEXT_SEXT32, SRC(RAX)),			/* cltq */
	T("0f 44 c3",		  TEXT_SELECT, .is32 = true, .src = RBX, .src2 = RAX),	/* cmove %ebx, %eax */
	T("48 0f 44 c3",	  TEXT_SELECT, .src = RBX, .src2 = RAX),	/* cmove %rbx, %rax */
	T("83 e3 f2",		  TEXT_ALU_IMM, .is32 = true, .dst = RBX, SRC(RBX), .op = TEXT_AND, IMMS(0xfffffff2, 0xfffffff2)), /* and $-14, %ebx */
	T("48 83 e3 f2",	  TEXT_ALU_IMM, .dst = RBX, SRC(RBX), .op = TEXT_AND, IMMS(-14, -14)),	/* and $-14, %rbx */
	T("83 eb 0e",		  TEXT_ALU_IMM, .is32 = true, .dst = RBX, SRC(RBX), .op = TEXT_SUB, IMMS(14, 14)), /* sub $14, %ebx */
	T("48 83 eb 0e",	  TEXT_ALU_IMM, .dst = RBX, SRC(RBX), .op = TEXT_SUB, IMMS(14, 14)),	/* sub $14, %rbx */
	T("f7 d0",		  TEXT_ALU_IMM, .is32 = true, .op = TEXT_XOR, IMMS(0xffffffff, 0xffffffff)), /* not %eax */
	T("48 81 fd 01 f0 ff ff", TEXT_CMP_IMM, SRC(RBP), IMMS(-4095, -4095)),	/* cmp $-4095, %rbp */
	T("48 3d 00 f0 ff ff",	  TEXT_CMP_IMM, IMMS(-4096, -4096)),		/* cmp $-4096, %rax */
	T("48 83 f8 fe",	  TEXT_CMP_IMM, IMMS(-2, -2)),			/* cmp $-2, %rax */
	T("85 db",		  TEXT_CMP_IMM, .is32 = true, SRC(RBX)),	/* test %ebx, %ebx */
	T("85 d8",		  TEXT_OTHER),					/* test %ebx, %eax */
	T("79 fe",		  TEXT_COND_BRANCH, .cond = ~TEXT_LT, .imm = MC_TEST_ADDR), /* jns */
	T("48 0f 42 c3",	  TEXT_SELECT, .cond = TEXT_BELOW, .src = RBX),	/* cmovb %rbx, %rax */
	T("89 44 24 0c",	  TEXT_OTHER, .base = BIT(RSP), .off = 12, .store = true), /* mov %eax, 12(%rsp) */
	T("8b 45 f4",		  TEXT_OTHER, .base = BIT(RBP), .off = -12, .defs = BIT(RAX)), /* mov -12(%rbp), %eax */
	T("f0",			  TEXT_OTHER),					/* lock */
	T("0f 1f 44 00 00",	  TEXT_OTHER, .nop = true),			/* nopl 0x0(%rax,%rax,1) */
	T("66 0f 1f 44 00 00",	  TEXT_OTHER, .nop = true),			/* nopw 0x0(%rax,%rax,1) */
	T("f3 48 ab",		  TEXT_OTHER, .defs = BIT(RCX) | BIT(RDI)),	/* rep stosq */
	/* hasUnmodeledSideEffects() */
	T("f3 48 a5",		  TEXT_OTHER, .defs = TEXT_ALL_REGS),		/* rep movsq */
	T("0f 05",		  TEXT_OTHER, .defs = TEXT_ALL_REGS),		/* syscall */
	T("0f 0b",		  TEXT_OTHER, .defs = TEXT_ALL_REGS, .trap = true),	/* ud2 */
	/* A write of these which is missed would change the errors of a function in some kernel */
	T("31 d8",		  TEXT_OTHER, .defs = BIT(RAX)),		/* xor %ebx, %eax */
	T("8b 03",		  TEXT_OTHER, .defs = BIT(RAX)),		/* mov (%rbx), %eax */
	T("48 8b 03",		  TEXT_OTHER, .defs = BIT(RAX)),		/* mov (%rbx), %rax */
	T("8d 04 1b",		  TEXT_OTHER, .defs = BIT(RAX)),		/* lea (%rbx,%rbx), %eax */
	T("03 03",		  TEXT_OTHER, .defs = BIT(RAX)),		/* add (%rbx), %eax */
	T("83 c0 10",		  TEXT_OTHER, .defs = BIT(RAX)),		/* add $16, %eax */
	T("48 83 c0 10",	  TEXT_OTHER, .defs = BIT(RAX)),		/* add $16, %rax */
	T("05 00 01 00 00",	  TEXT_OTHER, .defs = BIT(RAX)),		/* add $256, %eax */
	T("81 c3 00 01 00 00",	  TEXT_OTHER, .defs = BIT(RBX)),		/* add $256, %ebx */
	T("48 81 c3 00 01 00 00", TEXT_OTHER, .defs = BIT(RBX)),		/* add $256, %rbx */
	T("29 d8",		  TEXT_OTHER, .defs = BIT(RAX)),		/* sub %ebx, %eax */
	T("21 d8",		  TEXT_AND_REG, .is32 = true, SRC(RBX)),	/* and %ebx, %eax */
	T("25 00 01 00 00",	  TEXT_OTHER, .defs = BIT(RAX)),		/* and $256, %eax */
	T("81 e3 00 01 00 00",	  TEXT_OTHER, .defs = BIT(RBX)),		/* and $256, %ebx */
	T("48 81 e3 00 01 00 00", TEXT_OTHER, .defs = BIT(RBX)),		/* and $256, %rbx */
	T("09 d8",		  TEXT_OTHER, .defs = BIT(RAX)),		/* or %ebx, %eax */
	T("48 63 03",		  TEXT_OTHER, .defs = BIT(RAX)),		/* movslq (%rbx), %rax */
	T("48 c1 e8 02",	  TEXT_OTHER, .defs = BIT(RAX)),		/* shr $2, %rax */
	T("48 c1 f8 3f",	  TEXT_OTHER, .defs = BIT(RAX)),		/* sar $63, %rax */
	T("0f 44 0b",		  TEXT_OTHER, .defs = BIT(RCX)),		/* cmove (%rbx), %ecx */
	T("48 0f 44 0b",	  TEXT_OTHER, .defs = BIT(RCX)),		/* cmove (%rbx), %rcx */
	T("83 d8 00",		  TEXT_OTHER, .defs = BIT(RAX)),		/* sbb $0, %eax */
	T("83 d0 00",		  TEXT_OTHER, .defs = BIT(RAX)),		/* adc $0, %eax */
	T("0f bd c3",		  TEXT_OTHER, .defs = BIT(RAX)),		/* bsr %ebx, %eax */
	T("48 0f bd c3",	  TEXT_OTHER, .defs = BIT(RAX)),		/* bsr %rbx, %rax */
	T("80 e3 01",		  TEXT_OTHER, .defs = BIT(RBX)),		/* and $1, %bl */
	T("48 0f c1 13",	  TEXT_OTHER, .defs = BIT(RDX)),		/* xadd %rdx, (%rbx) */
	/* What is read */
	T("48 8d 47 40",	  TEXT_OTHER, .defs = BIT(RAX), .uses = BIT(RDI)),	/* lea 0x40(%rdi), %rax */
	T("48 8b 47 40",	  TEXT_OTHER, .defs = BIT(RAX), .uses = BIT(RDI), .load = true), /* mov 0x40(%rdi), %rax */
	T("89 04 cb",		  TEXT_OTHER, .uses = BIT(RAX) | BIT(RBX) | BIT(RCX)),	/* mov %eax, (%rbx,%rcx,8) */
	T("50",			  TEXT_OTHER, .defs = BIT(RSP), .uses = BIT(RAX) | BIT(RSP)),	/* push %rax */
	/* The control flow */
	T("eb 10",		  TEXT_BRANCH, .imm = MC_TEST_ADDR + 0x12),	/* jmp */
	T("ff e0",		  TEXT_BRANCH),					/* jmp *%rax */
	T("0f 84 00 01 00 00",	  TEXT_COND_BRANCH, .imm = MC_TEST_ADDR + 0x106), /* je */
	T("e8 00 01 00 00",	  TEXT_CALL, .imm = MC_TEST_ADDR + 0x105),	/* call */
	T("c3",			  TEXT_RETURN),					/* ret */
	T("48 cf",		  TEXT_OTHER, .defs = TEXT_ALL_REGS),		/* iretq */
	{}
};

#define THUNK(reg)	"__x86_indirect_thunk_" #reg

const struct mc_arch mc_arch = {
	.arch = {
		.retval = RAX,
		.args = { RDI, RSI, RDX, RCX, R8, R9 },
		.nr_args = 6,
		.backfill_after_stack = true,
		.caller_saved = BIT(RAX) | BIT(RCX) | BIT(RDX) | BIT(RSI) | BIT(RDI) |
				BIT(R8) | BIT(R9) | BIT(R10) | BIT(R11),
		.stack_pointer = BIT(RSP),
		.return_thunk = "__x86_return_thunk",
		.indirect_thunks = {
			THUNK(rax), THUNK(rcx), THUNK(rdx), THUNK(rbx), NULL, THUNK(rbp),
			THUNK(rsi), THUNK(rdi), THUNK(r8), THUNK(r9), THUNK(r10), THUNK(r11),
			THUNK(r12), THUNK(r13), THUNK(r14), THUNK(r15),
		},
		.warn_thunk = "__SCT__WARN_trap",
		.entry_hook = "__fentry__",
	},
	.machine = EM_X86_64,
	.triple = "x86_64-unknown-linux-gnu",
	.features = "",
	.regs = "RAX RCX RDX RBX RSP RBP RSI RDI R8 R9 R10 R11 R12 R13 R14 R15",
	.regs32 = "EAX ECX EDX EBX ESP EBP ESI EDI R8D R9D R10D R11D R12D R13D R14D R15D",
	.flags_reg = "EFLAGS",
	/* o, b, e, be, s, p, l, le. The sign is tested after a compare with 0 */
	.conds = { 0, TEXT_BELOW, TEXT_EQ, TEXT_BELOW | TEXT_EQ, TEXT_LT, 0, TEXT_LT,
		   TEXT_LT | TEXT_EQ },
	.patterns = x86_patterns,
	.tests = x86_tests,
};
