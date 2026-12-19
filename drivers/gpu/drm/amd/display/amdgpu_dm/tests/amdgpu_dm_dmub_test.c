// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * KUnit tests for amdgpu_dm_dmub.c
 *
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#include <kunit/test.h>
#include <linux/firmware.h>

#include "dc.h"
#include "dc/inc/core_types.h"
#include "dc/inc/hw/dmcu.h"
#include "dc/inc/hw/abm.h"
#include "amdgpu_mode.h"
#include "amdgpu_dm.h"
#include "dal_asic_id.h"
#include "dm_services.h"
#include "dmub/dmub_srv.h"
#include "amdgpu_dm_dmub.h"

/*
 * The PSP footer probing in dmub_srv_get_fw_meta_info_from_raw_fw() walks back
 * from the end of the instruction constant region twice, so the fake firmware
 * needs an instruction constant region larger than two footers.
 */
#define DM_TEST_FW_INST_CONST_BYTES	(PSP_HEADER_BYTES_256 + 1024)
#define DM_TEST_FW_SIZE			(DM_TEST_FW_INST_CONST_BYTES + 1024)

/* Tests for dm_register_dmub_notify_callback() */

static void dummy_callback(struct amdgpu_device *adev,
			   struct dmub_notification *notify)
{
}

static bool dm_test_dmub_supported(struct dmub_srv *dmub)
{
	return true;
}

static bool dm_test_dmub_unsupported(struct dmub_srv *dmub)
{
	return false;
}

static bool dm_test_dmub_hw_initialized(struct dmub_srv *dmub)
{
	return true;
}

static union dmub_fw_boot_status dm_test_dmub_fw_ready(struct dmub_srv *dmub)
{
	union dmub_fw_boot_status status = { 0 };

	status.bits.dal_fw = 1;
	status.bits.mailbox_rdy = 1;
	return status;
}

static union dmub_fw_boot_status dm_test_dmub_fw_not_ready(struct dmub_srv *dmub)
{
	union dmub_fw_boot_status status = { 0 };

	return status;
}

static void dm_test_dmub_init_reg_offsets(struct dmub_srv *dmub,
					  struct dc_context *ctx)
{
}

static void dm_test_dmub_set_inbox1_wptr(struct dmub_srv *dmub, uint32_t wptr_offset)
{
}

/* The fake firmware consumes inbox1 commands instantly: rptr tracks wptr. */
static uint32_t dm_test_dmub_get_inbox1_ptr(struct dmub_srv *dmub)
{
	return dmub->inbox1.rb.wrpt;
}

static bool dm_test_dmcu_init(struct dmcu *dmcu)
{
	return true;
}

static bool dm_test_dmcu_is_initialized(struct dmcu *dmcu)
{
	return true;
}

static const struct dmcu_funcs dm_test_dmcu_funcs = {
	.dmcu_init = dm_test_dmcu_init,
	.is_dmcu_initialized = dm_test_dmcu_is_initialized,
};

static struct dmub_srv *dm_test_alloc_dmub_srv(struct kunit *test)
{
	struct dmub_srv *dmub_srv;

	dmub_srv = kunit_kzalloc(test, sizeof(*dmub_srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmub_srv);

	dmub_srv->sw_init = true;
	dmub_srv->hw_init = true;
	dmub_srv->power_state = DMUB_POWER_STATE_D0;
	dmub_srv->hw_funcs.is_supported = dm_test_dmub_supported;
	dmub_srv->hw_funcs.is_hw_init = dm_test_dmub_hw_initialized;
	dmub_srv->hw_funcs.get_fw_status = dm_test_dmub_fw_ready;
	dmub_srv->hw_funcs.init_reg_offsets = dm_test_dmub_init_reg_offsets;
	dmub_srv->hw_funcs.set_inbox1_wptr = dm_test_dmub_set_inbox1_wptr;
	dmub_srv->hw_funcs.get_inbox1_rptr = dm_test_dmub_get_inbox1_ptr;
	dmub_srv->hw_funcs.get_inbox1_wptr = dm_test_dmub_get_inbox1_ptr;

	return dmub_srv;
}

static const struct firmware *dm_test_alloc_dmub_fw(struct kunit *test)
{
	struct dmcub_firmware_header_v1_0 *hdr;
	struct firmware *fw;
	u8 *data;

	fw = kunit_kzalloc(test, sizeof(*fw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fw);

	data = kunit_kzalloc(test, DM_TEST_FW_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, data);

	hdr = (struct dmcub_firmware_header_v1_0 *)data;
	hdr->header.ucode_array_offset_bytes = cpu_to_le32(0);
	hdr->header.ucode_version = cpu_to_le32(DMUB_FW_VERSION(9, 9, 9));
	hdr->inst_const_bytes = cpu_to_le32(DM_TEST_FW_INST_CONST_BYTES);
	hdr->bss_data_bytes = cpu_to_le32(0);

	fw->size = DM_TEST_FW_SIZE;
	fw->data = data;

	return fw;
}

/**
 * dm_test_register_dmub_notify_callback_null_callback - Test null callback is rejected
 * @test: The KUnit test context
 */
static void dm_test_register_dmub_notify_callback_null_callback(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	KUNIT_EXPECT_FALSE(test, dm_register_dmub_notify_callback(adev,
		DMUB_NOTIFICATION_AUX_REPLY, NULL, false));
}

/**
 * dm_test_register_dmub_notify_callback_type_out_of_range - Test out-of-range type is rejected
 * @test: The KUnit test context
 */
static void dm_test_register_dmub_notify_callback_type_out_of_range(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	KUNIT_EXPECT_FALSE(test, dm_register_dmub_notify_callback(adev,
		AMDGPU_DMUB_NOTIFICATION_MAX, dummy_callback, false));
}

/**
 * dm_test_register_dmub_notify_callback_valid - Test Register dmub notify callback valid
 * @test: The KUnit test context
 */
static void dm_test_register_dmub_notify_callback_valid(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	KUNIT_EXPECT_TRUE(test, dm_register_dmub_notify_callback(adev,
		DMUB_NOTIFICATION_AUX_REPLY, dummy_callback, true));

	KUNIT_EXPECT_TRUE(test,
		adev->dm.dmub_callback[DMUB_NOTIFICATION_AUX_REPLY] == dummy_callback);
	KUNIT_EXPECT_TRUE(test,
		adev->dm.dmub_thread_offload[DMUB_NOTIFICATION_AUX_REPLY]);
}

/**
 * dm_test_register_dmub_notify_callback_offload_false - Test registration with offload disabled
 * @test: The KUnit test context
 */
static void dm_test_register_dmub_notify_callback_offload_false(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	KUNIT_EXPECT_TRUE(test, dm_register_dmub_notify_callback(adev,
		DMUB_NOTIFICATION_HPD, dummy_callback, false));

	KUNIT_EXPECT_TRUE(test,
		adev->dm.dmub_callback[DMUB_NOTIFICATION_HPD] == dummy_callback);
	KUNIT_EXPECT_FALSE(test,
		adev->dm.dmub_thread_offload[DMUB_NOTIFICATION_HPD]);
}

/* Tests for dm_dmub_aux_setconfig_callback() */

/**
 * dm_test_dmub_aux_setconfig_callback_copies_and_completes - Test copy and complete on AUX reply
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_setconfig_callback_copies_and_completes(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification *dm_notify;
	struct dmub_notification notify = {};

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	dm_notify = kunit_kzalloc(test, sizeof(*dm_notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dm_notify);

	init_completion(&adev->dm.dmub_aux_transfer_done);
	adev->dm.dmub_notify = dm_notify;

	notify.type = DMUB_NOTIFICATION_AUX_REPLY;
	notify.result = AUX_RET_SUCCESS;
	notify.aux_reply.command = 0xA5;
	notify.aux_reply.length = 3;
	notify.aux_reply.data[0] = 0x11;
	notify.aux_reply.data[1] = 0x22;
	notify.aux_reply.data[2] = 0x33;

	dm_dmub_aux_setconfig_callback(adev, &notify);

	KUNIT_EXPECT_EQ(test, dm_notify->type, notify.type);
	KUNIT_EXPECT_EQ(test, dm_notify->result, notify.result);
	KUNIT_EXPECT_EQ(test, dm_notify->aux_reply.command, notify.aux_reply.command);
	KUNIT_EXPECT_EQ(test, dm_notify->aux_reply.length, notify.aux_reply.length);
	KUNIT_EXPECT_EQ(test, dm_notify->aux_reply.data[0], notify.aux_reply.data[0]);
	KUNIT_EXPECT_EQ(test, dm_notify->aux_reply.data[1], notify.aux_reply.data[1]);
	KUNIT_EXPECT_EQ(test, dm_notify->aux_reply.data[2], notify.aux_reply.data[2]);
	KUNIT_EXPECT_TRUE(test, completion_done(&adev->dm.dmub_aux_transfer_done));
}

/**
 * dm_test_dmub_aux_setconfig_callback_non_aux_no_complete - Test non-AUX type skips completion
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_setconfig_callback_non_aux_no_complete(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification *dm_notify;
	struct dmub_notification notify = {};

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	dm_notify = kunit_kzalloc(test, sizeof(*dm_notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dm_notify);

	init_completion(&adev->dm.dmub_aux_transfer_done);
	adev->dm.dmub_notify = dm_notify;

	notify.type = DMUB_NOTIFICATION_HPD;
	notify.result = AUX_RET_ERROR_TIMEOUT;

	dm_dmub_aux_setconfig_callback(adev, &notify);

	KUNIT_EXPECT_EQ(test, dm_notify->type, notify.type);
	KUNIT_EXPECT_FALSE(test, completion_done(&adev->dm.dmub_aux_transfer_done));
}

/**
 * dm_test_dmub_aux_setconfig_callback_aux_with_null_dm_notify - Test AUX with NULL dm_notify
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_setconfig_callback_aux_with_null_dm_notify(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification notify = {};

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	init_completion(&adev->dm.dmub_aux_transfer_done);
	adev->dm.dmub_notify = NULL;

	notify.type = DMUB_NOTIFICATION_AUX_REPLY;

	dm_dmub_aux_setconfig_callback(adev, &notify);

	KUNIT_EXPECT_TRUE(test, completion_done(&adev->dm.dmub_aux_transfer_done));
}

/**
 * dm_test_dmub_aux_setconfig_callback_set_config_reply - Test SET_CONFIG reply copies status
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_setconfig_callback_set_config_reply(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification *dm_notify;
	struct dmub_notification notify = {};

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	dm_notify = kunit_kzalloc(test, sizeof(*dm_notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dm_notify);

	init_completion(&adev->dm.dmub_aux_transfer_done);
	adev->dm.dmub_notify = dm_notify;

	notify.type = DMUB_NOTIFICATION_SET_CONFIG_REPLY;
	notify.sc_status = SET_CONFIG_RX_TIMEOUT;

	dm_dmub_aux_setconfig_callback(adev, &notify);

	KUNIT_EXPECT_EQ(test, dm_notify->type, notify.type);
	KUNIT_EXPECT_EQ(test, dm_notify->sc_status, notify.sc_status);
	KUNIT_EXPECT_FALSE(test, completion_done(&adev->dm.dmub_aux_transfer_done));
}

/* Tests for dm_dmub_aux_fused_io_callback() */

/**
 * dm_test_dmub_aux_fused_io_callback_copies_reply_and_completes - Test copy and complete
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_fused_io_callback_copies_reply_and_completes(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification notify = {};
	struct dmub_cmd_fused_request *reply;
	u32 reply_ddc_line;
	u32 notify_ddc_line;
	u32 reply_address;
	u32 notify_address;
	u32 reply_length;
	u32 notify_length;
	uint8_t ddc_line = 2;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	init_completion(&adev->dm.fused_io[ddc_line].replied);

	notify.fused_request.identifier = 0x34;
	notify.fused_request.status = FUSED_REQUEST_STATUS_SUCCESS;
	notify.fused_request.u.aux.ddc_line = ddc_line;
	notify.fused_request.u.aux.address = 0x50;
	notify.fused_request.u.aux.length = 4;

	dm_dmub_aux_fused_io_callback(adev, &notify);

	KUNIT_EXPECT_TRUE(test, completion_done(&adev->dm.fused_io[ddc_line].replied));

	reply = (struct dmub_cmd_fused_request *)adev->dm.fused_io[ddc_line].reply_data;
	reply_ddc_line = reply->u.aux.ddc_line;
	notify_ddc_line = notify.fused_request.u.aux.ddc_line;
	reply_address = reply->u.aux.address;
	notify_address = notify.fused_request.u.aux.address;
	reply_length = reply->u.aux.length;
	notify_length = notify.fused_request.u.aux.length;

	KUNIT_EXPECT_EQ(test, reply->identifier, notify.fused_request.identifier);
	KUNIT_EXPECT_EQ(test, reply->status, notify.fused_request.status);
	KUNIT_EXPECT_EQ(test, reply_ddc_line, notify_ddc_line);
	KUNIT_EXPECT_EQ(test, reply_address, notify_address);
	KUNIT_EXPECT_EQ(test, reply_length, notify_length);
}

/**
 * dm_test_dmub_aux_fused_io_callback_max_ddc_line - Test Dmub aux fused io callback max ddc line
 * @test: The KUnit test context
 */
static void dm_test_dmub_aux_fused_io_callback_max_ddc_line(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_notification notify = {};
	struct dmub_cmd_fused_request *reply;
	u32 reply_ddc_line;
	u32 notify_ddc_line;
	uint8_t ddc_line;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ddc_line = ARRAY_SIZE(adev->dm.fused_io) - 1;
	init_completion(&adev->dm.fused_io[ddc_line].replied);

	notify.fused_request.identifier = 0x56;
	notify.fused_request.status = FUSED_REQUEST_STATUS_SUCCESS;
	notify.fused_request.u.aux.ddc_line = ddc_line;
	notify.fused_request.u.aux.address = 0x50;
	notify.fused_request.u.aux.length = 1;

	dm_dmub_aux_fused_io_callback(adev, &notify);

	KUNIT_EXPECT_TRUE(test, completion_done(&adev->dm.fused_io[ddc_line].replied));

	reply = (struct dmub_cmd_fused_request *)adev->dm.fused_io[ddc_line].reply_data;
	reply_ddc_line = reply->u.aux.ddc_line;
	notify_ddc_line = notify.fused_request.u.aux.ddc_line;

	KUNIT_EXPECT_EQ(test, reply->identifier, notify.fused_request.identifier);
	KUNIT_EXPECT_EQ(test, reply_ddc_line, notify_ddc_line);
}

/**
 * dm_test_dmub_aux_fused_io_callback_null_args - Test the NULL-argument guard
 * @test: The KUnit test context
 *
 * Passing a NULL device triggers the defensive guard (an ASSERT that maps to
 * WARN_ON_ONCE in this build) and returns early without dereferencing the
 * arguments. The call must not crash.
 */
static void dm_test_dmub_aux_fused_io_callback_null_args(struct kunit *test)
{
	struct dmub_notification notify = {};

	/* Must not crash; guard hits ASSERT (WARN_ON_ONCE) and returns. */
	dm_dmub_aux_fused_io_callback(NULL, &notify);
}

/* Tests for dm_get_default_ips_mode() */

/**
 * dm_test_get_default_ips_mode_dcn35 - Test Get default ips mode dcn35
 * @test: The KUnit test context
 */
static void dm_test_get_default_ips_mode_dcn35(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 0);

	KUNIT_EXPECT_EQ(test, dm_get_default_ips_mode(adev),
			DMUB_IPS_RCG_IN_ACTIVE_IPS2_IN_OFF);
}

/**
 * dm_test_get_default_ips_mode_dcn351 - Test Get default ips mode dcn351
 * @test: The KUnit test context
 */
static void dm_test_get_default_ips_mode_dcn351(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 1);

