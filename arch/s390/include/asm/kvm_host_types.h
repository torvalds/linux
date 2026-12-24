/* SPDX-License-Identifier: GPL-2.0 */

#ifndef ASM_KVM_HOST_TYPES_H
#define ASM_KVM_HOST_TYPES_H

#include <linux/types.h>

/*
 * Stores machine check info from the lowcore for machine checks that occur
 * while a guest is running. The lowcore fields may be overwritten by a
 * subsequent host machine check before high-level handling runs.
 */
struct mcck_volatile_info {
	__u64 mcic;
	__u64 failing_storage_address;
	__u32 ext_damage_code;
	__u32 reserved;
};

#ifdef KVM_S390_ARM64
#include <asm/kvm_host_arm64_types.h>
#else
#include <asm/kvm_host_s390_types.h>
#endif /* KVM_S390_ARM64 */

#endif /* ASM_KVM_HOST_TYPES_H */
