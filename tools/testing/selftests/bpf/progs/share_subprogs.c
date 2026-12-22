// SPDX-License-Identifier: GPL-2.0
#include "bpf_tracing_net.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include "bpf_experimental.h"
#include "../test_kmods/bpf_testmod.h"

char _license[] SEC("license") = "GPL";

extern bool CONFIG_UNWINDER_FRAME_POINTER __kconfig __weak;
int zero, traced;

static __noinline int inc(int x)
{
	return x + 1;
}

__noinline int add_up(int x, int y)
{
	bpf_stream_printk(BPF_STDOUT, "%d", x);
	return inc(x) + y;
}

__noinline int throws(int x)
{
	if (x)
		bpf_throw(5);
	return 0;
}

SEC("tc")
int first(struct __sk_buff *skb)
{
	return add_up(1, 2);
}

SEC("tc")
int second(struct __sk_buff *skb)
{
	return inc(zero) + add_up(10, 20);
}

SEC("tc")
int third(struct __sk_buff *skb)
{
	return throws(inc(CONFIG_UNWINDER_FRAME_POINTER));
}

#define TC(name, expr) SEC("tc") int name(struct __sk_buff *skb) { return expr; }
#define DOWN(name, to)						\
	static __noinline __u64 name(__u64 n)				\
	{								\
		while (n > to) {					\
			n--;						\
			barrier_var(n);					\
		}							\
		return n;						\
	}

__u64 big = -1, buf[8];

/* may_goto_1 is checked twice for spin(), the second time without may_goto in down1() */
DOWN(down1, 1)

__noinline int spin(void)
{
	while (*(volatile __u64 *)&big == 1)
		;
	return 0;
}

TC(may_goto_1, spin() + down1(skb->len & 0xffff))
TC(may_goto_2, down1(big))

/* The call in global_1 has no landing pad */
DOWN(down2, 2)

__noinline int bounded(int n)
{
	return down2(n & 0xffff);
}

TC(global_1, bounded(skb->len))
TC(global_2, down2(big))

/* may_goto jumps below a comparator that cannot be cancelled. It's out of bounds for stuck_1. */
struct tree_node {
	struct bpf_rb_node rb;
	struct task_struct __kptr *task;
};

struct bpf_spin_lock lock SEC(".data.tree") __hidden;
struct bpf_rb_root root SEC(".data.tree") __hidden __contains(tree_node, rb);

static __noinline __u64 idx(void)
{
	while (can_loop)
		if (*(volatile __u64 *)&big == 1)
			return 1;
	return 1 << 24;
}

static bool less(struct bpf_rb_node *a, const struct bpf_rb_node *b)
{
	return idx() < zero;
}

TC(stuck_1, buf[idx()])

SEC("tc")
int stuck_2(struct __sk_buff *skb)
{
	struct tree_node *n = bpf_obj_new(typeof(*n));

	if (!n)
		return 0;
	bpf_spin_lock(&lock);
	bpf_rbtree_add(&root, &n->rb, less);
	bpf_spin_unlock(&lock);
	return 0;
}

/* One landing pad in put() is right for both */
static __noinline int put(struct task_struct *task, int release)
{
	struct task_struct *own = release ? NULL : bpf_task_acquire(task);

	while (*(volatile __u64 *)&big)
		;
	if (own)
		bpf_task_release(own);
	if (release)
		bpf_task_release(task);
	return 0;
}

SEC("tc")
int keeps(struct __sk_buff *skb)
{
	struct task_struct *task = bpf_task_from_pid(1);

	if (!task)
		return 0;
	put(task, 0);
	bpf_task_release(task);
	return 0;
}

SEC("tc")
int gives(struct __sk_buff *skb)
{
	struct task_struct *task = bpf_task_from_pid(1);

	return task ? put(task, 1) : 0;
}

SEC("tc")
int refs(struct __sk_buff *skb)
{
	struct task_struct *task = bpf_task_from_pid(1);
	int cnt;

	if (!task)
		return 0;
	cnt = task->rcu_users.refs.counter;
	bpf_task_release(task);
	return cnt;
}

SEC("?fentry")
int BPF_PROG(tracer)
{
	traced++;
	return 0;
}

/* The shared function is valid for one member, and not for the other one */
#define PAIR(test, s, ops, member1, member2, func, arg)			\
	SEC("?struct_ops" s) long test##_1(__u64 *ctx)				\
	{									\
		func(arg);							\
		return 0;							\
	}									\
	SEC("?struct_ops") long test##_2(__u64 *ctx)				\
	{									\
		func(arg);							\
		return 0;							\
	}									\
	SEC("?.struct_ops") struct ops test = {					\
		.member1 = (void *)test##_1,					\
		.member2 = (void *)test##_2,					\
	}