	KUNIT_EXPECT_EQ(test, dm_get_default_ips_mode(adev),
			DMUB_IPS_RCG_IN_ACTIVE_IPS2_IN_OFF);
}

/**
 * dm_test_get_default_ips_mode_dcn36 - Test Get default ips mode dcn36
 * @test: The KUnit test context
 */
static void dm_test_get_default_ips_mode_dcn36(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 6, 0);

	KUNIT_EXPECT_EQ(test, dm_get_default_ips_mode(adev),
			DMUB_IPS_RCG_IN_ACTIVE_IPS2_IN_OFF);
}

/**
 * dm_test_get_default_ips_mode_older_than_dcn35 - Test Get default ips mode older than dcn35
 * @test: The KUnit test context
 */
static void dm_test_get_default_ips_mode_older_than_dcn35(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 2, 0);

	KUNIT_EXPECT_EQ(test, dm_get_default_ips_mode(adev),
			DMUB_IPS_DISABLE_ALL);
}

/**
 * dm_test_get_default_ips_mode_newer_default - Test Get default ips mode newer default
 * @test: The KUnit test context
 */
static void dm_test_get_default_ips_mode_newer_default(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	/* DCN 4.0.1 is >= 3.5 but has no explicit case, returns ENABLE */
	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(4, 0, 1);

	KUNIT_EXPECT_EQ(test, dm_get_default_ips_mode(adev),
			DMUB_IPS_ENABLE);
}

/* Tests for dm_dmub_hw_init() */

/*
 * Build an amdgpu_device with the minimal dc/res_pool pointers that
 * dm_dmub_hw_init() and dm_dmub_hw_resume() dereference before their
 * early-return checks.
 */
static struct amdgpu_device *dm_test_alloc_adev_with_dc(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc *dc;
	struct resource_pool *res_pool;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	res_pool = kunit_kzalloc(test, sizeof(*res_pool), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, res_pool);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc->res_pool = res_pool;
	dc->ctx = ctx;
	ctx->dc = dc;
	ctx->driver_context = adev;
	adev->dm.dc = dc;

	return adev;
}

static struct amdgpu_device *dm_test_alloc_adev_with_dmub(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dmub_srv_fb_info *fb_info;
	int i;

	adev = dm_test_alloc_adev_with_dc(test);

	fb_info = kunit_kzalloc(test, sizeof(*fb_info), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb_info);

	fb_info->num_fb = DMUB_WINDOW_TOTAL;
	for (i = 0; i < DMUB_WINDOW_TOTAL; i++) {
		fb_info->fb[i].size = PAGE_SIZE;
		fb_info->fb[i].cpu_addr = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fb_info->fb[i].cpu_addr);
	}

	adev->dm.dmub_srv = dm_test_alloc_dmub_srv(test);
	adev->dm.dmub_fb_info = fb_info;
	adev->dm.dmub_fw = dm_test_alloc_dmub_fw(test);
	adev->bios = kunit_kzalloc(test, 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev->bios);
	adev->bios_size = 4;
	adev->dm.fw_inst_size = 0;

	return adev;
}

/**
 * dm_test_dmub_hw_init_no_dmub_srv - Test hw init returns 0 when DMUB unsupported
 * @test: The KUnit test context
 *
 * When adev->dm.dmub_srv is NULL the ASIC does not support DMUB and
 * dm_dmub_hw_init() should return 0 without touching the hardware.
 */
static void dm_test_dmub_hw_init_no_dmub_srv(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);

	adev->dm.dmub_srv = NULL;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
}

/**
 * dm_test_dmub_hw_init_no_fb_info - Test hw init fails without framebuffer info
 * @test: The KUnit test context
 *
 * With a DMUB service present but no framebuffer info, dm_dmub_hw_init()
 * should return -EINVAL.
 */
static void dm_test_dmub_hw_init_no_fb_info(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);
	struct dmub_srv *dmub_srv;

	dmub_srv = kunit_kzalloc(test, sizeof(*dmub_srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmub_srv);

	adev->dm.dmub_srv = dmub_srv;
	adev->dm.dmub_fb_info = NULL;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), -EINVAL);
}

/**
 * dm_test_dmub_hw_init_no_firmware - Test hw init fails without firmware
 * @test: The KUnit test context
 *
 * With a DMUB service and framebuffer info present but no firmware,
 * dm_dmub_hw_init() should return -EINVAL.
 */
static void dm_test_dmub_hw_init_no_firmware(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);
	struct dmub_srv *dmub_srv;
	struct dmub_srv_fb_info *fb_info;

	dmub_srv = kunit_kzalloc(test, sizeof(*dmub_srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmub_srv);

	fb_info = kunit_kzalloc(test, sizeof(*fb_info), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb_info);

	adev->dm.dmub_srv = dmub_srv;
	adev->dm.dmub_fb_info = fb_info;
	adev->dm.dmub_fw = NULL;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), -EINVAL);
}

