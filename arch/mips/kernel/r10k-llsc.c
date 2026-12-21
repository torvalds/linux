// SPDX-License-Identifier: GPL-2.0
/*
 * R10000 CPUs before revision 3.0 may execute an ll/sc sequence
 * non-atomically, and those up to revision 2.6 may hang in one, unless the
 * branch retrying the sequence is a branch-likely. A kernel that may run on
 * such a CPU is built with branch-likely retry loops, and each of them is
 * recorded in the __r10k_llsc table. The R10000 family always predicts a
 * branch-likely taken, so every successful sc then costs a mispredict; the
 * recorded branches are turned into plain beqz at boot unless an affected CPU
 * is present.
 */
#define pr_fmt(fmt) "r10k-llsc: " fmt

#include <linux/bug.h>
#include <linux/cache.h>
#include <linux/cacheflush.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/processor.h>
#include <linux/smp.h>

#include <asm/cpu.h>
#include <asm/cpu-info.h>
#include <asm/inst.h>
#include <asm/r10k-llsc.h>

/* Until r10k_llsc_init() has run, every recorded branch is a branch-likely. */
bool r10k_llsc_war __ro_after_init = true;

static unsigned int r10k_llsc_prid;

static bool r10k_llsc_affected(unsigned int prid)
{
	return (prid & (PRID_COMP_MASK | PRID_IMP_MASK)) ==
	       (PRID_COMP_LEGACY | PRID_IMP_R10000) &&
	       (prid & PRID_REV_MASK) < PRID_REV_ENCODE_44(3, 0);
}

/*
 * A platform whose CPUs may differ reports each CPU it will start here before
 * r10k_llsc_init(), so that the choice covers the whole machine.
 */
void r10k_llsc_note_cpu(unsigned int prid)
{
	if (!r10k_llsc_prid && r10k_llsc_affected(prid))
		r10k_llsc_prid = prid;
}

unsigned int r10k_llsc_patch(const unsigned long *start,
			     const unsigned long *end)
{
	const unsigned long *p;
	unsigned int n = 0;

	if (r10k_llsc_war)
		return 0;

	for (p = start; p < end; p++) {
		union mips_instruction *insn = (void *)*p;

		/* Only a nop in the delay slot behaves alike under both. */
		if (WARN_ONCE(insn[0].i_format.opcode != beql_op ||
			      insn[0].i_format.rt || insn[1].word,
			      "unexpected sc retry branch at %pS\n", insn))
			continue;

		insn[0].i_format.opcode = beq_op;
		flush_icache_range((unsigned long)insn,
				   (unsigned long)(insn + 1));
		n++;
	}

	return n;
}

void __init r10k_llsc_init(void)
{
	unsigned int prid, n;

	r10k_llsc_note_cpu(current_cpu_data.processor_id);
	prid = r10k_llsc_prid;

	if (prid) {
		pr_info("enabled for R10000 revision %u.%u\n",
			(prid >> 4) & 0xf, prid & 0xf);
		return;
	}

	r10k_llsc_war = false;
	n = r10k_llsc_patch(__start___r10k_llsc, __stop___r10k_llsc);
	pr_info("not needed, %u of %lu sc retry branches patched\n", n,
		__stop___r10k_llsc - __start___r10k_llsc);
}

/*
 * Once the workaround has been dropped, any retry branch a CPU runs may be
 * a plain beqz, so an affected CPU found only now is kept out of the
 * system.
 */
void r10k_llsc_check_secondary(void)
{
	unsigned int prid = current_cpu_data.processor_id;

	if (r10k_llsc_war || !r10k_llsc_affected(prid))
		return;

	pr_crit("CPU%u: R10000 revision %u.%u needs the ll/sc workaround, not starting it\n",
		smp_processor_id(), (prid >> 4) & 0xf, prid & 0xf);
	for (;;)
		cpu_relax();
}
