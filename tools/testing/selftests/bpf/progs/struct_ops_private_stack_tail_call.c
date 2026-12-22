// SPDX-License-Identifier: GPL-2.0

#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "../test_kmods/bpf_testmod.h"

char _license[] SEC("license") = "GPL";

int val;

/* 400 bytes of stack: test_1 requests a private stack, and this one gets it */
SEC("struct_ops")
int BPF_PROG(test_1_big_stack)
{
	volatile int a[100] = {};

	a[10] = 1;
	val = a[10];
	return 0;
}

/* Under BPF_PRIV_STACK_MIN_SIZE: no private stack */
SEC("struct_ops")
int BPF_PROG(test_1_small_stack)
{
	volatile int a[4] = {};

	a[1] = 2;
	val = a[1];
	return 0;
}

SEC(".struct_ops")
struct bpf_testmod_ops3 testmod_big = {
	.test_1 = (void *)test_1_big_stack,
};

SEC(".struct_ops")
struct bpf_testmod_ops3 testmod_small = {
	.test_1 = (void *)test_1_small_stack,
};

struct {
	__uint(type, BPF_MAP_TYPE_PROG_ARRAY);
	__uint(max_entries, 2);
	__type(key, __u32);
	__type(value, __u32);
} prog_array SEC(".maps");