/**
 * dm_test_dmub_hw_init_success_fake_dmub - Test hw init with a fake DMUB service
 * @test: The KUnit test context
 *
 * With fake DMUB callbacks and preallocated framebuffer windows, the init path
 * should reach DMUB service initialization without real register access.
 */
static void dm_test_dmub_hw_init_success_fake_dmub(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, adev->dm.dmub_srv->hw_init);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dc->ctx->dmub_srv);
}

/**
 * dm_test_dmub_hw_init_lsdma_buffer - Test hw init assigns the LSDMA ring buffer
 * @test: The KUnit test context
 *
 * dm_dmub_hw_init() should point the DMUB LSDMA ring buffer at the
 * DMUB_WINDOW_LSDMA_BUFFER framebuffer window.
 */
static void dm_test_dmub_hw_init_lsdma_buffer(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);
	struct dmub_fb *lsdma_fb = &adev->dm.dmub_fb_info->fb[DMUB_WINDOW_LSDMA_BUFFER];

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_PTR_EQ(test, adev->dm.dmub_srv->lsdma_rb_fb.cpu_addr, lsdma_fb->cpu_addr);
	KUNIT_EXPECT_EQ(test, adev->dm.dmub_srv->lsdma_rb_fb.size, lsdma_fb->size);
}

/**
 * dm_test_dmub_hw_init_no_hw_support - Test hw init returns 0 when HW is unsupported
 * @test: The KUnit test context
 *
 * When the DMUB service reports no hardware support, dm_dmub_hw_init() should
 * log and return 0 without initializing the DMUB hardware.
 */
static void dm_test_dmub_hw_init_no_hw_support(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->dm.dmub_srv->hw_funcs.is_supported = dm_test_dmub_unsupported;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_NULL(test, adev->dm.dc->ctx->dmub_srv);
}

/**
 * dm_test_dmub_hw_init_bss_data - Test hw init copies BSS data into FB memory
 * @test: The KUnit test context
 *
 * When the DMUB firmware declares a non-zero BSS data size, dm_dmub_hw_init()
 * should copy that region into the BSS framebuffer window.
 */
static void dm_test_dmub_hw_init_bss_data(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);
	struct dmcub_firmware_header_v1_0 *hdr;

	hdr = (struct dmcub_firmware_header_v1_0 *)adev->dm.dmub_fw->data;
	hdr->bss_data_bytes = cpu_to_le32(16);

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, adev->dm.dmub_srv->hw_init);
}

/**
 * dm_test_dmub_hw_init_hw_init_fails - Test hw init returns -EINVAL on DMUB init failure
 * @test: The KUnit test context
 *
 * A framebuffer-info window count below the required total makes
 * dmub_srv_hw_init() reject the request, so dm_dmub_hw_init() logs and
 * returns -EINVAL. (The rejection path emits a one-time WARN via ASSERT.)
 */
static void dm_test_dmub_hw_init_hw_init_fails(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->dm.dmub_fb_info->num_fb = 0;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), -EINVAL);
}

/**
 * dm_test_dmub_hw_init_auto_load_timeout - Test hw init tolerates an auto-load timeout
 * @test: The KUnit test context
 *
 * When the DMUB firmware never reports ready, dmub_srv_wait_for_auto_load()
 * times out; dm_dmub_hw_init() only warns and still completes successfully.
 */
static void dm_test_dmub_hw_init_auto_load_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->dm.dmub_srv->hw_funcs.get_fw_status = dm_test_dmub_fw_not_ready;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dc->ctx->dmub_srv);
}

/**
 * dm_test_dmub_hw_init_apu_dpia_dcn35 - Test hw init APU DPIA and DCN35 hw params
 * @test: The KUnit test context
 *
 * On a DCN3.5 APU with a USB4 DPIA link, dm_dmub_hw_init() should populate the
 * DPIA hw params and the DCN3.5 IPS-sequential hw params before initializing
 * the fake DMUB service.
 */
static void dm_test_dmub_hw_init_apu_dpia_dcn35(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 0);
	adev->dm.dc->caps.is_apu = true;
	adev->dm.dc->res_pool->usb4_dpia_count = 1;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, adev->dm.dmub_srv->hw_init);
}

/**
 * dm_test_dmub_hw_init_sanity_checks_dcn31 - Test hw init enables DCN31 sanity checks
 * @test: The KUnit test context
 *
 * On DCN3.1.2 with a DMCUB firmware version in the affected range,
 * dm_dmub_hw_init() should enable the DC sanity-check debug flag.
 */
static void dm_test_dmub_hw_init_sanity_checks_dcn31(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 1, 2);
	adev->dm.dmcub_fw_version = DMUB_FW_VERSION(4, 0, 10);

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, adev->dm.dc->debug.sanity_checks);
}

/**
 * dm_test_dmub_hw_init_sanity_checks_dcn314 - Test hw init enables DCN314 sanity checks
 * @test: The KUnit test context
 *
 * On DCN3.1.4 with a DMCUB firmware version in the affected range,
 * dm_dmub_hw_init() should enable the DC sanity-check debug flag.
 */
static void dm_test_dmub_hw_init_sanity_checks_dcn314(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 1, 4);
	adev->dm.dmcub_fw_version = DMUB_FW_VERSION(4, 0, 10);

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, adev->dm.dc->debug.sanity_checks);
}

/**
 * dm_test_dmub_hw_init_dmcu_abm - Test hw init initializes DMCU and ABM when present
 * @test: The KUnit test context
 *
 * When the resource pool exposes a DMCU and ABM, dm_dmub_hw_init() should
 * program the PSP version, invoke the DMCU init callback, and record the
 * running state reported by the DMCU.
 */
static void dm_test_dmub_hw_init_dmcu_abm(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);
	struct dmcu *dmcu;
	struct abm *abm;

	dmcu = kunit_kzalloc(test, sizeof(*dmcu), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmcu);

	abm = kunit_kzalloc(test, sizeof(*abm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, abm);

	dmcu->funcs = &dm_test_dmcu_funcs;
	dmcu->psp_version = 0x12345678;
	adev->dm.dc->res_pool->dmcu = dmcu;
	adev->dm.dc->res_pool->abm = abm;

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_TRUE(test, abm->dmcu_is_running);
}

/*
 * Fake discovery MEM_RESERVED_INFO table: the real lookup in
 * amdgpu_discovery_get_mem_reserved_region_by_id() walks this cached table.
 */

#define DM_TEST_VRAM_START		0x8000000000ULL
#define DM_TEST_VRAM_BASE_OFFSET	0x40000000ULL
#define DM_TEST_APERTURE1_START		0x10000000ULL
#define DM_TEST_APERTURE2_START		0x30000000ULL
#define DM_TEST_APERTURE1_SIZE		SZ_16M
#define DM_TEST_APERTURE2_SIZE		SZ_32M
#define DM_TEST_MC_BASE(s)		((s) + DM_TEST_VRAM_START - DM_TEST_VRAM_BASE_OFFSET)

static void dm_test_set_reserved_regions(struct kunit *test, struct amdgpu_device *adev,
					 u32 num_regions, u64 aperture2_size)
{
	struct mem_reserved_info_table_v1_0 *table;

	table = kunit_kzalloc(test, sizeof(*table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);

	table->list_num = cpu_to_le32(num_regions);
	table->list[0].reserved_region_id = cpu_to_le32(G7_PSTATE_APERTURE1_ID);
	table->list[0].reserved_region_size = cpu_to_le64(DM_TEST_APERTURE1_SIZE);
	table->list[0].reserved_region_start = cpu_to_le64(DM_TEST_APERTURE1_START);
	table->list[1].reserved_region_id = cpu_to_le32(G7_PSTATE_APERTURE2_ID);
	table->list[1].reserved_region_size = cpu_to_le64(aperture2_size);
	table->list[1].reserved_region_start = cpu_to_le64(DM_TEST_APERTURE2_START);

	adev->discovery.mem_reserved_table = table;
	adev->gmc.vram_start = DM_TEST_VRAM_START;
	adev->vm_manager.vram_base_offset = DM_TEST_VRAM_BASE_OFFSET;
	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);
}

/**
 * dm_test_dmub_hw_init_alt_channel_apertures - Test hw init publishes both p-state apertures
 * @test: The KUnit test context
 *
 * With both G7 p-state apertures present in the discovery table,
 * dm_dmub_hw_init() should translate each base into MC space and hand bits
 * [47:16] and the size to DML2.
 */
static void dm_test_dmub_hw_init_alt_channel_apertures(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);
	struct dml2_soc_alt_ch_info *cfg = &adev->dm.dc->dml2_options.alt_ch_cfg;

	dm_test_set_reserved_regions(test, adev, 2, DM_TEST_APERTURE2_SIZE);

	KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_EXPECT_EQ(test, cfg->region_base_addr_47_16[0],
			(u32)(DM_TEST_MC_BASE(DM_TEST_APERTURE1_START) >> 16));
	KUNIT_EXPECT_EQ(test, cfg->region_base_addr_47_16[1],
			(u32)(DM_TEST_MC_BASE(DM_TEST_APERTURE2_START) >> 16));
	KUNIT_EXPECT_EQ(test, cfg->region_size_bytes[0], (u32)DM_TEST_APERTURE1_SIZE);
	KUNIT_EXPECT_EQ(test, cfg->region_size_bytes[1], (u32)DM_TEST_APERTURE2_SIZE);
}

/**
 * dm_test_dmub_hw_init_alt_channel_rejected - Test unusable apertures disable the feature
 * @test: The KUnit test context
 *
 * A missing aperture 2, a zero-sized one or one of at least 0xfff MiB disables
 * the feature, and dm_dmub_hw_init() must not publish the valid aperture 1.
 */
static void dm_test_dmub_hw_init_alt_channel_rejected(struct kunit *test)
{
	static const struct {
		u32 num_regions;
		u64 aperture2_size;
	} cases[] = {
		{ 1, DM_TEST_APERTURE2_SIZE },
		{ 2, 0 },
		{ 2, 0xfffULL << 20 },
	};
	struct amdgpu_device *adev;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		adev = dm_test_alloc_adev_with_dmub(test);
		dm_test_set_reserved_regions(test, adev, cases[i].num_regions,
					     cases[i].aperture2_size);

		KUNIT_EXPECT_EQ(test, dm_dmub_hw_init(adev), 0);
		KUNIT_EXPECT_EQ_MSG(test, adev->dm.dc->dml2_options.alt_ch_cfg.region_size_bytes[0],
				    0, "case %u", i);
	}
}

