// SPDX-License-Identifier: GPL-2.0

#include <linux/kvm_host.h>
#include <linux/fpu.h>
#include <linux/cpufeature.h>

#include <asm/aef.h>

#include <arm64/kvm_emulate.h>
#include <arm64/kvm_nested.h>
#include <arm64/sys_regs.h>
#include <arm64/sysreg.h>

#include <clocksource/arm_arch_timer.h>

#include "feature.h"

bool kvm_arm_vcpu_is_finalized(struct kvm_vcpu *vcpu)
{
	if (vcpu_has_sve(vcpu) && !kvm_arm_vcpu_sve_finalized(vcpu))
		return false;

	return true;
}

static inline void vcpu_reset_hcr(struct kvm_vcpu *vcpu)
{
	vcpu->arch.hcr_el2 = HCR_EL2_E2H | HCR_EL2_RW | HCR_EL2_AMO |
			     HCR_EL2_IMO | HCR_EL2_FMO | HCR_EL2_PTW;
	/* traps */
	vcpu->arch.hcr_el2 |= HCR_EL2_TSC | HCR_EL2_TID1 | HCR_EL2_TID2 |
			      HCR_EL2_TID3 | HCR_EL2_TID4 | HCR_EL2_TID5 |
			      HCR_EL2_TIDCP | HCR_EL2_TLOR;
}

void vcpu_reset_hcrx(struct kvm_vcpu *vcpu)
{
	vcpu->arch.hcrx_el2 = 0;

	if (kvm_has_feat(vcpu->kvm, ID_AA64ISAR2_EL1, MOPS, IMP))
		vcpu->arch.hcrx_el2 = HCRX_EL2_MSCEn;
}

static inline void vcpu_reset_cptr(struct kvm_vcpu *vcpu)
{
	u64 cptr;

	/* we unconditionally have E2H, so disable traps to EL2 for FP and SVE, if enabled */
	cptr = CPACR_EL1_FPEN;
	if (vcpu_has_sve(vcpu))
		cptr |= CPACR_EL1_ZEN;
	vcpu_write_host_sys_reg(vcpu, cptr, SYS_CPTR_EL2);
}

static inline void vcpu_reset_cnthctl(struct kvm_vcpu *vcpu)
{
	u64 cnthctl;

	/* we unconditionally have E2H, so disable traps to EL2 for physical timer registers */
	cnthctl = (CNTHCTL_EL1PCEN | CNTHCTL_EL1PCTEN) << 10;
	vcpu_write_host_sys_reg(vcpu, cnthctl, SYS_CNTHCTL_EL2);
}

static inline void vcpu_reset_icc(struct kvm_vcpu *vcpu)
{
	/* ensure ICC_SRE_EL2.Enable = 1 so ICC_SRE_EL1 is handled in hardware */
	vcpu_write_host_sys_reg(vcpu, 0xf, SYS_ICC_SRE_EL2);
}

void kvm_reset_vcpu(struct kvm_vcpu *vcpu)
{
	struct vcpu_reset_state reset_state;
	bool loaded;

	scoped_guard(spinlock, &vcpu->arch.mp_state_lock) {
		reset_state = vcpu->arch.reset_state;
		vcpu->arch.reset_state.reset = false;
	}

	/*
	 * Disable preemption around the vcpu reset as we might otherwise race with
	 * preempt notifiers which call stiasrm/lasrm from put/load
	 */
	preempt_disable();

	if (!vcpu_get_flag(vcpu, VCPU_SVE_FINALIZED)) {
		if (vcpu_has_feature(vcpu, KVM_ARM_VCPU_SVE))
			set_bit(KVM_ARCH_FLAG_GUEST_HAS_SVE, &vcpu->kvm->arch.flags);
	} else if (vcpu_has_sve(vcpu)) {
		memset(vcpu->arch.sae_block.sve_pregs, 0, sizeof(vcpu->arch.sae_block.sve_pregs));
		vcpu->arch.sae_block.sve_ffr = 0;
	}

	/* The reset must run with an unloaded save area */
	loaded = vcpu_is_loaded(vcpu);
	if (loaded)
		vcpu_put(vcpu);

	memcpy(&vcpu->arch.save_area, aef_gisrsa(), sizeof(vcpu->arch.save_area));
	vcpu->arch.save_area.sdo = virt_to_phys(&vcpu->arch.sae_block);

	kvm_reset_vcpu_core(vcpu);
	kvm_reset_sys_regs(vcpu);

	/* Reset special registers */
	vcpu_reset_hcr(vcpu);
	vcpu_reset_hcrx(vcpu);
	vcpu_reset_cptr(vcpu);
	vcpu_reset_cnthctl(vcpu);
	vcpu_reset_icc(vcpu);

	/* Discard any pending mcck's */
	memset(&vcpu->arch.mcck_info, 0, sizeof(vcpu->arch.mcck_info));

	if (reset_state.reset) {
		*vcpu_pc(vcpu) = reset_state.pc;
		vcpu_clear_flag(vcpu, PENDING_EXCEPTION);
		vcpu_clear_flag(vcpu, EXCEPT_MASK);
		vcpu_clear_flag(vcpu, INCREMENT_PC);
		vcpu_set_reg(vcpu, 0, reset_state.r0);
	}

	/* Load new vx-regs into HW if they are currently loaded */
	if (current->thread.kfpu_flags)
		load_vx_regs(vcpu->arch.ctxt.vregs);

	vcpu->mmio_needed = false;

	if (loaded)
		vcpu_load(vcpu);

	preempt_enable();
}

int kvm_arm_vcpu_finalize(struct kvm_vcpu *vcpu, int feature)
{
	switch (feature) {
	case KVM_ARM_VCPU_SVE:
		if (!vcpu_has_sve(vcpu))
			return -EINVAL;
		if (vcpu_get_flag(vcpu, VCPU_SVE_FINALIZED))
			return -EPERM;
		vcpu_set_flag(vcpu, VCPU_SVE_FINALIZED);
		return 0;
	}

	return -EINVAL;
}
