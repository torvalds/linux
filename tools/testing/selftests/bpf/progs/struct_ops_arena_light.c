// SPDX-License-Identifier: GPL-2.0
#define ARENA_VM_START (1ull << 32)
#include "struct_ops_arena_autobind.c"

struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, int);
	__type(value, int);
} array SEC(".maps");

int key, value;

SEC("syscall")
int other_maps(void *ctx)
{
	return bpf_map_update_elem(&array, &key, &value, BPF_ANY);
}