static void dm_test_free_dc_dmub_srv(void *data)
{
	struct dc_context *ctx = data;

	kfree(ctx->dmub_srv);
	ctx->dmub_srv = NULL;
}

/*
 * Build an amdgpu_device whose DC DMUB service runs on the fake DMUB, so
 * commands complete instantly and replies echo the submitted command.
 */
static struct amdgpu_device *dm_test_alloc_adev_with_dc_dmub(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);
	struct dc_context *ctx = adev->dm.dc->ctx;

	spin_lock_init(&adev->dm.dmub_lock);
	mutex_init(&adev->dm.dpia_aux_lock);

	KUNIT_ASSERT_EQ(test, dm_dmub_hw_init(adev), 0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->dmub_srv);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dm_test_free_dc_dmub_srv, ctx), 0);

	return adev;
}

/* Tests for dm_dmub_hw_resume() */

/**
 * dm_test_dmub_hw_resume_no_dmub_srv - Test hw resume is a no-op when DMUB unsupported
 * @test: The KUnit test context
 *
 * When adev->dm.dmub_srv is NULL, dm_dmub_hw_resume() should return early
 * without dereferencing the (absent) DMUB service.
 */
static void dm_test_dmub_hw_resume_no_dmub_srv(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);

	adev->dm.dmub_srv = NULL;

	/* Must not crash. */
	dm_dmub_hw_resume(adev);
}

/**
 * dm_test_dmub_hw_resume_initialized_dmub - Test resume waits for initialized DMUB
 * @test: The KUnit test context
 *
 * When the fake DMUB service reports hardware already initialized, resume
 * should only wait for firmware readiness and skip full reinitialization.
 */
static void dm_test_dmub_hw_resume_initialized_dmub(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);

	adev->dm.dmub_srv = dm_test_alloc_dmub_srv(test);

	/* Must not crash. */
	dm_dmub_hw_resume(adev);
}

/**
 * dm_test_dmub_hw_resume_full_init - Test resume performs full init when uninitialized
 * @test: The KUnit test context
 *
 * When the fake DMUB service reports hardware not yet initialized, resume
 * should continue into a full dm_dmub_hw_init() and create the DC DMUB
 * server.
 */
static void dm_test_dmub_hw_resume_full_init(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->dm.dmub_srv->hw_init = false;

	dm_dmub_hw_resume(adev);

	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dc->ctx->dmub_srv);
}

/**
 * dm_test_dmub_hw_resume_init_check_failed - Test resume handles a failed init check
 * @test: The KUnit test context
 *
 * When the DMUB service is not software-initialized, the init-state query
 * fails and resume continues into dm_dmub_hw_init(), which also fails; the
 * call must warn and return without crashing.
 */
static void dm_test_dmub_hw_resume_init_check_failed(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dmub(test);

	adev->dm.dmub_srv->sw_init = false;

	/* Must not crash. */
	dm_dmub_hw_resume(adev);
}

/**
 * dm_test_dmub_hw_resume_auto_load_timeout - Test resume tolerates an auto-load timeout
 * @test: The KUnit test context
 *
 * When the DMUB reports hardware already initialized but the firmware never
 * signals ready, resume's auto-load wait times out and only warns; the call
 * must not crash.
 */
static void dm_test_dmub_hw_resume_auto_load_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);

	adev->dm.dmub_srv = dm_test_alloc_dmub_srv(test);
	adev->dm.dmub_srv->hw_funcs.get_fw_status = dm_test_dmub_fw_not_ready;

	/* Must not crash; auto-load times out and only warns. */
	dm_dmub_hw_resume(adev);
}

/* Tests for dm_dmub_sw_init() */

/**
 * dm_test_dmub_sw_init_unsupported_asic - Test sw init returns 0 for unsupported ASIC
 * @test: The KUnit test context
 *
 * For an IP version with no DMUB support, dm_dmub_sw_init() should return 0
 * before attempting to access the firmware.
 */
static void dm_test_dmub_sw_init_unsupported_asic(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(1, 0, 0);

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), 0);
}

/* Tests for dm_init_microcode() */

/**
 * dm_test_init_microcode_unsupported_asic - Test microcode init returns 0 for unsupported ASIC
 * @test: The KUnit test context
 *
 * For an IP version with no DMUB support, dm_init_microcode() should return 0
 * without requesting any firmware.
 */
static void dm_test_init_microcode_unsupported_asic(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(1, 0, 0);

	KUNIT_EXPECT_EQ(test, dm_init_microcode(adev), 0);
}

/* Tests for dm_dmub_get_vbios_bounding_box() */

/**
 * dm_test_dmub_get_vbios_bounding_box_default_null - Test default IP version returns NULL
 * @test: The KUnit test context
 *
 * For an IP version without a bounding-box size mapping, the switch falls
 * through to the default case and dm_dmub_get_vbios_bounding_box() returns
 * NULL without allocating GPU memory or issuing GPINT commands.
 */
static void dm_test_dmub_get_vbios_bounding_box_default_null(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 0);

	KUNIT_EXPECT_NULL(test, dm_dmub_get_vbios_bounding_box(adev));
}

/* Tests for dm_execute_dmub_cmd() */

/**
 * dm_test_execute_dmub_cmd_null_dmub_srv - Test command execution fails without DMUB service
 * @test: The KUnit test context
 *
 * With no DC DMUB service on the context, dc_dmub_srv_cmd_run() returns false
 * and dm_execute_dmub_cmd() propagates that failure.
 */
static void dm_test_execute_dmub_cmd_null_dmub_srv(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	union dmub_rb_cmd *cmd;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	cmd = kunit_kzalloc(test, sizeof(*cmd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cmd);

	spin_lock_init(&adev->dm.dmub_lock);
	ctx->driver_context = adev;
	ctx->dmub_srv = NULL;

	KUNIT_EXPECT_FALSE(test,
			   dm_execute_dmub_cmd(ctx, cmd, DM_DMUB_WAIT_TYPE_NO_WAIT));
}

/* Tests for amdgpu_dm_process_dmub_aux_transfer_sync() */

/**
 * dm_test_process_dmub_aux_transfer_sync_engine_acquire - Test AUX transfer engine-acquire failure
 * @test: The KUnit test context
 *
 * With dc->link_count == 0, dc_process_dmub_aux_transfer_async() rejects the
 * link index and amdgpu_dm_process_dmub_aux_transfer_sync() reports an
 * engine-acquire error and returns -1.
 */
static void dm_test_process_dmub_aux_transfer_sync_engine_acquire(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc *dc;
	struct aux_payload *payload;
	struct dmub_notification *notify;
	enum aux_return_code_type result = AUX_RET_SUCCESS;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	dc->link_count = 0;
	ctx->dc = dc;
	ctx->driver_context = adev;
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, -1);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_ERROR_ENGINE_ACQUIRE);
}

/**
 * dm_test_process_dmub_aux_transfer_sync_protocol_error - Test AUX protocol error result
 * @test: The KUnit test context
 *
 * With the completion pre-signaled and a fake DC DMUB service that rejects the
 * command after construction, the sync helper should propagate the notification
 * result without waiting for real firmware.
 */
static void dm_test_process_dmub_aux_transfer_sync_protocol_error(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc_context *dc_ctx;
	struct dc *dc;
	struct dc_link *link;
	struct ddc_service *ddc;
	struct aux_payload *payload;
	struct dmub_notification *notify;
	enum aux_return_code_type result = AUX_RET_SUCCESS;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc_ctx = kunit_kzalloc(test, sizeof(*dc_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc_ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	ddc = kunit_kzalloc(test, sizeof(*ddc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ddc);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	link->ddc = ddc;
	dc->ctx = dc_ctx;
	dc->link_count = 1;
	dc->links[0] = link;
	dc_ctx->dc = dc;
	dc_ctx->driver_context = adev;
	dc_ctx->dmub_srv = NULL;
	ctx->dc = dc;
	ctx->driver_context = adev;
	spin_lock_init(&adev->dm.dmub_lock);
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);
	complete(&adev->dm.dmub_aux_transfer_done);
	notify->result = AUX_RET_ERROR_PROTOCOL_ERROR;

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, -1);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_ERROR_PROTOCOL_ERROR);
}

/**
 * dm_test_process_dmub_aux_transfer_sync_copies_data - Test AUX reply data copy
 * @test: The KUnit test context
 *
 * On a successful notification, the sync helper should copy the bounded reply
 * data and report the high-nibble command reply when present.
 */
static void dm_test_process_dmub_aux_transfer_sync_copies_data(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc_context *dc_ctx;
	struct dc *dc;
	struct dc_link *link;
	struct ddc_service *ddc;
	struct aux_payload *payload;
	struct dmub_notification *notify;
	enum aux_return_code_type result = AUX_RET_ERROR_UNKNOWN;
	u8 data[4] = { 0 };
	u8 reply = 0;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc_ctx = kunit_kzalloc(test, sizeof(*dc_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc_ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	ddc = kunit_kzalloc(test, sizeof(*ddc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ddc);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	link->ddc = ddc;
	dc->ctx = dc_ctx;
	dc->link_count = 1;
	dc->links[0] = link;
	dc_ctx->dc = dc;
	dc_ctx->driver_context = adev;
	dc_ctx->dmub_srv = NULL;
	ctx->dc = dc;
	ctx->driver_context = adev;
	spin_lock_init(&adev->dm.dmub_lock);
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);
	complete(&adev->dm.dmub_aux_transfer_done);
	payload->data = data;
	payload->reply = &reply;
	payload->length = sizeof(data);
	notify->result = AUX_RET_SUCCESS;
	notify->aux_reply.command = 0xA4;
	notify->aux_reply.length = 3;
	notify->aux_reply.data[0] = 0x11;
	notify->aux_reply.data[1] = 0x22;
	notify->aux_reply.data[2] = 0x33;

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, 3);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_SUCCESS);
	KUNIT_EXPECT_EQ(test, reply, 0xA);
	KUNIT_EXPECT_EQ(test, data[0], 0x11);
	KUNIT_EXPECT_EQ(test, data[1], 0x22);
	KUNIT_EXPECT_EQ(test, data[2], 0x33);
}

/**
 * dm_test_process_dmub_aux_transfer_sync_write_status - Test AUX write status reply
 * @test: The KUnit test context
 *
 * A write-status-update retry still points payload->data at the caller's write
 * buffer, with payload->length zeroed. Only the partial-write status byte may
 * be copied there, however long a reply the sink sends.
 */
