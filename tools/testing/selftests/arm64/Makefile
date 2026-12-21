# SPDX-License-Identifier: GPL-2.0

# When ARCH not overridden for crosscompiling, lookup machine
ARCH ?= $(shell uname -m 2>/dev/null || echo not)

ifneq (,$(filter $(ARCH),aarch64 arm64))
ARM64_SUBTARGETS ?= tags signal pauth fp mte bti abi gcs poe ptrace
else
ARM64_SUBTARGETS :=
endif

CFLAGS := -Wall -O2 -g

# A proper top_srcdir is needed by KSFT(lib.mk)
top_srcdir = $(realpath ../../../../)

# Additional include paths needed by kselftest.h and local headers
CFLAGS += -I$(top_srcdir)/tools/testing/selftests/

CFLAGS += $(KHDR_INCLUDES)

CFLAGS += -I$(top_srcdir)/tools/include

OUTPUT ?= $(CURDIR)

export CFLAGS
export top_srcdir

include $(top_srcdir)/tools/testing/selftests/build_report.mk

all:
	@ret=$(if $(ARM64_SUBTARGETS),1,0);				\
	for DIR in $(ARM64_SUBTARGETS); do				\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		mkdir -p $$BUILD_TARGET &&			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
		status=$$?;					\
		$(call ksft_record_build_status,all,arm64/$$DIR); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;			\
	done; exit $$ret

install: all
	@ret=$(if $(ARM64_SUBTARGETS),1,0);				\
	for DIR in $(ARM64_SUBTARGETS); do				\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
		status=$$?;					\
		$(call ksft_record_build_status,install,arm64/$$DIR); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;			\
	done; exit $$ret

run_tests: all
	@for DIR in $(ARM64_SUBTARGETS); do				\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
	done

# Avoid any output on non arm64 on emit_tests
emit_tests:
	@ret=$(if $(ARM64_SUBTARGETS),1,0);				\
	for DIR in $(ARM64_SUBTARGETS); do				\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
		status=$$?;					\
		$(call ksft_record_build_status,install,arm64/$$DIR); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;			\
	done; exit $$ret

clean:
	@for DIR in $(ARM64_SUBTARGETS); do				\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
	done

.PHONY: all clean install run_tests emit_tests
