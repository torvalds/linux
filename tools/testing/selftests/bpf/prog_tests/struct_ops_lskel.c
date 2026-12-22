// SPDX-License-Identifier: GPL-2.0

#include <linux/btf.h>
#include <linux/keyctl.h>
#include <test_progs.h>
#include "network_helpers.h"
#include "test_btf.h"
#include "struct_ops_vmlinux.lskel.h"
#include "struct_ops_mod.lskel.h"
#include "struct_ops_places.lskel.h"

static int set_tcp_ca_cb(int fd, void *opts)
{
	const char *tcp_ca = opts;

	if (!ASSERT_OK(setsockopt(fd, IPPROTO_TCP, TCP_CONGESTION,
				  tcp_ca, strlen(tcp_ca)), "setsockopt"))
		return -1;
	return 0;
}

static void test_vmlinux(void)
{
	char tcp_ca[] = "bpf_lskel_ca";
	struct network_helper_opts opts = {
		.post_socket_cb	= set_tcp_ca_cb,
		.cb_opts	= tcp_ca,
	};
	struct struct_ops_vmlinux_lskel *skel;
	int srv_fd = -1, cli_fd = -1, sock_fd = -1;
	int err;

	skel = struct_ops_vmlinux_lskel__open_and_load();
	if (!ASSERT_OK_PTR(skel, "open_and_load"))
		return;

	err = struct_ops_vmlinux_lskel__attach(skel);
	if (!ASSERT_OK(err, "attach"))
		goto cleanup;

	srv_fd = start_server_str(AF_INET6, SOCK_STREAM, NULL, 0, &opts);
	if (!ASSERT_NEQ(srv_fd, -1, "start_server_str"))
		goto cleanup;

	cli_fd = connect_to_fd_opts(srv_fd, &opts);
	if (!ASSERT_NEQ(cli_fd, -1, "connect_to_fd_opts"))
		goto cleanup;

	ASSERT_GT(skel->bss->ca_init_cnt, 0, "ca_init_cnt");

	close(cli_fd);
	cli_fd = -1;
	close(srv_fd);
	srv_fd = -1;

	struct_ops_vmlinux_lskel__detach(skel);
	ASSERT_EQ(skel->links.lskel_ca_fd, 0, "lskel_ca_fd_detached");

	/* Verify congestion control was unregistered on detach */
	sock_fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (!ASSERT_GE(sock_fd, 0, "socket"))
		goto cleanup;

	err = setsockopt(sock_fd, IPPROTO_TCP, TCP_CONGESTION,
			 tcp_ca, strlen(tcp_ca));
	ASSERT_EQ(err, -1, "setsockopt_after_detach");
	ASSERT_EQ(errno, ENOENT, "errno_after_detach");

cleanup:
	if (sock_fd != -1)
		close(sock_fd);
	if (cli_fd != -1)
		close(cli_fd);
	if (srv_fd != -1)
		close(srv_fd);
	struct_ops_vmlinux_lskel__destroy(skel);
}

static void test_module(void)
{
	struct struct_ops_mod_lskel *skel;
	int err, link_fd;

	if (!env.has_testmod) {
		test__skip();
		return;
	}

	skel = struct_ops_mod_lskel__open_and_load();
	if (!ASSERT_OK_PTR(skel, "open_and_load"))
		return;

	err = struct_ops_mod_lskel__attach(skel);
	if (!ASSERT_OK(err, "attach"))
		goto cleanup;

	ASSERT_GT(skel->links.testmod_1_fd, 0, "testmod_1_fd");
	ASSERT_GT(skel->links.testmod_2_fd, 0, "testmod_2_fd");
	ASSERT_EQ(skel->bss->test_1_cnt, 2, "test_1_cnt");
	ASSERT_EQ(skel->bss->testmod_1_result, 17, "testmod_1_result");
	ASSERT_EQ(skel->bss->testmod_2_result, 28, "testmod_2_result");

	struct_ops_mod_lskel__detach(skel);
	ASSERT_EQ(skel->links.testmod_1_fd, 0, "testmod_1_fd_detached");
	ASSERT_EQ(skel->links.testmod_2_fd, 0, "testmod_2_fd_detached");
	memset(skel->bss, 0, sizeof(*skel->bss));

	link_fd = struct_ops_mod_lskel__testmod_1__attach(skel);
	if (!ASSERT_GT(link_fd, 0, "testmod_1_attach"))
		goto cleanup;

	ASSERT_EQ(skel->bss->test_1_cnt, 1, "reattach_test_1_cnt");
	ASSERT_EQ(skel->bss->testmod_1_result, 17, "reattach_testmod_1_result");
	ASSERT_EQ(skel->bss->testmod_2_result, 0, "reattach_testmod_2_result");

cleanup:
	struct_ops_mod_lskel__destroy(skel);
}

