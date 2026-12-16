// SPDX-License-Identifier: GPL-2.0
#include <string.h>
#include <stdlib.h>
#include <linux/compiler.h>
#include <linux/ctype.h>
#include <linux/zalloc.h>
#include <assert.h>
#include <inttypes.h>
#include "../annotate-data.h"
#include "../debug.h"
#include "../disasm.h"
#include "../dso.h"
#include "../map.h"
#include "../string2.h" // strstarts
#include "../symbol.h"

/*
 * x86 instruction nmemonic table to parse disasm lines for annotate.
 * This table is searched twice - one for exact match and another for
 * match without a size suffix (b, w, l, q) in case of AT&T syntax.
 *
 * So this table should not have entries with the suffix unless it's
 * a complete different instruction than ones without the suffix.
 */
static const struct ins x86__instructions[] = {
	{ .name = "adc",	.ops = &mov_ops,  },
	{ .name = "add",	.ops = &mov_ops,  },
	{ .name = "addsd",	.ops = &mov_ops,  },
	{ .name = "and",	.ops = &mov_ops,  },
	{ .name = "andpd",	.ops = &mov_ops,  },
	{ .name = "andps",	.ops = &mov_ops,  },
	{ .name = "bsr",	.ops = &mov_ops,  },
	{ .name = "bt",		.ops = &mov_ops,  },
	{ .name = "btr",	.ops = &mov_ops,  },
	{ .name = "bts",	.ops = &mov_ops,  },
	{ .name = "call",	.ops = &call_ops, },
	{ .name = "cmovae",	.ops = &mov_ops,  },
	{ .name = "cmovbe",	.ops = &mov_ops,  },
	{ .name = "cmove",	.ops = &mov_ops,  },
	{ .name = "cmp",	.ops = &mov_ops,  },
	{ .name = "cmpxch",	.ops = &mov_ops,  },
	{ .name = "cmpxchg",	.ops = &mov_ops,  },
	{ .name = "cs",		.ops = &mov_ops,  },
	{ .name = "dec",	.ops = &dec_ops,  },
	{ .name = "divsd",	.ops = &mov_ops,  },
	{ .name = "divss",	.ops = &mov_ops,  },
	{ .name = "gs",		.ops = &mov_ops,  },
	{ .name = "imul",	.ops = &mov_ops,  },
	{ .name = "inc",	.ops = &dec_ops,  },
	{ .name = "ja",		.ops = &jump_ops, },
	{ .name = "jae",	.ops = &jump_ops, },
	{ .name = "jb",		.ops = &jump_ops, },
	{ .name = "jbe",	.ops = &jump_ops, },
	{ .name = "jc",		.ops = &jump_ops, },
	{ .name = "jcxz",	.ops = &jump_ops, },
	{ .name = "je",		.ops = &jump_ops, },
	{ .name = "jecxz",	.ops = &jump_ops, },
	{ .name = "jg",		.ops = &jump_ops, },
	{ .name = "jge",	.ops = &jump_ops, },
	{ .name = "jl",		.ops = &jump_ops, },
	{ .name = "jle",	.ops = &jump_ops, },
	{ .name = "jmp",	.ops = &jump_ops, },
	{ .name = "jna",	.ops = &jump_ops, },
	{ .name = "jnae",	.ops = &jump_ops, },
	{ .name = "jnb",	.ops = &jump_ops, },
	{ .name = "jnbe",	.ops = &jump_ops, },
	{ .name = "jnc",	.ops = &jump_ops, },
	{ .name = "jne",	.ops = &jump_ops, },
	{ .name = "jng",	.ops = &jump_ops, },
	{ .name = "jnge",	.ops = &jump_ops, },
	{ .name = "jnl",	.ops = &jump_ops, },
	{ .name = "jnle",	.ops = &jump_ops, },
	{ .name = "jno",	.ops = &jump_ops, },
	{ .name = "jnp",	.ops = &jump_ops, },
	{ .name = "jns",	.ops = &jump_ops, },
	{ .name = "jnz",	.ops = &jump_ops, },
	{ .name = "jo",		.ops = &jump_ops, },
	{ .name = "jp",		.ops = &jump_ops, },
	{ .name = "jpe",	.ops = &jump_ops, },
	{ .name = "jpo",	.ops = &jump_ops, },
	{ .name = "jrcxz",	.ops = &jump_ops, },
	{ .name = "js",		.ops = &jump_ops, },
	{ .name = "jz",		.ops = &jump_ops, },
	{ .name = "lea",	.ops = &mov_ops,  },
	{ .name = "lock",	.ops = &lock_ops, },
	{ .name = "mov",	.ops = &mov_ops,  },
	{ .name = "movabs",	.ops = &mov_ops,  },
	{ .name = "movapd",	.ops = &mov_ops,  },
	{ .name = "movaps",	.ops = &mov_ops,  },
	{ .name = "movdqa",	.ops = &mov_ops,  },
	{ .name = "movdqu",	.ops = &mov_ops,  },
	{ .name = "movsb",	.ops = &mov_ops,  },
	{ .name = "movsd",	.ops = &mov_ops,  },
	{ .name = "movsl",	.ops = &mov_ops,  },
	{ .name = "movss",	.ops = &mov_ops,  },
	{ .name = "movsw",	.ops = &mov_ops,  },
	{ .name = "movupd",	.ops = &mov_ops,  },
	{ .name = "movups",	.ops = &mov_ops,  },
	{ .name = "movzb",	.ops = &mov_ops,  },
	{ .name = "movzl",	.ops = &mov_ops,  },
	{ .name = "movzw",	.ops = &mov_ops,  },
	{ .name = "mulsd",	.ops = &mov_ops,  },
	{ .name = "mulss",	.ops = &mov_ops,  },
	{ .name = "nop",	.ops = &nop_ops,  },
	{ .name = "or",		.ops = &mov_ops,  },
	{ .name = "orps",	.ops = &mov_ops,  },
	{ .name = "paddq",	.ops = &mov_ops,  },
	{ .name = "pand",	.ops = &mov_ops,  },
	{ .name = "pcmpeqb",	.ops = &mov_ops,  },
	{ .name = "por",	.ops = &mov_ops,  },
	{ .name = "rcl",	.ops = &mov_ops,  },
	{ .name = "ret",	.ops = &ret_ops,  },
	{ .name = "sbb",	.ops = &mov_ops,  },
	{ .name = "sete",	.ops = &mov_ops,  },
	{ .name = "sub",	.ops = &mov_ops,  },
	{ .name = "subsd",	.ops = &mov_ops,  },
	{ .name = "test",	.ops = &mov_ops,  },
	{ .name = "tzcnt",	.ops = &mov_ops,  },
	{ .name = "ucomisd",	.ops = &mov_ops,  },
	{ .name = "ucomiss",	.ops = &mov_ops,  },
	{ .name = "vaddsd",	.ops = &mov_ops,  },
	{ .name = "vandpd",	.ops = &mov_ops,  },
	{ .name = "vmovdqa",	.ops = &mov_ops,  },
	{ .name = "vmovq",	.ops = &mov_ops,  },
	{ .name = "vmovsd",	.ops = &mov_ops,  },
	{ .name = "vmulsd",	.ops = &mov_ops,  },
	{ .name = "vorpd",	.ops = &mov_ops,  },
	{ .name = "vsubsd",	.ops = &mov_ops,  },
	{ .name = "vucomisd",	.ops = &mov_ops,  },
	{ .name = "xadd",	.ops = &mov_ops,  },
	{ .name = "xbegin",	.ops = &jump_ops, },
	{ .name = "xchg",	.ops = &mov_ops,  },
	{ .name = "xor",	.ops = &mov_ops, },
	{ .name = "xorpd",	.ops = &mov_ops, },
	{ .name = "xorps",	.ops = &mov_ops, },
};

