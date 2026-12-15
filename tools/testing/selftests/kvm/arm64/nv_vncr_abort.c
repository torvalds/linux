// SPDX-License-Identifier: GPL-2.0-only
/*
 * nv_vncr_abort - Test KVM's handling of VNCR_EL2 translation faults.
 *
 * The guest hypervisor enters a nested context with HCR_EL2.{NV,NV2} set
 * and reads VTTBR_EL2, which FEAT_NV2 turns into a load from the VNCR page.
 * KVM translates VNCR_EL2 with its software stage-1 walker. The last-level
 * table for the VNCR page is placed in a read-only memslot, optionally with
 * the access flag clear. With TCR_EL2.HA set, KVM then cannot update the
 * descriptor and must inject an SEA on translation table walk into the
 * guest hypervisor.
 *
 * The VNCR page is mapped at a VA whose bits [15:12] differ from those of
 * its PA, so that on a host with 16K or 64K pages KVM has to locate the
 * VNCR page in the host page from its PA.
 */
#include <errno.h>
#include <signal.h>
#include <sys/time.h>

#include "kselftest.h"
#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#include <asm/sysreg.h>

#define VNCR_BASE_VA	0x80000000UL
#define RO_PT_GPA	0x100000000UL
#define RO_PT_SLOT	10
#define VNCR_VTTBR_EL2	0x20
#define VNCR_MAGIC	0x5a5a1234a5a5beefUL
#define TIMEOUT_SEC	5

enum test_mode {
	RW_PT_AF_CLEAR,	/* AF set by KVM, VNCR page mapped */
	RO_PT_AF_SET,	/* nothing to update, VNCR page mapped */
	RO_PT_AF_CLEAR,	/* AF update fails, SEA expected */
	NR_TEST_MODES,
};

static const char * const mode_name[] = {
	[RW_PT_AF_CLEAR]	= "read-write table, AF clear",
	[RO_PT_AF_SET]		= "read-only table, AF set",
	[RO_PT_AF_CLEAR]	= "read-only table, AF clear",
};

static volatile sig_atomic_t timed_out;
static bool expect_sea;
static u64 vncr_va;

