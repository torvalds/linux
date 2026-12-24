# SPDX-License-Identifier: GPL-2.0
SUBDIRS := functional

TEST_PROGS := run.sh

include ../lib.mk
include $(selfdir)/build_report.mk

all:
	@ret=$(if $(SUBDIRS),1,0); for DIR in $(SUBDIRS); do	\
		BUILD_TARGET=$(OUTPUT)/$$DIR;			\
		mkdir -p $$BUILD_TARGET &&			\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;	\
		status=$$?;					\
		if [ -e $$DIR/$(TEST_PROGS) ]; then		\
			rsync -a $$DIR/$(TEST_PROGS) $$BUILD_TARGET/ || \
				[ $$status -ne 0 ] || status=1;	\
		fi;						\
		$(call ksft_record_build_status,all,futex/$$DIR); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;			\
	done; exit $$ret

override define INSTALL_RULE
	mkdir -p $(INSTALL_PATH)
	install -t $(INSTALL_PATH) $(TEST_PROGS) $(TEST_PROGS_EXTENDED) $(TEST_FILES)

	@ret=$(if $(SUBDIRS),1,0); for SUBDIR in $(SUBDIRS); do \
		BUILD_TARGET=$(OUTPUT)/$$SUBDIR;	\
		mkdir -p $$BUILD_TARGET &&		\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$SUBDIR INSTALL_PATH=$(INSTALL_PATH)/$$SUBDIR install; \
		status=$$?;				\
		$(call ksft_record_build_status,install,futex/$$SUBDIR); \
		$(if $(FORCE_TARGETS),[ $$status -eq 0 ] || exit $$status;) \
		[ $$status -eq 0 ] && ret=0;		\
	done; exit $$ret
endef

override define CLEAN
	@for DIR in $(SUBDIRS); do		\
		BUILD_TARGET=$(OUTPUT)/$$DIR;	\
		mkdir $$BUILD_TARGET  -p;	\
		$(MAKE) OUTPUT=$$BUILD_TARGET -C $$DIR $@;\
	done
endef