static bool amd__ins_is_fused(const struct arch *arch, const char *ins1,
			      const char *ins2)
{
	if (strstr(ins2, "jmp"))
		return false;

	/* Family >= 15h supports cmp/test + branch fusion */
	if (arch->family >= 0x15 && (strstarts(ins1, "test") ||
	    (strstarts(ins1, "cmp") && !strstr(ins1, "xchg")))) {
		return true;
	}

	/* Family >= 19h supports some ALU + branch fusion */
	if (arch->family >= 0x19 && (strstarts(ins1, "add") ||
	    strstarts(ins1, "sub") || strstarts(ins1, "and") ||
	    strstarts(ins1, "inc") || strstarts(ins1, "dec") ||
	    strstarts(ins1, "or") || strstarts(ins1, "xor"))) {
		return true;
	}

	return false;
}

static bool intel__ins_is_fused(const struct arch *arch, const char *ins1,
				const char *ins2)
{
	if (arch->family != 6 || arch->model < 0x1e || strstr(ins2, "jmp"))
		return false;

	if (arch->model == 0x1e) {
		/* Nehalem */
		if ((strstr(ins1, "cmp") && !strstr(ins1, "xchg")) ||
		     strstr(ins1, "test")) {
			return true;
		}
	} else {
		/* Newer platform */
		if ((strstr(ins1, "cmp") && !strstr(ins1, "xchg")) ||
		     strstr(ins1, "test") ||
		     strstr(ins1, "add") ||
		     strstr(ins1, "sub") ||
		     strstr(ins1, "and") ||
		     strstr(ins1, "inc") ||
		     strstr(ins1, "dec")) {
			return true;
		}
	}

	return false;
}

