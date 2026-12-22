// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2026 Google */

#include <linux/bpf.h>
#include <bpf/bpf_helpers.h>

/* Strong typeless ksym that does not exist in the kernel. */
extern const void bpf_nonexistent_strong_ksym __ksym;

SEC("raw_tp/sys_enter")
int handler(const void *ctx)
{
	return (int)(__u64)&bpf_nonexistent_strong_ksym;
}

char _license[] SEC("license") = "GPL";
