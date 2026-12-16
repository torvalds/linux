/* SPDX-License-Identifier: GPL-2.0 */

#if !defined(__ARM64_KVM_HYPEVENTS_H_) || defined(HYP_EVENT_MULTI_READ)
#define __ARM64_KVM_HYPEVENTS_H_

#include <asm/esr.h>

#ifdef __KVM_NVHE_HYPERVISOR__
#include <asm/kvm_hyp.h>

#include <nvhe/trace.h>
#endif

#ifndef __HYP_ENTER_EXIT_REASON
#define __HYP_ENTER_EXIT_REASON
enum hyp_enter_exit_reason {
	HYP_REASON_SMC = ESR_ELx_EC_MAX + 1,
	HYP_REASON_PSCI,
	HYP_REASON_IRQ,
	HYP_REASON_ERET,
	HYP_REASON_USE_ESR, /* trace_hyp_enter() only, resolved to ESR_EL2.EC */
};
#endif

HYP_EVENT(hyp_enter,
	HE_PROTO(struct kvm_cpu_context *host_ctxt, u8 reason),
	HE_STRUCT(
		he_field(u8, reason)
		he_field(pid_t, vcpu)
	),
	HE_ASSIGN(
		__entry->reason = reason == HYP_REASON_USE_ESR ?
			ESR_ELx_EC(read_sysreg_el2(SYS_ESR)) : reason;
		__entry->vcpu = __tracing_get_vcpu_pid(host_ctxt);
	),
	HE_PRINTK("from=%s reason=%s vcpu=%d",
		  __hyp_enter_exit_str(__entry->reason, __entry->vcpu),
		  __hyp_enter_exit_reason_str(__entry->reason),
		  __entry->vcpu)
);

HYP_EVENT(hyp_exit,
	HE_PROTO(struct kvm_cpu_context *host_ctxt, u8 reason),
	HE_STRUCT(
		he_field(u8, reason)
		he_field(pid_t, vcpu)
	),
	HE_ASSIGN(
		__entry->reason = reason;
		__entry->vcpu = __tracing_get_vcpu_pid(host_ctxt);
	),
	HE_PRINTK("to=%s reason=%s vcpu=%d",
		  __hyp_enter_exit_str(__entry->reason, __entry->vcpu),
		  __hyp_enter_exit_reason_str(__entry->reason),
		  __entry->vcpu)
);

HYP_EVENT(selftest,
	HE_PROTO(u64 id),
	HE_STRUCT(
		he_field(u64, id)
	),
	HE_ASSIGN(
		__entry->id = id;
	),
	RE_PRINTK("id=%llu", __entry->id)
);

HYP_EVENT(host_hvc,
	HE_PROTO(u32 id, u64 x1),
	HE_STRUCT(
		he_field(u32, id)
		he_field(u64, x1)
	),
	HE_ASSIGN(
		__entry->id = id;
		__entry->x1 = x1;
	),
	HE_PRINTK("id=0x%x x1=0x%llx", __entry->id, __entry->x1)
);

HYP_EVENT(guest_hvc,
	HE_PROTO(u32 id, u64 x0),
	HE_STRUCT(
		he_field(u32, id)
		he_field(u64, x0)
	),
	HE_ASSIGN(
		__entry->id = id;
		__entry->x0 = x0;
	),
	HE_PRINTK("id=0x%x x0=0x%llx", __entry->id, __entry->x0)
);

/*
 * trace_hyp_printk() has too many specificities to be declared with HYP_EVENT().
 * However, we can use a REMOTE_EVENT macro to automatically do the declaration
 * for the kernel side.
 */
REMOTE_EVENT_CUSTOM_PRINTK(hyp_printk,
	0, /* id will be overwritten during hyp event init */
	RE_STRUCT(
		re_field(u16, fmt_id)
		re_field(u64, args[])
	),
	__hyp_trace_printk(evt, seq)
);
#endif