static void dm_test_process_dmub_aux_transfer_sync_write_status(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc_context *dc_ctx;
	struct dc *dc;
	struct dc_link *link;
	struct ddc_service *ddc;
	struct aux_payload *payload;
	struct dmub_notification *notify;
	enum aux_return_code_type result = AUX_RET_ERROR_UNKNOWN;
	u8 data[16] = { 0 };
	u8 reply = 0;
	int ret;
	int i;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc_ctx = kunit_kzalloc(test, sizeof(*dc_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc_ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	ddc = kunit_kzalloc(test, sizeof(*ddc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ddc);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	link->ddc = ddc;
	dc->ctx = dc_ctx;
	dc->link_count = 1;
	dc->links[0] = link;
	dc_ctx->dc = dc;
	dc_ctx->driver_context = adev;
	dc_ctx->dmub_srv = NULL;
	ctx->dc = dc;
	ctx->driver_context = adev;
	spin_lock_init(&adev->dm.dmub_lock);
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);
	complete(&adev->dm.dmub_aux_transfer_done);
	payload->data = data;
	payload->reply = &reply;
	payload->length = 0;
	payload->i2c_over_aux = true;
	payload->write_status_update = true;
	notify->result = AUX_RET_SUCCESS;
	notify->aux_reply.length = sizeof(notify->aux_reply.data);
	memset(notify->aux_reply.data, 0x5A, sizeof(notify->aux_reply.data));

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_SUCCESS);
	KUNIT_EXPECT_EQ(test, data[0], 0x5A);
	for (i = 1; i < ARRAY_SIZE(data); i++)
		KUNIT_EXPECT_EQ(test, data[i], 0);
}

/**
 * dm_test_process_dmub_aux_transfer_sync_zero_length - Test AUX reply with no data
 * @test: The KUnit test context
 *
 * On a successful notification whose reply carries no data, the sync helper
 * takes the zero-length branch and returns the reply length (0) without
 * copying any payload data.
 */
static void dm_test_process_dmub_aux_transfer_sync_zero_length(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc_context *dc_ctx;
	struct dc *dc;
	struct dc_link *link;
	struct ddc_service *ddc;
	struct aux_payload *payload;
	struct dmub_notification *notify;
	enum aux_return_code_type result = AUX_RET_ERROR_UNKNOWN;
	u8 data[4] = { 0 };
	u8 reply = 0;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc_ctx = kunit_kzalloc(test, sizeof(*dc_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc_ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	ddc = kunit_kzalloc(test, sizeof(*ddc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ddc);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	link->ddc = ddc;
	dc->ctx = dc_ctx;
	dc->link_count = 1;
	dc->links[0] = link;
	dc_ctx->dc = dc;
	dc_ctx->driver_context = adev;
	dc_ctx->dmub_srv = NULL;
	ctx->dc = dc;
	ctx->driver_context = adev;
	spin_lock_init(&adev->dm.dmub_lock);
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);
	complete(&adev->dm.dmub_aux_transfer_done);
	payload->data = data;
	payload->reply = &reply;
	payload->length = sizeof(data);
	notify->result = AUX_RET_SUCCESS;
	notify->aux_reply.command = 0x03;
	notify->aux_reply.length = 0;

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_SUCCESS);
	KUNIT_EXPECT_EQ(test, reply, 0x3);
}

/* Tests for amdgpu_dm_process_dmub_set_config_sync() */

/**
 * dm_test_process_dmub_set_config_sync_unknown_error - Test SET_CONFIG completes with unknown error
 * @test: The KUnit test context
 *
 * With no DC DMUB service, dc_process_dmub_set_config_async() cannot reach the
 * firmware and reports the command as completed with SET_CONFIG_UNKNOWN_ERROR,
 * so amdgpu_dm_process_dmub_set_config_sync() returns 0 with that status.
 */
static void dm_test_process_dmub_set_config_sync_unknown_error(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dc_context *dc_ctx;
	struct dc *dc;
	struct dc_link *link;
	struct set_config_cmd_payload *payload;
	struct dmub_notification *notify;
	enum set_config_status result = SET_CONFIG_PENDING;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dc_ctx = kunit_kzalloc(test, sizeof(*dc_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc_ctx);

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	payload = kunit_kzalloc(test, sizeof(*payload), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, payload);

	notify = kunit_kzalloc(test, sizeof(*notify), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, notify);

	dc->ctx = dc_ctx;
	dc_ctx->dmub_srv = NULL;
	dc->links[0] = link;
	ctx->dc = dc;
	ctx->driver_context = adev;
	adev->dm.dmub_notify = notify;
	mutex_init(&adev->dm.dpia_aux_lock);
	init_completion(&adev->dm.dmub_aux_transfer_done);

	ret = amdgpu_dm_process_dmub_set_config_sync(ctx, 0, payload, &result);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result, SET_CONFIG_UNKNOWN_ERROR);
}

static struct amdgpu_device *dm_test_alloc_adev_with_link(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc_dmub(test);
	struct dc_link *link;

	link = kunit_kzalloc(test, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	link->ddc = kunit_kzalloc(test, sizeof(*link->ddc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link->ddc);

	link->ctx = adev->dm.dc->ctx;
	adev->dm.dc->links[0] = link;
	adev->dm.dc->link_count = 1;

	adev->dm.dmub_notify = kunit_kzalloc(test, sizeof(struct dmub_notification), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev->dm.dmub_notify);

	init_completion(&adev->dm.dmub_aux_transfer_done);

	return adev;
}

/**
 * dm_test_process_dmub_set_config_sync_pending_notified - Test a pending SET_CONFIG completes
 * @test: The KUnit test context
 *
 * When DMUB accepts the command without an immediate status, the sync helper
 * waits for the outbox notification, reports its status and rearms the
 * completion for the next request.
 */
static void dm_test_process_dmub_set_config_sync_pending_notified(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_link(test);
	struct set_config_cmd_payload payload = { 0 };
	enum set_config_status result = SET_CONFIG_PENDING;
	int ret;

	adev->dm.dmub_notify->sc_status = SET_CONFIG_ACK_RECEIVED;
	complete(&adev->dm.dmub_aux_transfer_done);

	ret = amdgpu_dm_process_dmub_set_config_sync(adev->dm.dc->ctx, 0, &payload, &result);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result, SET_CONFIG_ACK_RECEIVED);
	KUNIT_EXPECT_FALSE(test, completion_done(&adev->dm.dmub_aux_transfer_done));
}

/**
 * dm_test_process_dmub_set_config_sync_timeout - Test a pending SET_CONFIG times out
 * @test: The KUnit test context
 *
 * When DMUB accepts the command but no notification arrives within the 10
 * second wait, the sync helper returns -1 with SET_CONFIG_UNKNOWN_ERROR.
 */
static void dm_test_process_dmub_set_config_sync_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_link(test);
	struct set_config_cmd_payload payload = { 0 };
	enum set_config_status result = SET_CONFIG_PENDING;
	int ret;

	ret = amdgpu_dm_process_dmub_set_config_sync(adev->dm.dc->ctx, 0, &payload, &result);

	KUNIT_EXPECT_EQ(test, ret, -1);
	KUNIT_EXPECT_EQ(test, result, SET_CONFIG_UNKNOWN_ERROR);
}

/**
 * dm_test_process_dmub_aux_transfer_sync_timeout - Test AUX transfer reply timeout
 * @test: The KUnit test context
 *
 * When DMUB accepts the AUX request but never signals a reply within the 10
 * second wait, the sync helper returns -1 with AUX_RET_ERROR_TIMEOUT.
 */
static void dm_test_process_dmub_aux_transfer_sync_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_link(test);
	struct aux_payload payload = { 0 };
	enum aux_return_code_type result = AUX_RET_SUCCESS;
	int ret;

	ret = amdgpu_dm_process_dmub_aux_transfer_sync(adev->dm.dc->ctx, 0, &payload, &result);

	KUNIT_EXPECT_EQ(test, ret, -1);
	KUNIT_EXPECT_EQ(test, result, AUX_RET_ERROR_TIMEOUT);
}

/* Tests for abort_fused_io() */

/**
 * dm_test_abort_fused_io_no_dmub_srv - Test fused IO abort is a safe no-op without DMUB service
 * @test: The KUnit test context
 *
 * abort_fused_io() builds an abort command and submits it via
 * dm_execute_dmub_cmd(); with no DC DMUB service the submission fails
 * silently and the call must not crash.
 */
static void dm_test_abort_fused_io_no_dmub_srv(struct kunit *test)
{
	struct amdgpu_device *adev;
	struct dc_context *ctx;
	struct dmub_cmd_fused_request *req;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, req);

	spin_lock_init(&adev->dm.dmub_lock);
	ctx->driver_context = adev;
	ctx->dmub_srv = NULL;

	/* Must not crash. */
	abort_fused_io(ctx, req);
}

/* Tests for amdgpu_dm_execute_fused_io() */

#define DM_TEST_FUSED_DDC_LINE	2
#define DM_TEST_FUSED_ID	0x5a

/*
 * Fill @cmd with a fused IO request the fake DMUB echoes back as accepted, and
 * seed the reply slot of its DDC line with a reply carrying @reply_id as if
 * the DMUB outbox callback had already delivered it.
 */
static struct completion *dm_test_prepare_fused_io(struct amdgpu_device *adev,
						   union dmub_rb_cmd *cmd, u8 reply_id)
{
	struct fused_io_sync *sync = &adev->dm.fused_io[DM_TEST_FUSED_DDC_LINE];
	struct dmub_cmd_fused_request *reply = (struct dmub_cmd_fused_request *)sync->reply_data;

	cmd->fused_io.header.ret_status = 1;
	cmd->fused_io.request.status = FUSED_REQUEST_STATUS_SUCCESS;
	cmd->fused_io.request.identifier = DM_TEST_FUSED_ID;
	cmd->fused_io.request.u.aux.ddc_line = DM_TEST_FUSED_DDC_LINE;

	init_completion(&sync->replied);
	reply->status = FUSED_REQUEST_STATUS_REPLY;
	reply->identifier = reply_id;
	complete(&sync->replied);

	return &sync->replied;
}

/**
 * dm_test_execute_fused_io_reply_matches - Test fused IO returns the matching reply
 * @test: The KUnit test context
 *
 * Once DMUB accepts the request, a reply with the same identifier must be
 * copied into the caller's request and the reply completion rearmed.
 */
