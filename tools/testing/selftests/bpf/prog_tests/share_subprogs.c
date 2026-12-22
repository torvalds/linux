// SPDX-License-Identifier: GPL-2.0
#include <test_progs.h>
#include <network_helpers.h>
#include <linux/pkt_cls.h>
#include "share_subprogs.skel.h"
#include "share_subprogs_arena.skel.h"
#include "share_subprogs_signed.lskel.h"

static int run(int fd)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts, .data_in = &pkt_v4, .data_size_in = sizeof(pkt_v4));

	return bpf_prog_test_run_opts(fd, &opts) ?: opts.retval;
}

static __u32 owner_of(int fd)
{
	struct bpf_prog_info info = {};
	__u32 len = sizeof(info);

	ASSERT_OK(bpf_prog_get_info_by_fd(fd, &info, &len), "info");
	return info.owner_prog_id;
}

static const char *stdout_of(int fd)
{
	static char buf[16];

	memset(buf, 0, sizeof(buf));
	bpf_prog_stream_read(fd, BPF_STREAM_STDOUT, buf, sizeof(buf) - 1, NULL);
	return buf;
}

static void test_calls(struct share_subprogs *skel)
{
	int first = bpf_program__fd(skel->progs.first);
	int second = bpf_program__fd(skel->progs.second);
	struct share_subprogs *tracer;
	int owner;

	ASSERT_EQ(owner_of(first), owner_of(second), "one owner");
	owner = bpf_prog_get_fd_by_id(owner_of(first));
	if (ASSERT_OK_FD(owner, "owner")) {
		ASSERT_EQ(run(owner), -EINVAL, "run of the owner");
		close(owner);
	}

	tracer = share_subprogs__open();
	if (!ASSERT_OK_PTR(tracer, "open"))
		return;
	bpf_program__set_autoload(tracer->progs.tracer, true);
	bpf_program__set_attach_target(tracer->progs.tracer, second, "add_up");
	if (!ASSERT_OK(share_subprogs__load(tracer), "load"))
		goto out;
	tracer->links.tracer = bpf_program__attach(tracer->progs.tracer);
	ASSERT_EQ(run(first), 4, "first");
	ASSERT_EQ(run(second), 32, "second");
	ASSERT_EQ(run(bpf_program__fd(skel->progs.third)), 5, "third");
	ASSERT_EQ(tracer->bss->traced, 2, "traced");
	ASSERT_STREQ(stdout_of(first), "1", "stream of first");
	ASSERT_STREQ(stdout_of(second), "10", "stream of second");
out:
	share_subprogs__destroy(tracer);
}

static void test_cancel(struct share_subprogs *skel)
{
	int refs = run(bpf_program__fd(skel->progs.refs));

	ASSERT_NEQ(owner_of(bpf_program__fd(skel->progs.keeps)), 0, "shared");
	ASSERT_EQ(run(bpf_program__fd(skel->progs.keeps)), TC_ACT_SHOT, "keeps");
	ASSERT_EQ(run(bpf_program__fd(skel->progs.gives)), TC_ACT_SHOT, "gives");
	ASSERT_EQ(run(bpf_program__fd(skel->progs.refs)), refs, "refs");
}

static void test_arena(void)
{
	struct share_subprogs_arena *skel = share_subprogs_arena__open_and_load();

	if (ASSERT_OK_PTR(skel, "load"))
		ASSERT_EQ(owner_of(bpf_program__fd(skel->progs.arena_1)), 0, "copies");
	share_subprogs_arena__destroy(skel);
}

static void test_value(void)
{
	struct share_subprogs *skel = share_subprogs__open();
	struct bpf_insn *insns = NULL;
	__u32 cnt;
	int fd;

	if (!ASSERT_OK_PTR(skel, "open"))
		return;
	bpf_map__set_autocreate(skel->maps.value, true);
	bpf_map__set_autocreate(skel->maps.thrown, true);
	if (!ASSERT_OK(share_subprogs__load(skel), "load"))
		goto out;
	ASSERT_EQ(owner_of(bpf_program__fd(skel->progs.thrown_1)), 0, "copies");
	fd = bpf_program__fd(skel->progs.value_2);
	ASSERT_NEQ(owner_of(fd), 0, "shared");
	/* the landing pad is the last 'r0 = 1' */
	if (ASSERT_OK(get_xlated_program(fd, &insns, &cnt), "xlated")) {
		while (--cnt && insns[cnt].code != (BPF_ALU64 | BPF_MOV | BPF_K))
			;
		ASSERT_EQ(insns[cnt].imm, 1, "value");
	}
	free(insns);
out:
	share_subprogs__destroy(skel);
}

static int run_tp(int fd)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts);

	return bpf_prog_test_run_opts(fd, &opts) ?: opts.retval;
}

