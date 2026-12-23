# SPDX-License-Identifier: GPL-2.0

# The test modules are built against the kernel in KDIR. When KDIR is not
# set, use the output directory given with O= or KBUILD_OUTPUT if a kernel
# was built there, as with
#   make O=/tmp/kselftest TARGETS=livepatch kselftest
# otherwise the kernel source tree if the kernel was built in it, as with
#   cd tools/testing/selftests/livepatch; make
# and otherwise the build directory of the running kernel, which its
# devel files provide. A kernel was built in a directory if it has a
# Module.symvers.
ifndef KDIR
KBUILD_DIR := $(firstword $(O) $(KBUILD_OUTPUT))
ifneq ($(and $(KBUILD_DIR),$(wildcard $(KBUILD_DIR)/Module.symvers)),)
KDIR := $(KBUILD_DIR)
else ifneq ($(wildcard ../../../../Module.symvers),)
KDIR := ../../../..
else
KDIR := /lib/modules/$(shell uname -r)/build
endif
endif

# test_modules is built from its own directory, so pass KDIR on as an
# absolute path, also when it was given on the command line.
override KDIR := $(abspath $(KDIR))
export KDIR
MAKEOVERRIDES := $(filter-out KDIR=%,$(MAKEOVERRIDES))

TEST_GEN_FILES := test_klp-call_getpid
TEST_GEN_MODS_DIR := test_modules
TEST_PROGS_EXTENDED := functions.sh
TEST_PROGS := \
	test-livepatch.sh \
	test-callbacks.sh \
	test-shadow-vars.sh \
	test-state.sh \
	test-ftrace.sh \
	test-sysfs.sh \
	test-syscall.sh \
	test-kprobe.sh \
	test-provides-obsoletes.sh

TEST_FILES := settings

include ../lib.mk