static void dm_test_execute_fused_io_reply_matches(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_link(test);
	union dmub_rb_cmd cmd = { 0 };
	struct completion *replied = dm_test_prepare_fused_io(adev, &cmd, DM_TEST_FUSED_ID);

	KUNIT_EXPECT_TRUE(test, amdgpu_dm_execute_fused_io(adev, adev->dm.dc->links[0], &cmd, 1,
							   1000));
	KUNIT_EXPECT_EQ(test, cmd.fused_io.request.status, FUSED_REQUEST_STATUS_REPLY);
	KUNIT_EXPECT_FALSE(test, completion_done(replied));
}

/**
 * dm_test_execute_fused_io_reply_mismatch_aborts - Test a stale reply leads to abort
 * @test: The KUnit test context
 *
 * A reply for a different identifier is discarded; when no matching reply
 * arrives before the timeout, the request is marked timed out and an abort
 * command follows the execute command into the DMUB inbox.
 */
static void dm_test_execute_fused_io_reply_mismatch_aborts(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_link(test);
	u32 wrpt = adev->dm.dmub_srv->inbox1.rb.wrpt;
	union dmub_rb_cmd cmd = { 0 };

	dm_test_prepare_fused_io(adev, &cmd, DM_TEST_FUSED_ID + 1);

	KUNIT_EXPECT_FALSE(test, amdgpu_dm_execute_fused_io(adev, adev->dm.dc->links[0], &cmd, 1,
							    1000));
	KUNIT_EXPECT_EQ(test, cmd.fused_io.request.status, FUSED_REQUEST_STATUS_TIMEOUT);
	KUNIT_EXPECT_EQ(test, adev->dm.dmub_srv->inbox1.rb.wrpt, wrpt + 2 * DMUB_RB_CMD_SIZE);
}

/*
 * Fake CGS device: the DMUB register callbacks reach the hardware through
 * cgs_read_register()/cgs_write_register(), which dispatch via the ops table
 * at the start of struct cgs_device.
 */

#define DM_TEST_GPINT_REG		(0x34c0 + 0x01f8)
#define DM_TEST_GPINT_STATUS_MASK	0xF0000000U

struct dm_test_cgs_ctx {
	struct cgs_device dev;
	u32 last_write;
	unsigned int write_calls;
	unsigned int read_calls;
	unsigned int last_write_offset;
	unsigned int last_read_offset;
	/* 1-based index of the write that must never be acked; 0 acks all */
	unsigned int fail_on_write;
};

static struct dm_test_cgs_ctx dm_test_cgs;

static uint32_t dm_test_cgs_read_register(struct cgs_device *cgs_device,
					  unsigned int offset)
{
	dm_test_cgs.read_calls++;
	dm_test_cgs.last_read_offset = offset;

	if (dm_test_cgs.fail_on_write == dm_test_cgs.write_calls)
		return ~dm_test_cgs.last_write;

	/* The firmware acks a GPINT by clearing the status nibble. */
	return dm_test_cgs.last_write & ~DM_TEST_GPINT_STATUS_MASK;
}

static void dm_test_cgs_write_register(struct cgs_device *cgs_device,
				       unsigned int offset, uint32_t value)
{
	dm_test_cgs.write_calls++;
	dm_test_cgs.last_write_offset = offset;
	dm_test_cgs.last_write = value;
}

static const struct cgs_ops dm_test_cgs_ops = {
	.read_register = dm_test_cgs_read_register,
	.write_register = dm_test_cgs_write_register,
};

/*
 * Fake buffer object allocator: amdgpu_bo_create_kernel() and
 * amdgpu_bo_free_kernel() need a live TTM device, so both the DMUB framebuffer
 * allocation and dm_allocate_gpu_mem() are routed through this fake.
 */

#define DM_TEST_FAKE_GPU_ADDR	0x1234ABCD0000ULL

struct dm_test_bo_ctx {
	void *cpu_ptr;
	int create_ret;
	unsigned int create_calls;
	unsigned int free_calls;
	unsigned long create_size;
	u32 create_domain;
};

static struct dm_test_bo_ctx dm_test_bo;

static int dm_test_bo_create_kernel(struct amdgpu_device *adev, unsigned long size,
				    int align, u32 domain, struct amdgpu_bo **bo_ptr,
				    u64 *gpu_addr, void **cpu_addr)
{
	dm_test_bo.create_calls++;
	dm_test_bo.create_size = size;
	dm_test_bo.create_domain = domain;

	if (dm_test_bo.create_ret)
		return dm_test_bo.create_ret;

	*gpu_addr = DM_TEST_FAKE_GPU_ADDR;
	*cpu_addr = dm_test_bo.cpu_ptr;

	return 0;
}

static void dm_test_bo_free_kernel(struct amdgpu_bo **bo, u64 *gpu_addr, void **cpu_addr)
{
	dm_test_bo.free_calls++;

	*bo = NULL;
	*gpu_addr = 0;
	*cpu_addr = NULL;
}

static const struct amdgpu_dm_services_kunit_ops dm_test_services_ops = {
	.bo_create_kernel = dm_test_bo_create_kernel,
	.bo_free_kernel = dm_test_bo_free_kernel,
};

/* Fake firmware loader, records the firmware name the ASIC switch selected. */

static char dm_test_ucode_name[64];
static unsigned int dm_test_ucode_calls;
static int dm_test_ucode_ret;

static __printf(4, 5) int dm_test_ucode_request(struct amdgpu_device *adev,
						const struct firmware **fw,
						enum amdgpu_ucode_required required,
						const char *fmt, ...)
{
	va_list args;

	dm_test_ucode_calls++;

	va_start(args, fmt);
	vsnprintf(dm_test_ucode_name, sizeof(dm_test_ucode_name), fmt, args);
	va_end(args);

	return dm_test_ucode_ret;
}

static const struct amdgpu_dm_dmub_kunit_ops dm_test_dmub_ops = {
	.bo_create_kernel = dm_test_bo_create_kernel,
	.ucode_request = dm_test_ucode_request,
};

static int dm_test_dmub_hw_access_init(struct kunit *test)
{
	void *cpu_ptr;

	cpu_ptr = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cpu_ptr);

	dm_test_bo = (struct dm_test_bo_ctx) { .cpu_ptr = cpu_ptr };
	dm_test_cgs = (struct dm_test_cgs_ctx) { .dev.ops = &dm_test_cgs_ops };
	dm_test_ucode_name[0] = '\0';
	dm_test_ucode_calls = 0;
	dm_test_ucode_ret = 0;

	amdgpu_dm_services_kunit_set_ops(&dm_test_services_ops);
	amdgpu_dm_dmub_kunit_set_ops(&dm_test_dmub_ops);

	return 0;
}

static void dm_test_dmub_hw_access_exit(struct kunit *test)
{
	amdgpu_dm_services_kunit_set_ops(NULL);
	amdgpu_dm_dmub_kunit_set_ops(NULL);
}

static struct amdgpu_device *dm_test_alloc_adev_with_cgs(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->dm.cgs_device = &dm_test_cgs.dev;
	INIT_LIST_HEAD(&adev->dm.da_list);

	return adev;
}

/* Tests for amdgpu_dm_dmub_reg_read() and amdgpu_dm_dmub_reg_write() */

/**
 * dm_test_dmub_reg_write_then_read - Test the DMUB register access callbacks
 * @test: The KUnit test context
 *
 * The callbacks the DMUB service is created with must forward to the DC
 * context of the device passed as their opaque user context.
 */
static void dm_test_dmub_reg_write_then_read(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_dc(test);
	struct dc_perf_trace *perf_trace;

	perf_trace = kunit_kzalloc(test, sizeof(*perf_trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, perf_trace);

	adev->dm.dc->ctx->cgs_device = &dm_test_cgs.dev;
	adev->dm.dc->ctx->perf_trace = perf_trace;

	amdgpu_dm_dmub_reg_write(adev, 0x1234, 0x0BADF00D);

	KUNIT_EXPECT_EQ(test, dm_test_cgs.write_calls, 1U);
	KUNIT_EXPECT_EQ(test, dm_test_cgs.last_write_offset, 0x1234U);
	KUNIT_EXPECT_EQ(test, dm_test_cgs.last_write, 0x0BADF00DU);

	KUNIT_EXPECT_EQ(test, amdgpu_dm_dmub_reg_read(adev, 0x1234), 0x0BADF00DU);
	KUNIT_EXPECT_EQ(test, dm_test_cgs.read_calls, 1U);
	KUNIT_EXPECT_EQ(test, dm_test_cgs.last_read_offset, 0x1234U);
}

/* Tests for dm_dmub_get_vbios_bounding_box() */

/**
 * dm_test_dmub_get_vbios_bounding_box_success - Test the full bounding box handshake
 * @test: The KUnit test context
 *
 * Every ASIC with a bounding box allocates a non-zero GART buffer, then sends
 * and gets an ack for the four address words and the copy request.
 */
static void dm_test_dmub_get_vbios_bounding_box_success(struct kunit *test)
{
	static const u32 ip_versions[] = {
		IP_VERSION(4, 0, 1),
		IP_VERSION(4, 2, 0),
		IP_VERSION(4, 2, 1),
		IP_VERSION(6, 0, 0),
	};
	struct amdgpu_device *adev = dm_test_alloc_adev_with_cgs(test);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ip_versions); i++) {
		void *bb;

		adev->ip_versions[DCE_HWIP][0] = ip_versions[i];

		bb = dm_dmub_get_vbios_bounding_box(adev);

		KUNIT_EXPECT_PTR_EQ_MSG(test, bb, dm_test_bo.cpu_ptr,
					"IP version 0x%08x", ip_versions[i]);
		KUNIT_EXPECT_GT_MSG(test, dm_test_bo.create_size, 0UL,
				    "IP version 0x%08x", ip_versions[i]);
		KUNIT_EXPECT_EQ(test, dm_test_bo.create_domain,
				(u32)AMDGPU_GEM_DOMAIN_GTT);
		KUNIT_EXPECT_EQ(test, dm_test_cgs.last_write_offset,
				(unsigned int)DM_TEST_GPINT_REG);
		/* Four address words plus the copy request per ASIC. */
		KUNIT_EXPECT_EQ(test, dm_test_cgs.write_calls, 5 * (i + 1));

		dm_free_gpu_mem(adev, DC_MEM_ALLOC_TYPE_GART, bb);
	}
}