static void test_once(void)
{
	static char log[1 << 20];
	LIBBPF_OPTS(bpf_object_open_opts, opts, .kernel_log_buf = log, .kernel_log_level = 2,
		    .kernel_log_size = sizeof(log));
	struct share_subprogs *skel = share_subprogs__open_opts(&opts);
	struct bpf_program *prog;
	char *safe;

	if (!ASSERT_OK_PTR(skel, "open"))
		return;
	bpf_object__for_each_program(prog, skel->obj)
		bpf_program__set_autoload(prog, false);
	bpf_map__set_autocreate(skel->maps.once, true);
	if (ASSERT_OK(share_subprogs__load(skel), "load")) {
		ASSERT_NEQ(owner_of(bpf_program__fd(skel->progs.once_2)), 0, "shared");
		safe = strstr(log, "('set_opt') is safe");
		if (ASSERT_OK_PTR(safe, "checked"))
			ASSERT_NULL(strstr(safe + 1, "('set_opt') is safe"), "once");
	}
	share_subprogs__destroy(skel);
}

static void test_signed(void)
{
	struct share_subprogs_signed_lskel *skel = share_subprogs_signed_lskel__open();

	if (!ASSERT_OK_PTR(skel, "open"))
		return;
	skel->keyring_id = KEY_SPEC_SESSION_KEYRING;
	if (!ASSERT_OK(share_subprogs_signed_lskel__load(skel), "load"))
		goto out;
	ASSERT_NEQ(owner_of(skel->progs.test_2.prog_fd), 0, "struct_ops");
	ASSERT_GT(share_subprogs_signed_lskel__ops__attach(skel), 0, "attach");
	ASSERT_EQ(skel->bss->sum, 18, "sum");
	ASSERT_NEQ(owner_of(skel->progs.tp_2.prog_fd), 0, "raw_tp");
	ASSERT_EQ(run_tp(skel->progs.tp_2.prog_fd), run_tp(skel->progs.tp_alone.prog_fd), "count");
	ASSERT_EQ(owner_of(skel->progs.invalid_together.prog_fd), 0, "copies");
out:
	share_subprogs_signed_lskel__destroy(skel);
}

static void test_pair(const char *name)
{
	struct share_subprogs *skel = share_subprogs__open();

	if (!ASSERT_OK_PTR(skel, "open"))
		return;
	bpf_map__set_autocreate(bpf_object__find_map_by_name(skel->obj, name), true);
	ASSERT_ERR(share_subprogs__load(skel), "load");
	share_subprogs__destroy(skel);
}

void serial_test_share_subprogs(void)
{
	static const char * const pairs[] = {
		"helper", "kfunc", "nested", "callback", "unwind", "context",
		"cookie", "sleep", "rcu", "rcu_global",
	};
	struct share_subprogs *skel;
	int i, fd;

	skel = share_subprogs__open_and_load();
	if (skel ? skel->kconfig->CONFIG_UNWINDER_FRAME_POINTER : errno == ENOTSUPP) {
		share_subprogs__destroy(skel);
		test__skip();
		return;
	}
	if (!ASSERT_OK_PTR(skel, "load"))
		return;
	if (test__start_subtest("calls"))
		test_calls(skel);
	if (test__start_subtest("cancel"))
		test_cancel(skel);
	if (test__start_subtest("may_goto"))
		ASSERT_EQ(owner_of(bpf_program__fd(skel->progs.may_goto_1)), 0, "copies");
	if (test__start_subtest("global"))
		ASSERT_EQ(owner_of(bpf_program__fd(skel->progs.global_1)), 0, "copies");
	if (test__start_subtest("stuck"))
		ASSERT_EQ(owner_of(bpf_program__fd(skel->progs.stuck_1)), 0, "copies");
	if (test__start_subtest("tp_ctx")) {
		ASSERT_NEQ(owner_of(bpf_program__fd(skel->progs.tp_2)), 0, "shared");
		ASSERT_EQ(run_tp(bpf_program__fd(skel->progs.tp_2)), -EINVAL, "no ctx");
	}
	if (test__start_subtest("once"))
		test_once();
	if (test__start_subtest("arena"))
		test_arena();
	if (test__start_subtest("value"))
		test_value();

	fd = dup(bpf_program__fd(skel->progs.second));
	share_subprogs__destroy(skel);
	if (test__start_subtest("last_entry")) {
		kern_sync_rcu();
		ASSERT_EQ(run(fd), 32, "run");
	}
	close(fd);

	if (test__start_subtest("signed"))
		test_signed();
	for (i = 0; i < ARRAY_SIZE(pairs); i++)
		if (test__start_subtest(pairs[i]))
			test_pair(pairs[i]);
}
