// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include "../test_kmods/bpf_testmod.h"
#include "../test_kmods/bpf_testmod_kfunc.h"

char _license[] SEC("license") = "GPL";

int args_ok;

SEC("struct_ops")
#ifdef __BPF_FEATURE_STACK_ARGUMENT
bool args(struct task_struct *task, u8 a, s8 b, u16 c, int x, s16 d, u64 e, u8 f, s8 g)
{
	if (d != (s16)0x8004 || e != 5 || f != 0x86 || g != (s8)0x87)
		return false;
#else
bool args(struct task_struct *task, u8 a, s8 b, u16 c, int x)
{
#endif
	if (task && task->pid == (u32)bpf_get_current_pid_tgid() && task->bpf_ctx &&
	    a == 0x81 && b == (s8)0x82 && c == 0x8003)
		args_ok++;
	return x & 1;	/* clang returns x */
}

SEC("struct_ops.s")
int sleep(void)
{
	bpf_kfunc_call_test_sleepable();
	return 0;
}

SEC(".struct_ops.link")
struct bpf_testmod_direct_ops ops = {
	.args = (void *)args,	/* not all clangs support nine arguments */
	.sleep = sleep,
};
