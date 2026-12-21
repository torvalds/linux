# SPDX-License-Identifier: GPL-2.0

CFLAGS += $(KHDR_INCLUDES)
TEST_GEN_PROGS := devpts_pts anon_inode_test kernfs_test fclog ustat_test rw_hint_test open_o_creat_o_dir
TEST_GEN_PROGS += idmapped_tmpfile pseudo_backing_test readdir_fault_test readdir_eof_test fspick_reconfigure_test
TEST_GEN_PROGS_EXTENDED := dnotify_test
TEST_GEN_PROGS += mgtime_test

LOCAL_HDRS += readdir_hold.h

LOCAL_HDRS += wrappers.h freeze/loop_util.h

include ../lib.mk

$(OUTPUT)/idmapped_tmpfile: LDLIBS += -lcap
$(OUTPUT)/idmapped_tmpfile: utils.c
$(OUTPUT)/readdir_fault_test: LDLIBS += -pthread
