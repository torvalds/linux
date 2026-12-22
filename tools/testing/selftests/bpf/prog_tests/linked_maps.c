// SPDX-License-Identifier: GPL-2.0
/* Copyright (c) 2021 Facebook */

#include <test_progs.h>
#include <sys/syscall.h>
#include "linked_maps.skel.h"

void test_linked_maps(void)
{
	struct bpf_map_info info = {};
	__u32 len = sizeof(info), id;
	int err, key = 0;
	struct linked_maps *skel;
	struct bpf_map *map;

	skel = linked_maps__open_and_load();
	if (!ASSERT_OK_PTR(skel, "skel_open"))
		return;

	bpf_object__for_each_map(map, skel->obj)
		if (map == skel->maps.outer_map || map == skel->maps.map2)
			break;
	if (!ASSERT_EQ(map, skel->maps.outer_map, "outer_map_first"))
		goto cleanup;

	err = bpf_map_lookup_elem(bpf_map__fd(skel->maps.outer_map), &key, &id);
	if (!ASSERT_OK(err, "outer_map_lookup"))
		goto cleanup;
	err = bpf_map_get_info_by_fd(bpf_map__fd(skel->maps.map2), &info, &len);
	if (!ASSERT_OK(err, "map2_info"))
		goto cleanup;
	ASSERT_EQ(id, info.id, "outer_map_slot");

	err = linked_maps__attach(skel);
	if (!ASSERT_OK(err, "skel_attach"))
		goto cleanup;

	/* trigger */
	syscall(SYS_getpgid);

	ASSERT_EQ(skel->bss->output_first1, 2000, "output_first1");
	ASSERT_EQ(skel->bss->output_second1, 2, "output_second1");
	ASSERT_EQ(skel->bss->output_weak1, 2, "output_weak1");

cleanup:
	linked_maps__destroy(skel);
}