/**
 * dm_test_dmub_get_vbios_bounding_box_alloc_fails - Test the allocation failure path
 * @test: The KUnit test context
 *
 * When the GPU memory allocation fails, no GPINT command is sent.
 */
static void dm_test_dmub_get_vbios_bounding_box_alloc_fails(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_cgs(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);
	dm_test_bo.create_ret = -ENOMEM;

	KUNIT_EXPECT_NULL(test, dm_dmub_get_vbios_bounding_box(adev));
	KUNIT_EXPECT_EQ(test, dm_test_cgs.write_calls, 0U);
}

/**
 * dm_test_dmub_get_vbios_bounding_box_addr_timeout - Test an unacked address word
 * @test: The KUnit test context
 *
 * When the firmware never acks the first address word, the handshake stops
 * there and the buffer is released.
 */
static void dm_test_dmub_get_vbios_bounding_box_addr_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_cgs(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);
	dm_test_cgs.fail_on_write = 1;

	KUNIT_EXPECT_NULL(test, dm_dmub_get_vbios_bounding_box(adev));
	KUNIT_EXPECT_EQ(test, dm_test_cgs.write_calls, 1U);
	KUNIT_EXPECT_EQ(test, dm_test_bo.free_calls, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&adev->dm.da_list));
}

/**
 * dm_test_dmub_get_vbios_bounding_box_copy_timeout - Test an unacked copy request
 * @test: The KUnit test context
 *
 * When all four address words are acked but the copy request is not, the
 * buffer is released and no bounding box is returned.
 */
static void dm_test_dmub_get_vbios_bounding_box_copy_timeout(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_cgs(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);
	dm_test_cgs.fail_on_write = 5;

	KUNIT_EXPECT_NULL(test, dm_dmub_get_vbios_bounding_box(adev));
	KUNIT_EXPECT_EQ(test, dm_test_cgs.write_calls, 5U);
	KUNIT_EXPECT_EQ(test, dm_test_bo.free_calls, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&adev->dm.da_list));
}

/* Tests for dm_init_microcode() */

struct dm_test_ucode_case {
	u32 dce_version;
	u32 gc_version;
	u32 external_rev_id;
	const char *fw_name;
};

static const struct dm_test_ucode_case dm_test_ucode_cases[] = {
	{ IP_VERSION(2, 1, 0), 0, 0, FIRMWARE_RENOIR_DMUB },
	{ IP_VERSION(2, 1, 0), 0, GREEN_SARDINE_A0, FIRMWARE_GREEN_SARDINE_DMUB },
	{ IP_VERSION(3, 0, 0), IP_VERSION(10, 3, 0), 0, FIRMWARE_SIENNA_CICHLID_DMUB },
	{ IP_VERSION(3, 0, 0), IP_VERSION(10, 3, 2), 0, FIRMWARE_NAVY_FLOUNDER_DMUB },
	{ IP_VERSION(3, 0, 1), 0, 0, FIRMWARE_VANGOGH_DMUB },
	{ IP_VERSION(3, 0, 2), 0, 0, FIRMWARE_DIMGREY_CAVEFISH_DMUB },
	{ IP_VERSION(3, 0, 3), 0, 0, FIRMWARE_BEIGE_GOBY_DMUB },
	{ IP_VERSION(3, 1, 2), 0, 0, FIRMWARE_YELLOW_CARP_DMUB },
	{ IP_VERSION(3, 1, 3), 0, 0, FIRMWARE_YELLOW_CARP_DMUB },
	{ IP_VERSION(3, 1, 4), 0, 0, FIRMWARE_DCN_314_DMUB },
	{ IP_VERSION(3, 1, 5), 0, 0, FIRMWARE_DCN_315_DMUB },
	{ IP_VERSION(3, 1, 6), 0, 0, FIRMWARE_DCN316_DMUB },
	{ IP_VERSION(3, 2, 0), 0, 0, FIRMWARE_DCN_V3_2_0_DMCUB },
	{ IP_VERSION(3, 2, 1), 0, 0, FIRMWARE_DCN_V3_2_1_DMCUB },
	{ IP_VERSION(3, 5, 0), 0, 0, FIRMWARE_DCN_35_DMUB },
	{ IP_VERSION(3, 5, 1), 0, 0, FIRMWARE_DCN_351_DMUB },
	{ IP_VERSION(3, 6, 0), 0, 0, FIRMWARE_DCN_36_DMUB },
	{ IP_VERSION(4, 0, 1), 0, 0, FIRMWARE_DCN_401_DMUB },
	{ IP_VERSION(4, 2, 0), 0, 0, FIRMWARE_DCN_42_DMUB },
	{ IP_VERSION(4, 2, 1), 0, 0, FIRMWARE_DCN_42B_DMUB },
	{ IP_VERSION(6, 0, 0), 0, 0, FIRMWARE_DCN_60_DMUB },
};

/**
 * dm_test_init_microcode_fw_names - Test the ASIC to firmware name mapping
 * @test: The KUnit test context
 */
static void dm_test_init_microcode_fw_names(struct kunit *test)
{
	struct amdgpu_device *adev;
	unsigned int i;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	for (i = 0; i < ARRAY_SIZE(dm_test_ucode_cases); i++) {
		const struct dm_test_ucode_case *c = &dm_test_ucode_cases[i];

		adev->ip_versions[DCE_HWIP][0] = c->dce_version;
		adev->ip_versions[GC_HWIP][0] = c->gc_version;
		adev->external_rev_id = c->external_rev_id;
		dm_test_ucode_name[0] = '\0';

		KUNIT_EXPECT_EQ_MSG(test, dm_init_microcode(adev), 0,
				    "IP version 0x%08x", c->dce_version);
		KUNIT_EXPECT_STREQ_MSG(test, dm_test_ucode_name, c->fw_name,
				       "IP version 0x%08x", c->dce_version);
	}

	KUNIT_EXPECT_EQ(test, dm_test_ucode_calls,
			(unsigned int)ARRAY_SIZE(dm_test_ucode_cases));
}

/**
 * dm_test_init_microcode_request_fails - Test a firmware request failure
 * @test: The KUnit test context
 */
static void dm_test_init_microcode_request_fails(struct kunit *test)
{
	struct amdgpu_device *adev;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 0);
	dm_test_ucode_ret = -ENOENT;

	KUNIT_EXPECT_EQ(test, dm_init_microcode(adev), -ENOENT);
}

/* Tests for dm_dmub_sw_init() */

static struct amdgpu_device *dm_test_alloc_adev_for_sw_init(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_with_cgs(test);

	adev->dm.dmub_fw = dm_test_alloc_dmub_fw(test);
	adev->bios = kunit_kzalloc(test, 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev->bios);
	adev->bios_size = 4;

	return adev;
}

static void dm_test_free_sw_init(struct amdgpu_device *adev)
{
	kfree(adev->dm.dmub_srv);
	kfree(adev->dm.dmub_fb_info);
	adev->dm.dmub_srv = NULL;
	adev->dm.dmub_fb_info = NULL;
}

/**
 * dm_test_dmub_sw_init_asic_mapping - Test the ASIC to DMUB service mapping
 * @test: The KUnit test context
 *
 * Every supported ASIC must get past DMUB service creation and region
 * calculation. The framebuffer allocation is forced to fail so the tests stop
 * before the memory layout is rebased onto a fake buffer.
 */
static void dm_test_dmub_sw_init_asic_mapping(struct kunit *test)
{
	static const u32 ip_versions[] = {
		IP_VERSION(2, 1, 0), IP_VERSION(3, 0, 0), IP_VERSION(3, 0, 1),
		IP_VERSION(3, 0, 2), IP_VERSION(3, 0, 3), IP_VERSION(3, 1, 2),
		IP_VERSION(3, 1, 3), IP_VERSION(3, 1, 4), IP_VERSION(3, 1, 5),
		IP_VERSION(3, 1, 6), IP_VERSION(3, 2, 0), IP_VERSION(3, 2, 1),
		IP_VERSION(3, 5, 0), IP_VERSION(3, 5, 1), IP_VERSION(3, 6, 0),
		IP_VERSION(4, 0, 1), IP_VERSION(4, 2, 0), IP_VERSION(4, 2, 1),
		IP_VERSION(6, 0, 0),
	};
	struct amdgpu_device *adev = dm_test_alloc_adev_for_sw_init(test);
	unsigned int i;

	dm_test_bo.create_ret = -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(ip_versions); i++) {
		adev->ip_versions[DCE_HWIP][0] = ip_versions[i];

		KUNIT_EXPECT_EQ_MSG(test, dm_dmub_sw_init(adev), -ENOMEM,
				    "IP version 0x%08x", ip_versions[i]);

		dm_test_free_sw_init(adev);
	}

	KUNIT_EXPECT_EQ(test, dm_test_bo.create_calls, (unsigned int)ARRAY_SIZE(ip_versions));
}

/**
 * dm_test_dmub_sw_init_framebuffer_domain - Test the framebuffer memory domain
 * @test: The KUnit test context
 *
 * dm_dmub_sw_init() allows both VRAM and GTT for every ASIC, including
 * DCN32. The allocation is forced to fail so the test records the domain
 * and stops.
 */
static void dm_test_dmub_sw_init_framebuffer_domain(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_for_sw_init(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 2, 0);
	dm_test_bo.create_ret = -ENOMEM;

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), -ENOMEM);
	KUNIT_EXPECT_EQ(test, dm_test_bo.create_domain,
			(u32)(AMDGPU_GEM_DOMAIN_GTT | AMDGPU_GEM_DOMAIN_VRAM));

	dm_test_free_sw_init(adev);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(3, 5, 0);

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), -ENOMEM);
	KUNIT_EXPECT_EQ(test, dm_test_bo.create_domain,
			(u32)(AMDGPU_GEM_DOMAIN_GTT | AMDGPU_GEM_DOMAIN_VRAM));

	dm_test_free_sw_init(adev);
}

/**
 * dm_test_dmub_sw_init_success - Test a complete software init
 * @test: The KUnit test context
 *
 * With a fake framebuffer allocator and a fake CGS device, software init
 * should publish the framebuffer info, the bounding box and the instruction
 * constant size.
 */
