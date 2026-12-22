// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include "bpf_experimental.h"

char _license[] SEC("license") = "GPL";

struct {
	__uint(type, BPF_MAP_TYPE_ARENA);
	__uint(map_flags, BPF_F_MMAPABLE);
	__uint(max_entries, 1);
} arena SEC(".maps");

/* Only arena_2 has something to release when the load faults */
static __noinline int peek(int locks)
{
	int *p = NULL, v;

	asm volatile ("" :: "r"(&arena));
	bpf_addr_space_cast(p, 0, 1);
	if (locks)
		bpf_rcu_read_lock();
	barrier_var(locks);
	v = *(volatile int *)p;
	barrier_var(locks);
	if (locks)
		bpf_rcu_read_unlock();
	return v;
}

SEC("tc")
int arena_1(struct __sk_buff *skb)
{
	return peek(0);
}

SEC("tc")
int arena_2(struct __sk_buff *skb)
{
	return peek(1);
}
