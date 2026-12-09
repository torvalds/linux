# SPDX-License-Identifier: GPL-2.0
attestation-y := \
	tsm-mr.o \
	tsm-report.o
obj-$(CONFIG_ATTESTATION) += attestation.o

obj-$(CONFIG_ATTESTATION_AMD_SEV_GUEST) += amd/
obj-$(CONFIG_ATTESTATION_ARM_CCA_GUEST) += arm/
obj-$(CONFIG_ATTESTATION_INTEL_TDX_GUEST) += intel/