static void test_places(void)
{
	LIBBPF_OPTS(bpf_test_run_opts, opts);
	struct struct_ops_places_lskel *skel;

	if (!env.has_testmod) {
		test__skip();
		return;
	}

	skel = struct_ops_places_lskel__open();
	if (!ASSERT_OK_PTR(skel, "open"))
		return;
	skel->keyring_id = KEY_SPEC_SESSION_KEYRING;
	if (!ASSERT_OK(struct_ops_places_lskel__load(skel), "load"))
		goto cleanup;

	ASSERT_EQ(skel->maps.not_created.map_fd, 0, "not_created");
	ASSERT_EQ(skel->progs.not_attached.prog_fd, 0, "not_attached");
	ASSERT_EQ(skel->progs.not_loaded.prog_fd, 0, "not_loaded");
	ASSERT_OK(struct_ops_places_lskel__attach(skel), "attach");
	ASSERT_EQ(skel->bss->mul_result, 4 * 6, "mul_result");
	ASSERT_OK(bpf_prog_test_run_opts(skel->progs.alloc_arena_page.prog_fd, &opts), "run");
	ASSERT_EQ(opts.retval, 7, "alloc_arena_page");
cleanup:
	struct_ops_places_lskel__destroy(skel);
}

static void check_crafted_btf(const char *field_name, __u32 int_off,
			      __u32 int_bits, __u32 int_sz, __u32 member_bit_off)
{
	const char *tname = "tcp_congestion_ops";
	const char *iname = "u32";
	struct {
		struct btf_header hdr;
		__u32 types[10];
		char strs[64];
	} raw = {};
	LIBBPF_OPTS(bpf_map_create_opts, opts,
		    .map_flags = BPF_F_LINK,
		    .btf_value_type_id = 2,
	);
	__u32 iname_off, tname_off, fname_off, str_len;
	__u32 key = 0, val = 0;
	int btf_fd = -1, map_fd = -1, err;

	str_len = 1;
	iname_off = str_len;
	strcpy(raw.strs + str_len, iname);
	str_len += strlen(iname) + 1;
	tname_off = str_len;
	strcpy(raw.strs + str_len, tname);
	str_len += strlen(tname) + 1;
	fname_off = str_len;
	strcpy(raw.strs + str_len, field_name);
	str_len += strlen(field_name) + 1;

	raw.hdr.magic = BTF_MAGIC;
	raw.hdr.version = BTF_VERSION;
	raw.hdr.hdr_len = sizeof(raw.hdr);
	raw.hdr.type_len = sizeof(raw.types);
	raw.hdr.str_off = sizeof(raw.types);
	raw.hdr.str_len = str_len;

	memcpy(raw.types, (__u32 []) {
		BTF_TYPE_INT_ENC(iname_off, 0, int_off, int_bits, int_sz),
		BTF_STRUCT_ENC(tname_off, 1, sizeof(val)),
		BTF_MEMBER_ENC(fname_off, 1, member_bit_off),
	}, sizeof(raw.types));

	btf_fd = bpf_btf_load(&raw, sizeof(raw.hdr) + sizeof(raw.types) + str_len, NULL);
	if (!ASSERT_GE(btf_fd, 0, "bpf_btf_load"))
		return;

	opts.btf_fd = btf_fd;
	map_fd = bpf_map_create(BPF_MAP_TYPE_STRUCT_OPS, "crafted_st_ops",
				sizeof(key), sizeof(val), 1, &opts);
	if (!ASSERT_GE(map_fd, 0, "bpf_map_create"))
		goto cleanup;

	err = bpf_map_update_elem(map_fd, &key, &val, 0);
	ASSERT_EQ(err, -EINVAL, "map_update_elem_rejected");

cleanup:
	if (map_fd >= 0)
		close(map_fd);
	if (btf_fd >= 0)
		close(btf_fd);
}

static void test_invalid_local_btf(void)
{
	/* Matched member whose INT size extends past the local struct */
	check_crafted_btf("flags", 0, 8, 4, 24);
	/* Absent member whose INT size extends past the local struct */
	check_crafted_btf("absent", 0, 8, 4096, 0);
	/* Non-kflag non-byte-aligned member bit offset */
	check_crafted_btf("absent", 0, 4, 1, 4);
	/* Non-kflag bitfield INT with non-zero bit offset */
	check_crafted_btf("flags", 8, 8, 4, 0);
}

void test_struct_ops_lskel(void)
{
	if (test__start_subtest("vmlinux"))
		test_vmlinux();
	if (test__start_subtest("module"))
		test_module();
	if (test__start_subtest("places"))
		test_places();
	if (test__start_subtest("invalid_local_btf"))
		test_invalid_local_btf();
}
