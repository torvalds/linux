/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * CRC64 using ARM64 PMULL instructions
 */

#include <linux/cpufeature.h>
#include <asm/cputype.h>
#include <asm/simd.h>
#include <linux/minmax.h>
#include <linux/sizes.h>

u64 crc64_nvme_neon(u64 crc, const u8 *p, size_t len);
u64 crc64_nvme_neon_pmull_eor3(u64 crc, const u8 *p, size_t len);

static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_pmull);
static __ro_after_init DEFINE_STATIC_KEY_FALSE(have_eor3);

#define crc64_be_arch crc64_be_generic

static inline u64 crc64_nvme_arch(u64 crc, const u8 *p, size_t len)
{
	if (static_branch_likely(&have_pmull) && len >= 128 &&
	    likely(may_use_simd())) {
		scoped_ksimd() {
			if (static_branch_likely(&have_eor3))
				crc = crc64_nvme_neon_pmull_eor3(crc, p, len);
			else
				crc = crc64_nvme_neon(crc, p, len);
		}

		return crc;
	}
	return crc64_nvme_generic(crc, p, len);
}

#define crc64_mod_init_arch crc64_mod_init_arch
static void crc64_mod_init_arch(void)
{
	/*
	 * On Neoverse N2, EOR3 can only issue on V0 pipeline, which PMULL
	 * also uses, so the EOR3 variant has lower throughput than plain EOR
	 * as per documentation in Arm Neoverse N2 Software Optimization Guide.
	 */
	static const struct midr_range eor3_slow_cpus[] = {
		MIDR_ALL_VERSIONS(MIDR_NEOVERSE_N2),
		{}
	};

	if (cpu_have_named_feature(PMULL)) {
		static_branch_enable(&have_pmull);

		if (cpu_have_named_feature(SHA3) &&
		    !is_midr_in_range_list(eor3_slow_cpus))
			static_branch_enable(&have_eor3);
	}
}