__noinline int set_opt(struct sock *sk __arg_trusted)
{
	int one = 1;

	return bpf_setsockopt(sk, SOL_TCP, TCP_NODELAY, &one, sizeof(one));
}

void bpf_qdisc_watchdog_schedule(struct Qdisc *sch, u64 expire, u64 delta_ns) __ksym;

__noinline int watchdog(struct Qdisc *sch __arg_trusted)
{
	bpf_qdisc_watchdog_schedule(sch, 0, 0);
	return 0;
}

__noinline int nested_fn(struct Qdisc *sch __arg_trusted)
{
	return watchdog(sch);
}

static int arm(__u32 i, struct Qdisc **sch)
{
	bpf_qdisc_watchdog_schedule(*sch, 0, 0);
	return 0;
}

__noinline int loops(struct Qdisc *sch __arg_trusted)
{
	return bpf_loop(1, arm, &sch, 0);
}

__noinline int leaves(int x)
{
	/* unwind_exit */
	if (x)
		asm volatile ("r0 = 5; .byte 0x95, %0, 0, 0, 0, 0, 0, 0;" ::
			      "i"(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? 0x10 : 0x01) : "r0");
	return 0;
}

static __noinline int throws_or_leaves(int x)
{
	if (x == 7)
		bpf_throw(0);
	return leaves(x);
}

__noinline int arg1(__u64 *ctx __arg_ctx)
{
	return ctx[1];
}

SEC("raw_tp") int tp_1(__u64 *ctx) { return arg1(ctx); }
SEC("raw_tp") int tp_2(__u64 *ctx) { return arg1(ctx); }

__noinline int pid(__u64 *ctx __arg_ctx)
{
	struct task_struct *task = (void *)ctx[1];

	return traced = task ? task->pid : 0;
}

static __noinline int sleeps(int *p)
{
	return bpf_copy_from_user(p, sizeof(*p), NULL);
}

struct {
	__uint(type, BPF_MAP_TYPE_DEVMAP);
	__uint(max_entries, 1);
	__type(key, int);
	__type(value, int);
} devmap SEC(".maps");

static __noinline int lookup(int *key)
{
	bpf_rcu_read_lock();
	traced = !bpf_map_lookup_elem(&devmap, key);
	bpf_rcu_read_unlock();
	return 0;
}

__noinline int find(void)
{
	return traced = !bpf_map_lookup_elem(&devmap, &zero);
}

PAIR(sleep, ".s", bpf_testmod_ops3, test_2, test_1, sleeps, &traced);
PAIR(rcu, ".s", bpf_testmod_ops3, test_2, test_1, lookup, &zero);
PAIR(helper, "", tcp_congestion_ops, init, release, set_opt, (void *)ctx[0]);
PAIR(kfunc, "", Qdisc_ops, dequeue, reset, watchdog, (void *)ctx[0]);
PAIR(nested, "", Qdisc_ops, dequeue, reset, nested_fn, (void *)ctx[0]);
PAIR(callback, "", Qdisc_ops, dequeue, reset, loops, (void *)ctx[0]);
PAIR(unwind, "", Qdisc_ops, reset, dequeue, throws_or_leaves, zero);
PAIR(once, "", tcp_congestion_ops, init, cwnd_event, set_opt, (void *)ctx[0]);
PAIR(context, "", bpf_testmod_ops, test_maybe_null, test_2, pid, ctx);
PAIR(cookie, "", Qdisc_ops, reset, dequeue, throws, zero);

/* The sleepable one comes second */
SEC("?struct_ops") long rcu_global_1(__u64 *ctx)
{
	return find();
}

SEC("?struct_ops.s/second") long rcu_global_2(__u64 *ctx)
{
	bpf_rcu_read_lock();
	find();
	bpf_rcu_read_unlock();
	return 0;
}

SEC("?.struct_ops") struct Qdisc_ops rcu_global = {
	.reset = (void *)rcu_global_1,
	.destroy = (void *)rcu_global_2,
};

/* They return 2 and 1 when they are cancelled. What throws() leaves with is passed on. */
PAIR(value, "", tcp_congestion_ops, ssthresh, undo_cwnd, down1, big);
PAIR(thrown, "", tcp_congestion_ops, ssthresh, undo_cwnd, throws, zero);
