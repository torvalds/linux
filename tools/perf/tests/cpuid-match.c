// SPDX-License-Identifier: GPL-2.0
#include <linux/compiler.h>
#include <stddef.h>

#include "dwarf-regs.h"
#include "tests.h"
#include "util/header.h"

static int test__cpuid_match_arm64(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	/* midr with no leading zeros matches */
	if (strcmp_cpuid_str(EM_AARCH64, "0x410fd0c0", "0x00000000410fd0c0"))
		return -1;
	/* Upper case matches */
	if (strcmp_cpuid_str(EM_AARCH64, "0x410fd0c0", "0x00000000410FD0C0"))
		return -1;
	/* r0p0 = r0p0 matches */
	if (strcmp_cpuid_str(EM_AARCH64, "0x00000000410fd480", "0x00000000410fd480"))
		return -1;
	/* r0p1 > r0p0 matches */
	if (strcmp_cpuid_str(EM_AARCH64, "0x00000000410fd480", "0x00000000410fd481"))
		return -1;
	/* r1p0 > r0p0 matches*/
	if (strcmp_cpuid_str(EM_AARCH64, "0x00000000410fd480", "0x00000000411fd480"))
		return -1;
	/* r0p0 < r0p1 doesn't match */
	if (!strcmp_cpuid_str(EM_AARCH64, "0x00000000410fd481", "0x00000000410fd480"))
		return -1;
	/* r0p0 < r1p0 doesn't match */
	if (!strcmp_cpuid_str(EM_AARCH64, "0x00000000411fd480", "0x00000000410fd480"))
		return -1;
	/* Different CPU doesn't match */
	if (!strcmp_cpuid_str(EM_AARCH64, "0x00000000410fd4c0", "0x00000000430f0af0"))
		return -1;
	/* Non-hex and malformed CPUIDs don't match */
	TEST_ASSERT_VAL("non-hex testcpu",
			strcmp_cpuid_str(EM_AARCH64, "0x0000000000000000", "testcpu"));
	TEST_ASSERT_VAL("non-hex x86",
			strcmp_cpuid_str(EM_AARCH64, "0x0000000000000000", "GenuineIntel-6-55-4"));
	TEST_ASSERT_VAL("trailing garbage",
			strcmp_cpuid_str(EM_AARCH64, "0x410fd0c0", "0x410fd0c0xyz"));
	TEST_ASSERT_VAL("empty hex prefix",
			strcmp_cpuid_str(EM_AARCH64, "0x0000000000000000", "0x"));

	return 0;
}

static int test__cpuid_match_exact(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	/* The test and common tables are compared exactly. */
	TEST_ASSERT_VAL("same", !strcmp_cpuid_str(EM_NONE, "testcpu", "testcpu"));
	TEST_ASSERT_VAL("different", strcmp_cpuid_str(EM_NONE, "common", "testcpu"));
	TEST_ASSERT_VAL("no regex", strcmp_cpuid_str(EM_NONE, "test.*", "testcpu"));
	return 0;
}

static int test__cpuid_match_x86(struct test_suite *test __maybe_unused,
				 int subtest __maybe_unused)
{
	const char *zen3 = "AuthenticAMD-25-([245][[:xdigit:]]|[[:xdigit:]])";

	/* Stepping specific entries. */
	TEST_ASSERT_VAL("stepping match",
			!strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-55-[01234]",
					  "GenuineIntel-6-55-4"));
	TEST_ASSERT_VAL("stepping mismatch",
			strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-55-[56789ABCDEF]",
					 "GenuineIntel-6-55-4"));
	/* The stepping is ignored when the entry isn't stepping specific. */
	TEST_ASSERT_VAL("ignore stepping",
			!strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-(97|9A|B7|BA|BF)",
					  "GenuineIntel-6-B7-1"));
	TEST_ASSERT_VAL("model mismatch",
			strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-(97|9A|B7|BA|BF)",
					 "GenuineIntel-6-55-4"));
	/* HEADER_CPUID is "vendor,family,model,step" in decimal, model 85 is 0x55. */
	TEST_ASSERT_VAL("header stepping match",
			!strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-55-[01234]",
					  "GenuineIntel,6,85,4"));
	TEST_ASSERT_VAL("header ignore stepping",
			!strcmp_cpuid_str(EM_X86_64, zen3, "AuthenticAMD,25,33,2"));
	/* 32-bit x86 uses the same comparison. */
	TEST_ASSERT_VAL("i386", !strcmp_cpuid_str(EM_386, "GenuineIntel-6-55-[01234]",
						  "GenuineIntel-6-55-4"));
	/* Incomplete or non-x86 CPUIDs don't match stepping-specific entries. */
	TEST_ASSERT_VAL("incomplete x86",
			strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-55-[01234]",
					 "GenuineIntel-6-55"));
	TEST_ASSERT_VAL("non-x86",
			strcmp_cpuid_str(EM_X86_64, "GenuineIntel-6-55-[01234]", "testcpu"));
	return 0;
}