#define copy_el2_to_el1(reg)						\
	write_sysreg_s(read_sysreg_s(SYS_##reg##_EL1), SYS_##reg##_EL12)

/*
 * Runs in the nested context. No stack: SP_EL1 is not set up. The read of
 * VTTBR_EL2 is redirected to the VNCR page by FEAT_NV2, and its value is
 * handed back to the guest hypervisor through HVC.
 */
asm(".pushsection .text, \"ax\"\n"
	".global l2_code\n"
	"l2_code:\n"
	"	mrs	x0, S3_4_C2_C1_0\n"	/* VTTBR_EL2 */
	"	hvc	#0\n"
	"	b	.\n"
	".popsection\n");
extern char l2_code[];

static void hvc_handler(struct ex_regs *regs)
{
	__GUEST_ASSERT(!expect_sea, "expected SEA, VNCR read returned %lx",
		       regs->regs[0]);
	GUEST_ASSERT_EQ(regs->regs[0], VNCR_MAGIC);
	GUEST_DONE();
}

static void dabt_handler(struct ex_regs *regs)
{
	u64 esr = read_sysreg(esr_el1);

	__GUEST_ASSERT(expect_sea, "unexpected data abort, esr %lx", esr);
	__GUEST_ASSERT(esr & ESR_ELx_VNCR, "not a VNCR abort, esr %lx", esr);
	__GUEST_ASSERT((esr & ESR_ELx_FSC) == ESR_ELx_FSC_SEA_TTW(3),
		       "unexpected FSC, esr %lx", esr);
	GUEST_DONE();
}

static void guest_code(void)
{
	sysreg_clear_set(tcr_el1, 0, TCR_HA);
	isb();

	/* Reuse the stage-1 MMU context from EL2 in the nested context */
	copy_el2_to_el1(SCTLR);
	copy_el2_to_el1(MAIR);
	copy_el2_to_el1(TCR);
	copy_el2_to_el1(TTBR0);
	copy_el2_to_el1(TTBR1);

	write_sysreg_s(vncr_va, SYS_VNCR_EL2);
	write_sysreg(0, vtcr_el2);
	write_sysreg(0, vttbr_el2);
	sysreg_clear_set(hcr_el2, HCR_EL2_TGE | HCR_EL2_VM,
			 HCR_EL2_NV | HCR_EL2_NV2);

	write_sysreg((u64)l2_code, elr_el2);
	write_sysreg(PSR_MODE_EL1h | PSR_D_BIT | PSR_A_BIT | PSR_I_BIT | PSR_F_BIT,
		     spsr_el2);
	isb();
	asm volatile("eret");

	GUEST_FAIL("ERET to the nested context returned");
}

/*
 * Map the VNCR page and move its last-level table to a read-only memslot.
 * The guest never accesses vncr_va itself, so only KVM walks that table.
 */
static void setup_vncr_page(struct kvm_vm *vm, enum test_mode mode)
{
	u64 oa_mask = GENMASK_ULL(47, 12);
	gpa_t data_gpa, table_gpa;
	u64 *l2e, *table;
	int idx;

	data_gpa = vm_phy_page_alloc(vm, MEM_REGION_DATA);
	vncr_va = VNCR_BASE_VA | ((data_gpa + 0x1000) & GENMASK_ULL(15, 12));
	idx = (vncr_va >> 12) & 511;
	virt_pg_map(vm, vncr_va, data_gpa);
	*(u64 *)(addr_gpa2hva(vm, data_gpa) + VNCR_VTTBR_EL2) = VNCR_MAGIC;

	l2e = virt_get_pte_hva_at_level(vm, vncr_va, 2);
	TEST_ASSERT((*l2e & 3) == 3, "level 2 entry is not a table: %lx", *l2e);
	table_gpa = *l2e & oa_mask;
	table = addr_gpa2hva(vm, table_gpa);

	if (mode == RW_PT_AF_CLEAR) {
		table[idx] &= ~PTE_AF;
		return;
	}

	/* A memslot must cover whole host pages */
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, RO_PT_GPA, RO_PT_SLOT,
				    vm_adjust_num_guest_pages(vm->mode, 1),
				    KVM_MEM_READONLY);
	memcpy(addr_gpa2hva(vm, RO_PT_GPA), table, vm->page_size);
	if (mode == RO_PT_AF_CLEAR)
		((u64 *)addr_gpa2hva(vm, RO_PT_GPA))[idx] &= ~PTE_AF;

	*l2e = (*l2e & ~oa_mask) | RO_PT_GPA;
}

static void sigalrm_handler(int sig)
{
	timed_out = 1;
}

static void check_prerequisites(void)
{
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	u64 mmfr1;

	TEST_REQUIRE(test_supports_el2());

	vm = vm_create(1);
	kvm_get_default_vcpu_target(vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_code);
	kvm_arch_vm_finalize_vcpus(vm);

	mmfr1 = vcpu_get_reg(vcpu, KVM_ARM64_SYS_REG(SYS_ID_AA64MMFR1_EL1));
	__TEST_REQUIRE(SYS_FIELD_GET(ID_AA64MMFR1_EL1, HAFDBS, mmfr1),
		       "Hardware AF management not supported");
	TEST_REQUIRE(vm->page_size == 4096);

	kvm_vm_free(vm);
}

static void run_test(enum test_mode mode)
{
	struct itimerval arm = {
		.it_value = { .tv_sec = TIMEOUT_SEC },
		.it_interval = { .tv_usec = 100000 },
	};
	struct itimerval disarm = {};
	struct kvm_vcpu_init init;
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	int ret, err;

	vm = vm_create(1);
	kvm_get_default_vcpu_target(vm, &init);
	init.features[0] |= BIT(KVM_ARM_VCPU_HAS_EL2);
	vcpu = aarch64_vcpu_add(vm, 0, &init, guest_code);
	kvm_arch_vm_finalize_vcpus(vm);

	vm_init_descriptor_tables(vm);
	vcpu_init_descriptor_tables(vcpu);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_HVC64,
				hvc_handler);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_DABT_LOW,
				dabt_handler);
	vm_install_sync_handler(vm, VECTOR_SYNC_LOWER_64, ESR_ELx_EC_DABT_CUR,
				dabt_handler);

	expect_sea = mode == RO_PT_AF_CLEAR;
	sync_global_to_guest(vm, expect_sea);
	setup_vncr_page(vm, mode);
	sync_global_to_guest(vm, vncr_va);

	timed_out = 0;
	TEST_ASSERT(!setitimer(ITIMER_REAL, &arm, NULL), "setitimer failed");
	do {
		ret = __vcpu_run(vcpu);
		err = errno;
	} while (ret && err == EINTR && !timed_out);
	TEST_ASSERT(!setitimer(ITIMER_REAL, &disarm, NULL),
		    "setitimer disarm failed");

	if (ret && err == EINTR && timed_out)
		TEST_FAIL("%s: vCPU made no progress in %ds (%lu exits)",
			  mode_name[mode], TIMEOUT_SEC,
			  vcpu_get_stat(vcpu, exits));
	errno = err;
	TEST_ASSERT(!ret, KVM_IOCTL_ERROR(KVM_RUN, ret));

	switch (get_ucall(vcpu, &uc)) {
	case UCALL_DONE:
		ksft_test_result_pass("%s\n", mode_name[mode]);
		break;
	case UCALL_ABORT:
		REPORT_GUEST_ASSERT(uc);
		break;
	default:
		TEST_FAIL("%s: unexpected ucall %lu", mode_name[mode], uc.cmd);
	}

	kvm_vm_free(vm);
}

int main(void)
{
	struct sigaction sa = { .sa_handler = sigalrm_handler };

	check_prerequisites();
	TEST_ASSERT(!sigaction(SIGALRM, &sa, NULL), "sigaction failed");

	ksft_print_header();
	ksft_set_plan(NR_TEST_MODES);

	run_test(RW_PT_AF_CLEAR);
	run_test(RO_PT_AF_SET);
	run_test(RO_PT_AF_CLEAR);

	ksft_finished();
}