static int x86__cpuid_parse(struct arch *arch, const char *cpuid)
{
	unsigned int family, model, stepping;
	int ret;

	/*
	 * cpuid = "GenuineIntel,family,model,stepping"
	 */
	ret = sscanf(cpuid, "%*[^,],%u,%u,%u", &family, &model, &stepping);
	if (ret == 3) {
		arch->family = family;
		arch->model = model;
		arch->ins_is_fused = strstarts(cpuid, "AuthenticAMD") ?
					amd__ins_is_fused :
					intel__ins_is_fused;
		return 0;
	}

	return -1;
}

#ifdef HAVE_LIBDW_SUPPORT
/*
 * Get the return type of the C++ virtual function at the @offset in the
 * vtable of @class_die.  Returns false if it's not found or the function
 * returns void.
 */
static bool vtable_get_rettype(Dwarf_Die *class_die, int offset,
			       Dwarf_Die *type_die)
{
	Dwarf_Die func_die;
	int index;

	if (offset < 0)
		return false;

	/* TODO: arch-dependent pointer size */
	index = offset / sizeof(void *);

	if (die_find_virtual_func(class_die, index, &func_die) == NULL)
		return false;

	return die_get_real_type(&func_die, type_die) != NULL;
}

static void update_insn_state_x86(struct type_state *state,
				  struct data_loc_info *dloc, Dwarf_Die *cu_die,
				  struct disasm_line *dl)
{
	struct annotated_insn_loc loc;
	struct annotated_op_loc *src = &loc.ops[INSN_OP_SOURCE];
	struct annotated_op_loc *dst = &loc.ops[INSN_OP_TARGET];
	struct type_state_reg *tsr;
	Dwarf_Die type_die;
	u32 insn_offset = dl->al.offset;
	int fbreg = dloc->fbreg;
	int fboff = 0;

	if (annotate_get_insn_location(dloc->arch, dl, &loc) < 0)
		return;

	if (ins__is_call(&dl->ins)) {
		struct symbol *func = dl->ops.target.sym;
		const char *call_name;
		u64 call_addr;
		bool has_rettype = false;

		/* Try to resolve the call target name */
		if (func)
			call_name = func->name;
		else
			call_name = dl->ops.target.name;

		/* __fentry__ will preserve all registers */
		if (call_name && !strcmp(call_name, "__fentry__"))
			return;

		if (call_name)
			pr_debug_dtp("call [%x] %s\n", insn_offset, call_name);
		else
			pr_debug_dtp("call [%x] <unknown>\n", insn_offset);

		/*
		 * Resolve the return type of a C++ virtual function call
		 * before invalidating the caller-saved register used for the
		 * indirect call.  It's either through the vtable pointer
		 * directly like 'call *0x8(%rax)' or through the function
		 * pointer loaded from the vtable like 'call *%rax'.
		 */
		if (has_reg_type(state, dst->reg1) && state->regs[dst->reg1].ok) {
			tsr = &state->regs[dst->reg1];

			if (dst->mem_ref && !dst->multi_regs &&
			    tsr->kind == TSR_KIND_VTABLE_PTR &&
			    vtable_get_rettype(&tsr->type, dst->offset, &type_die)) {
				has_rettype = true;
			} else if (!dst->mem_ref && tsr->kind == TSR_KIND_VFUNC_PTR) {
				type_die = tsr->type;
				has_rettype = true;
			}
		}

		/* Invalidate caller-saved registers after call */
		call_addr = map__rip_2objdump(dloc->ms->map,
					      dloc->ms->sym->start + dl->al.offset);
		for (unsigned i = 0; i < ARRAY_SIZE(state->regs); i++) {
			struct type_state_reg *reg = &state->regs[i];

			if (!reg->caller_saved)
				continue;
			/* Keep register valid within DWARF location lifetime */
			if (reg->lifetime_active && call_addr < reg->lifetime_end)
				continue;
			invalidate_reg_state(reg);
		}

		/* Update register with the return type (if any) */
		if (call_name && die_find_func_rettype(cu_die, call_name, &type_die))
			has_rettype = true;

		if (has_rettype) {
			tsr = &state->regs[state->ret_reg];
			tsr->type = type_die;
			tsr->kind = TSR_KIND_TYPE;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("call [%x] return -> reg%d",
				     insn_offset, state->ret_reg);
			pr_debug_type_name(&type_die, tsr->kind);
		}
		return;
	}

