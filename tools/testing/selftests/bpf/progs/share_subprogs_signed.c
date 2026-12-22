// SPDX-License-Identifier: GPL-2.0
#include <vmlinux.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "bpf_experimental.h"
#include "../test_kmods/bpf_testmod.h"

char _license[] SEC("license") = "GPL";

int sum;

static __noinline int add_up(int x)
{
	bpf_rcu_read_lock();
	sum += x;
	bpf_rcu_read_unlock();
	return 0;
}

SEC("struct_ops")
int BPF_PROG(test_1)
{
	return add_up(1);
}

SEC("struct_ops")
void BPF_PROG(test_2, int a, int b)
{
	add_up(a + b);
}

/* The kernel has the members in another order */
struct bpf_testmod_ops___local {
	int data;
	void (*test_2)(int a, int b);
	int (*test_1)(void);
};

SEC(".struct_ops.link")
struct bpf_testmod_ops___local ops = {
	.data = 13,
	.test_2 = (void *)test_2,
	.test_1 = (void *)test_1,
};

/* A program that asks for the cpu runs with preemption disabled */
#define preempt_count() (bpf_get_smp_processor_id(), get_preempt_count() & 0xff)

static __noinline int count(void)
{
	return preempt_count();
}

SEC("raw_tp/sys_enter")
int tp_1(void *ctx)
{
	return count();
}

SEC("raw_tp/sys_enter")
int tp_2(void *ctx)
{
	return count();
}

SEC("raw_tp/sys_enter")
int tp_alone(void *ctx)
{
	return preempt_count();
}

static __noinline __u32 tstamp_type(struct __sk_buff *skb)
{
	return skb->tstamp_type;
}

SEC("tc")
int valid_alone(struct __sk_buff *skb)
{
	return tstamp_type(skb);
}

SEC("tc")
int invalid_together(struct __sk_buff *skb)
{
	return tstamp_type(skb);
}
