// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include "../test_kmods/bpf_testmod.h"
#include "bpf_misc.h"

char _license[] SEC("license") = "GPL";

SEC("struct_ops")
__failure __msg("R1 invalid mem access 'trusted_ptr_or_null_'")
bool no_null_check(struct task_struct *task)
{
	return task->pid;
}

SEC(".struct_ops.link")
struct bpf_testmod_direct_ops ops = {
	.args = (void *)no_null_check,
};