static void dm_test_dmub_sw_init_success(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_for_sw_init(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), 0);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dmub_srv);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dmub_fb_info);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.bb_from_dmub);
	KUNIT_EXPECT_EQ(test, adev->dm.dmcub_fw_version, DMUB_FW_VERSION(9, 9, 9));
	/* Meta info lookup fails on the fake firmware and trims a PSP footer. */
	KUNIT_EXPECT_EQ(test, adev->dm.fw_inst_size,
			(u32)(DM_TEST_FW_INST_CONST_BYTES - PSP_HEADER_BYTES_256 -
			      PSP_FOOTER_BYTES_256));

	dm_free_gpu_mem(adev, DC_MEM_ALLOC_TYPE_GART, adev->dm.bb_from_dmub);
	dm_test_free_sw_init(adev);
}

/**
 * dm_test_dmub_sw_init_bss_data - Test software init with a BSS data region
 * @test: The KUnit test context
 *
 * A non-zero BSS data size makes software init point the firmware meta info
 * lookup at the legacy metadata region instead of the instruction constants.
 */
static void dm_test_dmub_sw_init_bss_data(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_for_sw_init(test);
	struct dmcub_firmware_header_v1_0 *hdr;

	hdr = (struct dmcub_firmware_header_v1_0 *)adev->dm.dmub_fw->data;
	hdr->bss_data_bytes = cpu_to_le32(512);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), 0);
	KUNIT_EXPECT_NOT_NULL(test, adev->dm.dmub_fb_info);

	dm_free_gpu_mem(adev, DC_MEM_ALLOC_TYPE_GART, adev->dm.bb_from_dmub);
	dm_test_free_sw_init(adev);
}

/**
 * dm_test_dmub_sw_init_psp_load - Test the PSP firmware load registration
 * @test: The KUnit test context
 *
 * When the firmware is loaded by the PSP, software init must register the
 * DMCUB microcode with the AMDGPU firmware loader.
 */
static void dm_test_dmub_sw_init_psp_load(struct kunit *test)
{
	struct amdgpu_device *adev = dm_test_alloc_adev_for_sw_init(test);

	adev->ip_versions[DCE_HWIP][0] = IP_VERSION(6, 0, 0);
	adev->firmware.load_type = AMDGPU_FW_LOAD_PSP;

	KUNIT_EXPECT_EQ(test, dm_dmub_sw_init(adev), 0);
	KUNIT_EXPECT_EQ(test, adev->firmware.ucode[AMDGPU_UCODE_ID_DMCUB].ucode_id,
			AMDGPU_UCODE_ID_DMCUB);
	KUNIT_EXPECT_PTR_EQ(test, adev->firmware.ucode[AMDGPU_UCODE_ID_DMCUB].fw,
			    adev->dm.dmub_fw);
	KUNIT_EXPECT_EQ(test, adev->firmware.fw_size,
			(u32)ALIGN(DM_TEST_FW_INST_CONST_BYTES, PAGE_SIZE));

	dm_free_gpu_mem(adev, DC_MEM_ALLOC_TYPE_GART, adev->dm.bb_from_dmub);
	dm_test_free_sw_init(adev);
}

static struct kunit_case amdgpu_dm_dmub_tests[] = {
	/* dm_register_dmub_notify_callback() */
	KUNIT_CASE(dm_test_register_dmub_notify_callback_null_callback),
	KUNIT_CASE(dm_test_register_dmub_notify_callback_type_out_of_range),
	KUNIT_CASE(dm_test_register_dmub_notify_callback_valid),
	KUNIT_CASE(dm_test_register_dmub_notify_callback_offload_false),
	/* dm_dmub_aux_setconfig_callback() */
	KUNIT_CASE(dm_test_dmub_aux_setconfig_callback_copies_and_completes),
	KUNIT_CASE(dm_test_dmub_aux_setconfig_callback_non_aux_no_complete),
	KUNIT_CASE(dm_test_dmub_aux_setconfig_callback_aux_with_null_dm_notify),
	KUNIT_CASE(dm_test_dmub_aux_setconfig_callback_set_config_reply),
	/* dm_dmub_aux_fused_io_callback() */
	KUNIT_CASE(dm_test_dmub_aux_fused_io_callback_copies_reply_and_completes),
	KUNIT_CASE(dm_test_dmub_aux_fused_io_callback_max_ddc_line),
	KUNIT_CASE(dm_test_dmub_aux_fused_io_callback_null_args),
	/* dm_get_default_ips_mode() */
	KUNIT_CASE(dm_test_get_default_ips_mode_dcn35),
	KUNIT_CASE(dm_test_get_default_ips_mode_dcn351),
	KUNIT_CASE(dm_test_get_default_ips_mode_dcn36),
	KUNIT_CASE(dm_test_get_default_ips_mode_older_than_dcn35),
	KUNIT_CASE(dm_test_get_default_ips_mode_newer_default),
	/* dm_dmub_hw_init() */
	KUNIT_CASE(dm_test_dmub_hw_init_no_dmub_srv),
	KUNIT_CASE(dm_test_dmub_hw_init_no_fb_info),
	KUNIT_CASE(dm_test_dmub_hw_init_no_firmware),
	KUNIT_CASE(dm_test_dmub_hw_init_success_fake_dmub),
	KUNIT_CASE(dm_test_dmub_hw_init_lsdma_buffer),
	KUNIT_CASE(dm_test_dmub_hw_init_no_hw_support),
	KUNIT_CASE(dm_test_dmub_hw_init_bss_data),
	KUNIT_CASE(dm_test_dmub_hw_init_hw_init_fails),
	KUNIT_CASE(dm_test_dmub_hw_init_auto_load_timeout),
	KUNIT_CASE(dm_test_dmub_hw_init_apu_dpia_dcn35),
	KUNIT_CASE(dm_test_dmub_hw_init_sanity_checks_dcn31),
	KUNIT_CASE(dm_test_dmub_hw_init_sanity_checks_dcn314),
	KUNIT_CASE(dm_test_dmub_hw_init_dmcu_abm),
	KUNIT_CASE(dm_test_dmub_hw_init_alt_channel_apertures),
	KUNIT_CASE(dm_test_dmub_hw_init_alt_channel_rejected),
	/* dm_dmub_hw_resume() */
	KUNIT_CASE(dm_test_dmub_hw_resume_no_dmub_srv),
	KUNIT_CASE(dm_test_dmub_hw_resume_initialized_dmub),
	KUNIT_CASE(dm_test_dmub_hw_resume_full_init),
	KUNIT_CASE(dm_test_dmub_hw_resume_init_check_failed),
	KUNIT_CASE(dm_test_dmub_hw_resume_auto_load_timeout),
	/* dm_dmub_sw_init() */
	KUNIT_CASE(dm_test_dmub_sw_init_unsupported_asic),
	/* dm_init_microcode() */
	KUNIT_CASE(dm_test_init_microcode_unsupported_asic),
	/* dm_dmub_get_vbios_bounding_box() */
	KUNIT_CASE(dm_test_dmub_get_vbios_bounding_box_default_null),
	/* dm_execute_dmub_cmd() */
	KUNIT_CASE(dm_test_execute_dmub_cmd_null_dmub_srv),
	/* amdgpu_dm_process_dmub_aux_transfer_sync() */
	KUNIT_CASE(dm_test_process_dmub_aux_transfer_sync_engine_acquire),
	KUNIT_CASE(dm_test_process_dmub_aux_transfer_sync_protocol_error),
	KUNIT_CASE(dm_test_process_dmub_aux_transfer_sync_copies_data),
	KUNIT_CASE(dm_test_process_dmub_aux_transfer_sync_write_status),
	KUNIT_CASE(dm_test_process_dmub_aux_transfer_sync_zero_length),
	KUNIT_CASE_SLOW(dm_test_process_dmub_aux_transfer_sync_timeout),
	/* amdgpu_dm_process_dmub_set_config_sync() */
	KUNIT_CASE(dm_test_process_dmub_set_config_sync_unknown_error),
	KUNIT_CASE(dm_test_process_dmub_set_config_sync_pending_notified),
	KUNIT_CASE_SLOW(dm_test_process_dmub_set_config_sync_timeout),
	/* abort_fused_io() */
	KUNIT_CASE(dm_test_abort_fused_io_no_dmub_srv),
	/* amdgpu_dm_execute_fused_io() */
	KUNIT_CASE(dm_test_execute_fused_io_reply_matches),
	KUNIT_CASE(dm_test_execute_fused_io_reply_mismatch_aborts),
	{}
};

static struct kunit_suite amdgpu_dm_dmub_test_suite = {
	.name = "amdgpu_dm_dmub",
	.test_cases = amdgpu_dm_dmub_tests,
};

static struct kunit_case amdgpu_dm_dmub_hw_access_tests[] = {
	/* amdgpu_dm_dmub_reg_read() and amdgpu_dm_dmub_reg_write() */
	KUNIT_CASE(dm_test_dmub_reg_write_then_read),
	/* dm_dmub_get_vbios_bounding_box() */
	KUNIT_CASE(dm_test_dmub_get_vbios_bounding_box_success),
	KUNIT_CASE(dm_test_dmub_get_vbios_bounding_box_alloc_fails),
	KUNIT_CASE(dm_test_dmub_get_vbios_bounding_box_addr_timeout),
	KUNIT_CASE(dm_test_dmub_get_vbios_bounding_box_copy_timeout),
	/* dm_init_microcode() */
	KUNIT_CASE(dm_test_init_microcode_fw_names),
	KUNIT_CASE(dm_test_init_microcode_request_fails),
	/* dm_dmub_sw_init() */
	KUNIT_CASE(dm_test_dmub_sw_init_asic_mapping),
	KUNIT_CASE(dm_test_dmub_sw_init_framebuffer_domain),
	KUNIT_CASE(dm_test_dmub_sw_init_success),
	KUNIT_CASE(dm_test_dmub_sw_init_bss_data),
	KUNIT_CASE(dm_test_dmub_sw_init_psp_load),
	{}
};

static struct kunit_suite amdgpu_dm_dmub_hw_access_test_suite = {
	.name = "amdgpu_dm_dmub_hw_access",
	.init = dm_test_dmub_hw_access_init,
	.exit = dm_test_dmub_hw_access_exit,
	.test_cases = amdgpu_dm_dmub_hw_access_tests,
};

kunit_test_suites(&amdgpu_dm_dmub_test_suite,
		  &amdgpu_dm_dmub_hw_access_test_suite);

MODULE_AUTHOR("AMD");
MODULE_DESCRIPTION("KUnit tests for amdgpu_dm_dmub");
MODULE_LICENSE("Dual MIT/GPL");
