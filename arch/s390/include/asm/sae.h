/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __ASM_S390_SAE_H
#define __ASM_S390_SAE_H

#include <linux/linkage.h>
#include <linux/types.h>
#include <asm/sae-asm.h>

#ifndef __ASSEMBLER__

/* defined in arch/s390/kernel/entry.S */
asmlinkage void sae(phys_addr_t sae_block_phys, void *sae_block, void *vcpu);

#include <linux/io.h>
#include <asm/extable.h>
#include <asm/kvm_host_arm64_types.h>
#include <asm/insn-common-asm-emit.h>

asm(".include \"asm/sae-asm.h\"\n");

#define _SAE_ASR_REG_SHIFT	5
#define SASR_FLAG_INITIALIZED  0x8
#define EASR_FLAG_SA           0x8

/**
 * sasr() - Set Arm System Register
 * @arm_reg: ARM system register identifier; compile-time constant
 * @val: Value to set
 * @save_area: Pointer to SAE save area
 * @flags: Operation flags; compile-time constant
 *
 * Sets an ARM system register value.
 */
static __always_inline void sasr(unsigned int arm_reg, u64 val,
				 struct kvm_sae_save_area *save_area,
				 u64 flags)
{
	struct kvm_sae_block *sdo = phys_to_virt(save_area->sdo);
	u16 reg = arm_reg >> _SAE_ASR_REG_SHIFT;

	/*
	 * SASR expects an U16 for imm2 but s390 inline asm can only provide S16 values
	 * via the K modifier. Convert i2 to unsigned by and-ing with 0xffff
	 */
	asm_inline volatile(
		"	SASR	%[r1],%[r3],%[i2] & 0xffff,%[m4]\n"
		: "+m" (*save_area), "+m" (*sdo)
		: [r1] "d" (val),
		  [r3] "a" (save_area), [i2] "K" (reg), [m4] "I" (flags)
	);
}

/**
 * easr() - Extract Arm System Register
 * @arm_reg: ARM system register identifier; compile-time constant
 * @save_area: Pointer to SAE save area
 * @flags: Operation flags; compile-time constant
 *
 * Reads an ARM system register value.
 *
 * Return: Register value
 */
static __always_inline u64 easr(unsigned int arm_reg,
				const struct kvm_sae_save_area *save_area,
				u64 flags)
{
	struct kvm_sae_block *sdo = phys_to_virt(save_area->sdo);
	u16 reg = arm_reg >> _SAE_ASR_REG_SHIFT;
	u64 val;

	/*
	 * EASR expects an U16 for imm2 but s390 inline asm can only provide S16 values
	 * via the K modifier. Convert i2 to unsigned by and-ing with 0xffff
	 */
	asm_inline volatile(
		"	EASR	%[r1],%[r3],%[i2] & 0xffff,%[m4]\n"
		: [r1] "=d" (val)
		: "m" (*save_area),
		  "m" (*sdo), [r3] "a" (save_area), [i2] "K" (reg), [m4] "I" (flags)
	);
	return val;
}

/**
 * stiasrm() - STore and Invalidate Arm System Register Multiple
 * @save_area: Pointer to SAE save area
 *
 * Store the guest system registers to the save area.
 * The values in the guest are no longer valid.
 */
static __always_inline void stiasrm(struct kvm_sae_save_area *save_area)
{
	asm_inline volatile(
		"	.insn	rre,0xb9a70000,%[r1],0\n"
		: "+m" (*save_area)
		: [r1] "a" (save_area)
	);
}

/**
 * lasrm() - Load Arm System Register Multiple
 *
 * @save_area: Pointer to SAE save area
 *
 * Load the system registers from save_area into the guest.
 */
static __always_inline void lasrm(struct kvm_sae_save_area *save_area)
{
	asm_inline volatile(
		"	.insn	rre,0xb9a60000,%[r1],0\n"
		:
		: "m" (*save_area), [r1] "a" (save_area)
	);
}

/**
 * qaaf() - Query Available Arm Features
 * @gr0: QAAF function code
 * @qaaf_block: Pointer to the page for the output
 *
 * Perform QAAF. The result is written to qaaf_block.
 */
static __always_inline int qaaf(u64 gr0, union qaaf_block *qaaf_block)
{
	int exception = 1;

	asm_inline volatile(
		"	lgr	0,%[r0]\n"
		"0:	.insn	rre,0xb9ad0000,%[r1],0\n"
		"	lhi	%[exc],0\n"
		"1:\n"
		EX_TABLE_INSN(0b, 1b)
		: "=m" (*qaaf_block), [exc] "+d" (exception)
		: [r1] "a" (qaaf_block), [r0] "d" (gr0)
		: "0"
	);

	return exception;
}

#endif /* !__ASSEMBLER__ */
#endif /* __ASM_S390_SAE_H */