	if (!strncmp(dl->ins.name, "add", 3)) {
		u64 imm_value = -1ULL;
		int offset;
		const char *var_name = NULL;
		struct map_symbol *ms = dloc->ms;
		u64 ip = ms->sym->start + dl->al.offset;

		if (!has_reg_type(state, dst->reg1))
			return;

		tsr = &state->regs[dst->reg1];
		tsr->copied_from = -1;
		tsr->lifetime_active = false;
		tsr->lifetime_end = 0;

		if (src->imm)
			imm_value = src->imm_value;
		else if (has_reg_type(state, src->reg1) &&
			 state->regs[src->reg1].kind == TSR_KIND_CONST)
			imm_value = state->regs[src->reg1].imm_value;
		else if (src->reg1 == DWARF_REG_PC) {
			u64 var_addr = annotate_calc_pcrel(dloc->ms, ip,
							   src->offset, dl);

			if (get_global_var_info(dloc, var_addr,
						&var_name, &offset) &&
			    !strcmp(var_name, "this_cpu_off") &&
			    tsr->kind == TSR_KIND_CONST) {
				tsr->kind = TSR_KIND_PERCPU_BASE;
				tsr->offset = 0;
				tsr->ok = true;
				imm_value = tsr->imm_value;
			}
		}
		else
			return;

		/* Ignore add to non-pointer or non-const types */
		if (tsr->kind == TSR_KIND_POINTER ||
		    (dwarf_tag(&tsr->type) == DW_TAG_pointer_type &&
		     src->reg1 != DWARF_REG_PC && tsr->kind == TSR_KIND_TYPE && !dst->mem_ref)) {
			tsr->offset += imm_value;
			pr_debug_dtp("add [%x] offset %#"PRIx64" to reg%d",
				     insn_offset, imm_value, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}

		if (tsr->kind == TSR_KIND_CONST)
			tsr->imm_value += imm_value;

		if (tsr->kind != TSR_KIND_PERCPU_BASE)
			return;

		if (get_global_var_type(cu_die, dloc, ip, imm_value, &offset,
					&type_die) && offset == 0) {
			/*
			 * This is not a pointer type, but it should be treated
			 * as a pointer.
			 */
			tsr->type = type_die;
			tsr->kind = TSR_KIND_PERCPU_POINTER;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("add [%x] percpu %#"PRIx64" -> reg%d",
				     insn_offset, imm_value, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		return;
	}

	if (!strncmp(dl->ins.name, "sub", 3)) {
		u64 imm_value = -1ULL;

		if (!has_reg_type(state, dst->reg1))
			return;

		tsr = &state->regs[dst->reg1];
		tsr->copied_from = -1;
		tsr->lifetime_active = false;
		tsr->lifetime_end = 0;

		if (src->imm)
			imm_value = src->imm_value;
		else if (has_reg_type(state, src->reg1) &&
			 state->regs[src->reg1].kind == TSR_KIND_CONST)
			imm_value = state->regs[src->reg1].imm_value;

		if (tsr->kind == TSR_KIND_POINTER ||
		    (dwarf_tag(&tsr->type) == DW_TAG_pointer_type &&
		     src->reg1 != DWARF_REG_PC && tsr->kind == TSR_KIND_TYPE && !dst->mem_ref)) {
			tsr->offset -= imm_value;
			pr_debug_dtp("sub [%x] offset %#"PRIx64" to reg%d",
				     insn_offset, imm_value, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}

		if (tsr->kind == TSR_KIND_CONST)
			tsr->imm_value -= imm_value;

		return;
	}

	if (!strncmp(dl->ins.name, "lea", 3)) {
		int sreg = src->reg1;
		struct type_state_reg src_tsr;

		if (!has_reg_type(state, sreg) ||
		    !has_reg_type(state, dst->reg1) ||
		    !src->mem_ref)
			return;

		src_tsr = state->regs[sreg];
		tsr = &state->regs[dst->reg1];

		invalidate_reg_state(tsr);

		/* Case 1: Based on stack pointer or frame pointer */
		if (sreg == fbreg || sreg == state->stack_reg) {
			struct type_state_stack *stack;
			int offset = src->offset - fboff;

			stack = find_stack_state(state, offset);
			if (!stack)
				return;

			tsr->type = stack->type;
			tsr->kind = TSR_KIND_POINTER;
			tsr->offset = offset - stack->offset;
			tsr->ok = true;

			if (sreg == fbreg) {
				pr_debug_dtp("lea [%x] address of -%#x(stack) -> reg%d",
					     insn_offset, -src->offset, dst->reg1);
			} else {
				pr_debug_dtp("lea [%x] address of %#x(reg%d) -> reg%d",
					     insn_offset, src->offset, sreg, dst->reg1);
			}

			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* Case 2: Based on a register holding a typed pointer */
		else if (src_tsr.ok && (src_tsr.kind == TSR_KIND_POINTER ||
			 (dwarf_tag(&src_tsr.type) == DW_TAG_pointer_type &&
			  src_tsr.kind == TSR_KIND_TYPE))) {

			if (src_tsr.kind == TSR_KIND_TYPE &&
			    __die_get_real_type(&state->regs[sreg].type, &type_die) == NULL)
				return;

			if (src_tsr.kind == TSR_KIND_POINTER)
				type_die = state->regs[sreg].type;

			/* Check if the target type has a member at the new offset */
			if (die_get_member_type(&type_die,
						src->offset + src_tsr.offset, &type_die) == NULL)
				return;

			tsr->type = src_tsr.type;
			tsr->kind = src_tsr.kind;
			tsr->offset = src->offset + src_tsr.offset;
			tsr->ok = true;

			pr_debug_dtp("lea [%x] address of %s%#x(reg%d) -> reg%d",
						insn_offset, src->offset < 0 ? "-" : "",
						abs(src->offset), sreg, dst->reg1);

			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		return;
	}

	/* Invalidate register states for other ops which may change pointers */
	if (has_reg_type(state, dst->reg1) && !dst->mem_ref &&
	    dwarf_tag(&state->regs[dst->reg1].type) == DW_TAG_pointer_type) {
		if (!strncmp(dl->ins.name, "imul", 4) || !strncmp(dl->ins.name, "mul", 3) ||
		    !strncmp(dl->ins.name, "idiv", 4) || !strncmp(dl->ins.name, "div", 3) ||
		    !strncmp(dl->ins.name, "shl", 3)  || !strncmp(dl->ins.name, "shr", 3) ||
		    !strncmp(dl->ins.name, "sar", 3)  || !strncmp(dl->ins.name, "and", 3) ||
		    !strncmp(dl->ins.name, "or", 2)   || !strncmp(dl->ins.name, "neg", 3) ||
		    !strncmp(dl->ins.name, "inc", 3)  || !strncmp(dl->ins.name, "dec", 3)) {
			pr_debug_dtp("%s [%x] invalidate reg%d\n",
						dl->ins.name, insn_offset, dst->reg1);
			invalidate_reg_state(&state->regs[dst->reg1]);
			return;
		}

		if (!strncmp(dl->ins.name, "xor", 3) && dst->reg1 == src->reg1) {
			/* xor reg, reg clears the register */
			pr_debug_dtp("xor [%x] clear reg%d\n",
				     insn_offset, dst->reg1);

			state->regs[dst->reg1].kind = TSR_KIND_CONST;
			state->regs[dst->reg1].imm_value = 0;
			state->regs[dst->reg1].ok = true;
			state->regs[dst->reg1].lifetime_active = false;
			state->regs[dst->reg1].lifetime_end = 0;
			state->regs[dst->reg1].copied_from = -1;
			return;
		}
	}

	if (strncmp(dl->ins.name, "mov", 3))
		return;

	if (dloc->fb_cfa) {
		u64 ip = dloc->ms->sym->start + dl->al.offset;
		u64 pc = map__rip_2objdump(dloc->ms->map, ip);

		if (die_get_cfa(dloc->di->dbg, pc, &fbreg, &fboff) < 0)
			fbreg = -1;
	}

	/* Case 1. register to register or segment:offset to register transfers */
	if (!src->mem_ref && !dst->mem_ref) {
		if (!has_reg_type(state, dst->reg1))
			return;

		tsr = &state->regs[dst->reg1];
		tsr->copied_from = -1;

		if (dso__kernel(map__dso(dloc->ms->map)) &&
		    src->segment == INSN_SEG_X86_GS && src->imm) {
			u64 ip = dloc->ms->sym->start + dl->al.offset;
			u64 var_addr;
			int offset;

			/*
			 * In kernel, %gs points to a per-cpu region for the
			 * current CPU.  Access with a constant offset should
			 * be treated as a global variable access.
			 */
			var_addr = src->offset;

			if (var_addr == 40) {
				tsr->kind = TSR_KIND_CANARY;
				tsr->offset = 0;
				tsr->ok = true;

				pr_debug_dtp("mov [%x] stack canary -> reg%d\n",
					     insn_offset, dst->reg1);
				return;
			}

			if (!get_global_var_type(cu_die, dloc, ip, var_addr,
						 &offset, &type_die) ||
			    !die_get_member_type(&type_die, offset, &type_die)) {
				invalidate_reg_state(tsr);
				return;
			}

			tsr->type = type_die;
			tsr->kind = TSR_KIND_TYPE;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] this-cpu addr=%#"PRIx64" -> reg%d",
				     insn_offset, var_addr, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
			return;
		}

		if (src->imm) {
			tsr->kind = TSR_KIND_CONST;
			tsr->imm_value = src->imm_value;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] imm=%#"PRIx64" -> reg%d\n",
				     insn_offset, tsr->imm_value, dst->reg1);
			return;
		}

		if (!has_reg_type(state, src->reg1) ||
		    !state->regs[src->reg1].ok) {
			invalidate_reg_state(tsr);
			return;
		}

		tsr->type = state->regs[src->reg1].type;
		tsr->kind = state->regs[src->reg1].kind;
		tsr->imm_value = state->regs[src->reg1].imm_value;
		tsr->offset = state->regs[src->reg1].offset;
		tsr->lifetime_active = state->regs[src->reg1].lifetime_active;
		tsr->lifetime_end = state->regs[src->reg1].lifetime_end;
		tsr->ok = true;

		/* To copy back the variable type later (hopefully) */
		if (tsr->kind == TSR_KIND_TYPE || tsr->kind == TSR_KIND_POINTER)
			tsr->copied_from = src->reg1;

		pr_debug_dtp("mov [%x] reg%d -> reg%d",
			     insn_offset, src->reg1, dst->reg1);
		pr_debug_type_name(&tsr->type, tsr->kind);
	}
	/* Case 2. memory to register transers */
	if (src->mem_ref && !dst->mem_ref) {
		int sreg = src->reg1;

		if (!has_reg_type(state, dst->reg1))
			return;

		tsr = &state->regs[dst->reg1];
		tsr->copied_from = -1;

retry:
		/* Check stack variables with offset */
		if (sreg == fbreg || sreg == state->stack_reg) {
			struct type_state_stack *stack;
			int offset = src->offset - fboff;

			stack = find_stack_state(state, offset);
			if (stack == NULL) {
				invalidate_reg_state(tsr);
				return;
			} else if (!stack->compound) {
				tsr->type = stack->type;
				tsr->kind = stack->kind;
				tsr->offset = stack->ptr_offset;
				tsr->imm_value = stack->imm_value;
				tsr->ok = true;
			} else if (die_get_member_type(&stack->type,
						       offset - stack->offset,
						       &type_die)) {
				tsr->type = type_die;
				tsr->kind = TSR_KIND_TYPE;
				tsr->offset = 0;
				tsr->imm_value = 0;
				tsr->ok = true;
			} else {
				invalidate_reg_state(tsr);
				return;
			}

			if (sreg == fbreg) {
				pr_debug_dtp("mov [%x] -%#x(stack) -> reg%d",
					     insn_offset, -offset, dst->reg1);
			} else {
				pr_debug_dtp("mov [%x] %#x(reg%d) -> reg%d",
					     insn_offset, offset, sreg, dst->reg1);
			}
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* Load a function pointer from the vtable (for 'call *%reg') */
		else if (has_reg_type(state, sreg) && state->regs[sreg].ok &&
			 state->regs[sreg].kind == TSR_KIND_VTABLE_PTR &&
			 !src->multi_regs &&
			 vtable_get_rettype(&state->regs[sreg].type, src->offset,
					    &type_die)) {
			tsr->type = type_die;
			tsr->kind = TSR_KIND_VFUNC_PTR;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] %#x(reg%d) -> reg%d",
				     insn_offset, src->offset, sreg, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* And then dereference the pointer if it has one */
		else if (has_reg_type(state, sreg) && state->regs[sreg].ok &&
			 state->regs[sreg].kind == TSR_KIND_TYPE &&
			 die_deref_ptr_type(&state->regs[sreg].type,
					    src->offset + state->regs[sreg].offset, &type_die)) {
			/*
			 * The vtable pointer of a C++ object needs the class
			 * to resolve virtual calls through it.
			 */
			if (!src->multi_regs && die_is_vtbl_ptr_type(&type_die) &&
			    die_deref_vptr_class(&state->regs[sreg].type,
						 src->offset + state->regs[sreg].offset,
						 &type_die))
				tsr->kind = TSR_KIND_VTABLE_PTR;
			else
				tsr->kind = TSR_KIND_TYPE;

			tsr->type = type_die;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] %#x(reg%d) -> reg%d",
				     insn_offset, src->offset, sreg, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* Handle dereference of TSR_KIND_POINTER registers */
		else if (has_reg_type(state, sreg) && state->regs[sreg].ok &&
			 state->regs[sreg].kind == TSR_KIND_POINTER &&
			 die_get_member_type(&state->regs[sreg].type,
					     src->offset + state->regs[sreg].offset, &type_die)) {
			tsr->type = state->regs[sreg].type;
			tsr->kind = TSR_KIND_TYPE;
			tsr->offset = src->offset + state->regs[sreg].offset;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] addr %#x(reg%d) -> reg%d",
				     insn_offset, src->offset, sreg, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* Or check if it's a global variable */
		else if (sreg == DWARF_REG_PC) {
			struct map_symbol *ms = dloc->ms;
			u64 ip = ms->sym->start + dl->al.offset;
			u64 addr;
			int offset;

			addr = annotate_calc_pcrel(ms, ip, src->offset, dl);

			if (!get_global_var_type(cu_die, dloc, ip, addr, &offset,
						 &type_die) ||
			    !die_get_member_type(&type_die, offset, &type_die)) {
				invalidate_reg_state(tsr);
				return;
			}

			tsr->type = type_die;
			tsr->kind = TSR_KIND_TYPE;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] global addr=%"PRIx64" -> reg%d",
				     insn_offset, addr, dst->reg1);
			pr_debug_type_name(&type_die, tsr->kind);
		}
		/* And check percpu access with base register */
		else if (has_reg_type(state, sreg) &&
			 state->regs[sreg].kind == TSR_KIND_PERCPU_BASE) {
			u64 ip = dloc->ms->sym->start + dl->al.offset;
			u64 var_addr = src->offset;
			int offset;

			if (src->multi_regs) {
				int reg2 = (sreg == src->reg1) ? src->reg2 : src->reg1;

				if (has_reg_type(state, reg2) && state->regs[reg2].ok &&
				    state->regs[reg2].kind == TSR_KIND_CONST)
					var_addr += state->regs[reg2].imm_value;
			}

			/*
			 * In kernel, %gs points to a per-cpu region for the
			 * current CPU.  Access with a constant offset should
			 * be treated as a global variable access.
			 */
			if (get_global_var_type(cu_die, dloc, ip, var_addr,
						&offset, &type_die) &&
			    die_get_member_type(&type_die, offset, &type_die)) {
				tsr->type = type_die;
				tsr->kind = TSR_KIND_TYPE;
				tsr->offset = 0;
				tsr->ok = true;

				if (src->multi_regs) {
					pr_debug_dtp("mov [%x] percpu %#x(reg%d,reg%d) -> reg%d",
						     insn_offset, src->offset, src->reg1,
						     src->reg2, dst->reg1);
				} else {
					pr_debug_dtp("mov [%x] percpu %#x(reg%d) -> reg%d",
						     insn_offset, src->offset, sreg, dst->reg1);
				}
				pr_debug_type_name(&tsr->type, tsr->kind);
			} else {
				invalidate_reg_state(tsr);
			}
		}
		/* And then dereference the calculated pointer if it has one */
		else if (has_reg_type(state, sreg) && state->regs[sreg].ok &&
			 state->regs[sreg].kind == TSR_KIND_PERCPU_POINTER &&
			 die_get_member_type(&state->regs[sreg].type,
					     src->offset, &type_die)) {
			tsr->type = type_die;
			tsr->kind = TSR_KIND_TYPE;
			tsr->offset = 0;
			tsr->ok = true;

			pr_debug_dtp("mov [%x] pointer %#x(reg%d) -> reg%d",
				     insn_offset, src->offset, sreg, dst->reg1);
			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/* Or try another register if any */
		else if (src->multi_regs && sreg == src->reg1 &&
			 src->reg1 != src->reg2) {
			sreg = src->reg2;
			goto retry;
		}
		else {
			int offset;
			const char *var_name = NULL;

			/* it might be per-cpu variable (in kernel) access */
			if (src->offset < 0) {
				if (get_global_var_info(dloc, (s64)src->offset,
							&var_name, &offset) &&
				    !strcmp(var_name, "__per_cpu_offset")) {
					tsr->kind = TSR_KIND_PERCPU_BASE;
					tsr->offset = 0;
					tsr->ok = true;

					pr_debug_dtp("mov [%x] percpu base reg%d\n",
						     insn_offset, dst->reg1);
					return;
				}
			}

			invalidate_reg_state(tsr);
		}
	}
	/* Case 3. register to memory transfers */
	if (!src->mem_ref && dst->mem_ref) {
		/* Check stack variables with offset */
		if (dst->reg1 == fbreg || dst->reg1 == state->stack_reg) {
			struct type_state_stack *stack;
			int offset = dst->offset - fboff;

			if (!has_reg_type(state, src->reg1) ||
			    !state->regs[src->reg1].ok) {
				stack = find_stack_state(state, offset);
				/*
				 * Preserve compound states when only a member
				 * is overwritten.
				 */
				if (stack && !stack->compound)
					delete_stack_state(state, offset);

				return;
			}

			tsr = &state->regs[src->reg1];

			stack = find_stack_state(state, offset);
			if (stack) {
				/*
				 * The source register is likely to hold a type
				 * of member if it's a compound type.  Do not
				 * update the stack variable type since we can
				 * get the member type later by using the
				 * die_get_member_type().
				 */
				if (!stack->compound)
					set_stack_state(stack, offset, tsr->kind,
							&tsr->type, tsr->offset,
							tsr->imm_value);
			} else {
				findnew_stack_state(state, offset, tsr->kind,
						    &tsr->type, tsr->offset,
						    tsr->imm_value);
			}

			if (dst->reg1 == fbreg) {
				pr_debug_dtp("mov [%x] reg%d -> -%#x(stack)",
					     insn_offset, src->reg1, -offset);
			} else {
				pr_debug_dtp("mov [%x] reg%d -> %#x(reg%d)",
					     insn_offset, src->reg1, offset, dst->reg1);
			}
			if (tsr->offset != 0) {
				pr_debug_dtp(" reg%d offset %#x ->",
					src->reg1, tsr->offset);
			}

			pr_debug_type_name(&tsr->type, tsr->kind);
		}
		/*
		 * Ignore other transfers since it'd set a value in a struct
		 * and won't change the type.
		 */
	}
	/* Case 4. memory to memory transfers (not handled for now) */
}
#endif

/*
 * With AT&T's sources-before-destination order, the memory reference may
 * not be the first operand: advance @str to the one that carries it.
 */
static const char *skip_to_memory_operand(const char *str)
{
	const char *start = str;
	const char *p;
	int depth = 0;
	bool mem = false;

	/* @str always ends in a NUL, the NUL case below is the only way out. */
	for (p = str; ; p++) {
		if (*p == '(') {
			depth++;
			mem = true;
		} else if (*p == ')') {
			if (depth > 0)
				depth--;
		} else if (*p == ',' && depth == 0) {
			if (mem)
				return start;
			start = p + 1;
		} else if (*p == '\0')
			return mem ? start : str;
	}
}

/*
 * Get register number and access offset from the given instruction.
 * It assumes AT&T x86 asm format like OFFSET(REG).
 * Fills @reg and @offset when return 0.
 */
static int extract_reg_offset(const struct arch *arch, const char *str,
			      struct annotated_op_loc *op_loc)
{
	char *p;

	if (arch->objdump.register_char == 0)
		return -1;

	/* With three or more operands the memory operand is not the first. */
	str = skip_to_memory_operand(str);

	/*
	 * It should start from offset, but it's possible to skip 0
	 * in the asm.  So 0(%rax) should be same as (%rax).
	 *
	 * However, it also start with a segment select register like
	 * %gs:0x18(%rbx).  In that case it should skip the part.
	 */
	if (*str == arch->objdump.register_char) {
		/* FIXME: Handle other segment registers */
		if (!strncmp(str, "%gs:", 4))
			op_loc->segment = INSN_SEG_X86_GS;

		while (*str && !isdigit(*str) &&
		       *str != arch->objdump.memory_ref_char)
			str++;
	}

	op_loc->offset = strtol(str, &p, 0);
	op_loc->reg1 = arch__dwarf_regnum(arch, p);
	if (op_loc->reg1 == -1)
		return -1;

	/* Get the second register */
	if (op_loc->multi_regs)
		op_loc->reg2 = arch__dwarf_regnum(arch, p + 1);

	return 0;
}

static void extract_op_location_x86(const struct arch *arch,
				    struct disasm_line *dl __maybe_unused,
				    const char *op_str, int op_idx __maybe_unused,
				    struct annotated_op_loc *op_loc)
{
	if (op_str == NULL)
		return;

	if (strchr(op_str, arch->objdump.memory_ref_char)) {
		op_loc->mem_ref = true;
		extract_reg_offset(arch, op_str, op_loc);
	} else {
		const char *s = op_str;
		const char *gs;
		char *p = NULL;

		/*
		 * FIXME: Handle other segment registers.  With three or
		 * more operands the %gs: operand may not be the first.
		 */
		gs = strstr(op_str, "%gs:");
		if (gs != NULL) {
			op_loc->segment = INSN_SEG_X86_GS;
			op_loc->offset = strtol(gs + 4, &p, 0);
			if (p && p != gs + 4)
				op_loc->imm = true;
			return;
		}

		if (*s == arch->objdump.register_char) {
			op_loc->reg1 = arch__dwarf_regnum(arch, s);
		} else if (*s == arch->objdump.imm_char) {
			const char *start = s + 1;
			u64 imm = strtoull(start, &p, 0);

			op_loc->imm_value = imm;
			if (p && p != start)
				op_loc->imm = true;
		}
	}
}

const struct arch *arch__new_x86(const struct e_machine_and_e_flags *id, const char *cpuid)
{
	struct arch *arch = zalloc(sizeof(*arch));

	if (!arch)
		return NULL;

	arch->name = "x86";
	arch->id = *id;
	if (cpuid) {
		if (x86__cpuid_parse(arch, cpuid)) {
			errno = SYMBOL_ANNOTATE_ERRNO__ARCH_INIT_CPUID_PARSING;
			return NULL;
		}
	}
	arch->instructions = x86__instructions;
	arch->nr_instructions = ARRAY_SIZE(x86__instructions);
#ifndef NDEBUG
	{
		static bool sorted_check;

		if (!sorted_check) {
			for (size_t i = 0; i < arch->nr_instructions - 1; i++) {
				assert(strcmp(arch->instructions[i].name,
					      arch->instructions[i + 1].name) <= 0);
			}
			sorted_check = true;
		}
	}
#endif
	arch->sorted_instructions = true;
	arch->objdump.comment_char = '#';
	arch->objdump.register_char = '%';
	arch->objdump.memory_ref_char = '(';
	arch->objdump.imm_char = '$';
	arch->insn_suffix = "bwlq";
#ifdef HAVE_LIBDW_SUPPORT
	arch->update_insn_state = update_insn_state_x86;
#endif
	arch->extract_op_location = extract_op_location_x86;
	return arch;
}
