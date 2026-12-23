TESTMODS_DIR := $(realpath $(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
KDIR ?= /lib/modules/$(shell uname -r)/build

obj-m += test_klp_meminfo_lp.o \
	test_klp_meminfo_lp2.o \
	test_klp_callbacks_busy.o \
	test_klp_callbacks_demo.o \
	test_klp_callbacks_demo2.o \
	test_klp_callbacks_mod.o \
	test_klp_cmdline_kp.o \
	test_klp_cmdline_lp.o \
	test_klp_mod_patch.o \
	test_klp_mod_target.o \
	test_klp_shadow_vars.o \
	test_klp_state.o \
	test_klp_state2.o \
	test_klp_state3.o \
	test_klp_syscall_getpid.o

# The kernel Makefile would take an O= or KBUILD_OUTPUT passed on from the
# selftests build as its build directory, instead of KDIR or, for clean,
# the source tree. Drop them.
modules clean: MAKEOVERRIDES := $(filter-out O=% KBUILD_OUTPUT=%,$(MAKEOVERRIDES))

# Build the modules only if KDIR exists and its kernel was configured with
# CONFIG_LIVEPATCH, as recorded in include/config/auto.conf. If that cannot
# be read, still try the build, so that a KDIR that is not a kernel build
# directory fails the build instead of being skipped.
KDIR_CONFIG := $(KDIR)/include/config/auto.conf
ifneq ("$(wildcard $(KDIR))", "")
ifneq ($(shell [ -r "$(KDIR_CONFIG)" ] && ! grep -qx 'CONFIG_LIVEPATCH=y' "$(KDIR_CONFIG)" && echo n),n)
BUILD_TEST_MODS := y
endif
endif

modules:
ifdef BUILD_TEST_MODS
	$(Q)env -u KBUILD_OUTPUT $(MAKE) -C $(KDIR) modules KBUILD_EXTMOD=$(TESTMODS_DIR)
endif

# Cleaning external modules needs no configured kernel, so clean them
# through the kernel source tree that contains this directory.
clean:
	$(Q)env -u KBUILD_OUTPUT $(MAKE) -C $(TESTMODS_DIR)/../../../../.. \
		clean KBUILD_EXTMOD=$(TESTMODS_DIR)