static int test__cpuid_match_powerpc(struct test_suite *test __maybe_unused,
				     int subtest __maybe_unused)
{
	TEST_ASSERT_VAL("pvr match",
			!strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "0x004e0200"));
	TEST_ASSERT_VAL("pvr mismatch",
			strcmp_cpuid_str(EM_PPC64, "0x0080[[:xdigit:]]{4}", "0x004e0200"));
	/* HEADER_CPUID is "pvr_ver,pvr_rev" in decimal. */
	TEST_ASSERT_VAL("header pvr match",
			!strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "78,512"));
	TEST_ASSERT_VAL("header pvr mismatch",
			strcmp_cpuid_str(EM_PPC64, "0x0080[[:xdigit:]]{4}", "78,512"));
	/* Out-of-range or negative PVR fields must not wrap into a valid PVR. */
	TEST_ASSERT_VAL("header pvr overflow ver",
			strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "65614,513"));
	TEST_ASSERT_VAL("header pvr overflow rev",
			strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "78,65536"));
	TEST_ASSERT_VAL("header pvr negative ver",
			strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "-65458,513"));
	TEST_ASSERT_VAL("header pvr negative rev",
			strcmp_cpuid_str(EM_PPC64, "0x004e[[:xdigit:]]{4}", "78,-1"));
	return 0;
}

static int test__cpuid_match_regex(struct test_suite *test __maybe_unused,
				   int subtest __maybe_unused)
{
	/* Three hyphens in a RISC-V CPUID regex don't imply an x86 stepping. */
	TEST_ASSERT_VAL("riscv match",
			!strcmp_cpuid_str(EM_RISCV,
					  "0x489-0x8000000000000[1-6]08-0x[9b][[:xdigit:]]+",
					  "0x489-0x8000000000000108-0x91"));
	TEST_ASSERT_VAL("riscv mismatch",
			strcmp_cpuid_str(EM_RISCV,
					 "0x489-0x8000000000000[1-6]08-0x[9b][[:xdigit:]]+",
					 "0x489-0x8000000000000708-0x91"));
	TEST_ASSERT_VAL("s390 match",
			!strcmp_cpuid_str(EM_S390, "^IBM.209[78].*[13]\\.[1-5].[[:xdigit:]]+$",
					  "IBM,2097,705,T01,1.3,002f"));
	/* The whole CPUID must match. */
	TEST_ASSERT_VAL("partial match",
			strcmp_cpuid_str(EM_S390, "IBM,2097", "IBM,2097,705,T01,1.3,002f"));
	return 0;
}

static struct test_case tests__cpuid_match[] = {
	TEST_CASE("arm64 MIDR", cpuid_match_arm64),
	TEST_CASE("Exact test and common tables", cpuid_match_exact),
	TEST_CASE("x86", cpuid_match_x86),
	TEST_CASE("PowerPC", cpuid_match_powerpc),
	TEST_CASE("Regular expression", cpuid_match_regex),
	{ .name = NULL, }
};

struct test_suite suite__cpuid_match = {
	.desc = "CPUID matching",
	.test_cases = tests__cpuid_match,
};
