// SPDX-License-Identifier: GPL-2.0

#include <linux/text-patching.h>
#include <linux/static_call.h>
#include <linux/cpufeature.h>
#include <linux/memory.h>
#include <asm/uaccess.h>

void arch_static_call_transform(void *site, void *tramp, void *func, bool tail)
{
	struct insn_ril insn, *lgrl;
	void *literal;
	s32 ri2;

	if (!func)
		func = __static_call_return0;
	guard(mutex)(&text_mutex);
	if (!cpu_has_seq_insn()) {
		/* lgrl follows brcl nop, its operand locates the literal. */
		lgrl = tramp + sizeof(struct insn_ril);
		literal = (void *)lgrl + (s64)lgrl->ri2 * 2;
		if (*(void **)literal == func)
			return;
		s390_kernel_write(literal, &func, sizeof(func));
	} else {
		/* jg is within an aligned doubleword: atomic update. */
		insn = *(struct insn_ril *)tramp;
		ri2 = (func - tramp) >> 1;
		if (insn.ri2 == ri2)
			return;
		insn.ri2 = ri2;
		s390_kernel_write(tramp, &insn, sizeof(insn));
	}
	text_poke_sync();
}
EXPORT_SYMBOL_GPL(arch_static_call_transform);
