// SPDX-License-Identifier: GPL-2.0
#include <test_progs.h>
#include "struct_ops_direct.skel.h"
#include "struct_ops_direct_fail.skel.h"

static u64 run_cnt(const struct bpf_program *prog)
{
	struct bpf_prog_info info = {};
	u32 len = sizeof(info);

	ASSERT_OK(bpf_prog_get_info_by_fd(bpf_program__fd(prog), &info, &len), "prog_info");
	return info.run_cnt;
}

void test_struct_ops_direct(void)
{
	struct struct_ops_direct *skel;
	int stats_fd;

#if !defined(__x86_64__) && !defined(__aarch64__)
	test__skip();
	return;
#endif
	RUN_TESTS(struct_ops_direct_fail);

	skel = struct_ops_direct__open_and_load();
	if (!ASSERT_OK_PTR(skel, "open_and_load"))
		return;
	stats_fd = bpf_enable_stats(BPF_STATS_RUN_TIME);
	ASSERT_OK_FD(stats_fd, "enable_stats");
	/* This runs the programs */
	ASSERT_OK(struct_ops_direct__attach(skel), "attach");
	ASSERT_EQ(skel->bss->args_ok, 2, "args_ok");
	ASSERT_EQ(run_cnt(skel->progs.args), 2, "run_cnt");
	ASSERT_EQ(run_cnt(skel->progs.sleep), 1, "run_cnt of sleepable");
	close(stats_fd);
	struct_ops_direct__destroy(skel);
}
