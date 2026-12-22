// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "bpf_experimental.h"
#include <bpf_arena_common.h>

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 16);
#ifdef __TARGET_ARCH_arm64
	__ulong(map_extra, 0x1ull << 32);
#else
	__ulong(map_extra, 0x1ull << 44);
#endif
} arena SEC(".maps");

int mul_result;

SEC("?raw_tp/sys_enter")
int not_attached(void *ctx)
{
	return 0;
}

SEC("struct_ops/none")
int BPF_PROG(not_loaded)
{
	return 0;
}

/* The map turns it on */
SEC("?struct_ops/test_2")
void BPF_PROG(mul_args, int a, int b)
{
	mul_result = a * b;
}

SEC("syscall")
int alloc_arena_page(void *ctx)
{
	return bpf_arena_alloc_pages(&arena, NULL, 1, NUMA_NO_NODE, 0) ? 7 : 0;
}

struct bpf_testmod_ops___places {
	int data;
	void (*test_2)(int a, int b);
	int (*none)(void);
};

SEC("?.struct_ops.link")
struct bpf_testmod_ops___places not_created = {
	.none = (void *)not_loaded,
};

SEC(".struct_ops.link")
struct bpf_testmod_ops___places mul_ops = {
	.data = 6,
	.test_2 = (void *)mul_args,
};

char _license[] SEC("license") = "GPL";
