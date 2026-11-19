// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * KUnit tests for amdgpu_dm_backlight.c
 *
 * Copyright 2026 Advanced Micro Devices, Inc.
 */

#include <kunit/test.h>
#include <linux/backlight.h>
#include <linux/pm_runtime.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_connector.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_managed.h>
#include <drm/drm_mode_config.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_property.h>

#include "dc.h"
#include "dc_dmub_srv.h"
#include "amdgpu.h"
#include "amdgpu_display.h"
#include "amdgpu_mode.h"
#include "amdgpu_dm.h"
#include "amdgpu_dm_backlight.h"
#include "amdgpu_dm_kunit_test_helpers.h"
#include "amd_shared.h"
#include "link_service.h"
#include "dc/inc/hw/panel_cntl.h"

struct dm_backlight_connector_fixture {
	struct amdgpu_device *adev;
	struct amdgpu_dm_connector *aconnector;
	struct dc_link *link;
};

static const struct drm_connector_funcs dm_backlight_test_connector_funcs = {
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static void setup_test_connector(struct kunit *test,
				 struct dm_backlight_connector_fixture *fixture,
				 int bl_idx, enum signal_type signal)
{
	fixture->adev = kunit_kzalloc(test, sizeof(*fixture->adev), GFP_KERNEL);
	fixture->aconnector = kunit_kzalloc(test, sizeof(*fixture->aconnector), GFP_KERNEL);
	fixture->link = kunit_kzalloc(test, sizeof(*fixture->link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture->adev);
	KUNIT_ASSERT_NOT_NULL(test, fixture->aconnector);
	KUNIT_ASSERT_NOT_NULL(test, fixture->link);

	fixture->aconnector->bl_idx = bl_idx;
	fixture->aconnector->dc_link = fixture->link;
	fixture->aconnector->base.dev = &fixture->adev->ddev;
	fixture->link->connector_signal = signal;
}

static void setup_test_dm_ddev(struct kunit *test, struct amdgpu_display_manager *dm)
{
	dm->ddev = dm_kunit_alloc_drm_with_connector_list(test);
}

/* Tests for dm_find_stream_with_link() */

/**
 * dm_test_find_stream_with_link_returns_match - Test matching stream lookup
 * @test: The KUnit test context
 */
static void dm_test_find_stream_with_link_returns_match(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *other_link = dm_kunit_alloc_link(test);
	struct dc_link *target_link = dm_kunit_alloc_link(test);
	struct dc_stream_state *stream;

	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 0, other_link);
	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 1, target_link);
	stream = dm_find_stream_with_link(dm, target_link);

	KUNIT_ASSERT_NOT_NULL(test, stream);
	KUNIT_EXPECT_PTR_EQ(test, stream->link, target_link);
}

/**
 * dm_test_find_stream_with_link_missing - Test missing stream lookup
 * @test: The KUnit test context
 */
static void dm_test_find_stream_with_link_missing(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *stream_link = dm_kunit_alloc_link(test);
	struct dc_link *missing_link = dm_kunit_alloc_link(test);

	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 0, stream_link);

	KUNIT_EXPECT_NULL(test, dm_find_stream_with_link(dm, missing_link));
}

/* Tests for amdgpu_dm_backlight_set_level() */

/**
 * dm_test_backlight_set_level_connector_off - Test connector-off cache path
 * @test: The KUnit test context
 *
 * If the matching connector has no encoder, set_level() must cache the
 * requested brightness and return before touching DC or backlight hardware.
 */
static void dm_test_backlight_set_level_connector_off(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct amdgpu_dm_connector *aconnector;

	setup_test_dm_ddev(test, dm);
	aconnector = kunit_kzalloc(test, sizeof(*aconnector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aconnector);
	INIT_LIST_HEAD(&aconnector->base.head);
	aconnector->bl_idx = 1;
	aconnector->base.encoder = NULL;
	list_add_tail(&aconnector->base.head, &dm->ddev->mode_config.connector_list);

	amdgpu_dm_backlight_set_level(dm, 1, 1234);

	KUNIT_EXPECT_EQ(test, dm->brightness[1], 1234U);
	KUNIT_EXPECT_EQ(test, dm->actual_brightness[1], 0U);
}

/**
 * dm_test_backlight_set_level_no_stream - Test no-stream early return
 * @test: The KUnit test context
 *
 * With no stream for the backlight link, set_level() records the requested
 * brightness and exits before calling the power-module programming path.
 */
static void dm_test_backlight_set_level_no_stream(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);

	setup_test_dm_ddev(test, dm);
	dm->backlight_caps[1].caps_valid = true;
	dm->backlight_caps[1].min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	dm->backlight_caps[1].max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	dm->backlight_link[1] = link;

	amdgpu_dm_backlight_set_level(dm, 1, 2000);

	KUNIT_EXPECT_EQ(test, dm->brightness[1], 2000U);
	KUNIT_EXPECT_EQ(test, dm->actual_brightness[1], 0U);
}

/**
 * dm_test_backlight_set_level_aux_programs_power_module - Test AUX programming path
 * @test: The KUnit test context
 *
 * With a matching stream present, set_level() walks into the DC programming
 * path. A NULL power_module makes mod_power_set_brightness() a safe
 * early-false, and ips_support disabled leaves idle optimizations untouched.
 * A non-matching connector exercises the connector-list skip.
 */
static void dm_test_backlight_set_level_aux_programs_power_module(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct amdgpu_dm_connector *other;

	setup_test_dm_ddev(test, dm);
	mutex_init(&dm->dc_lock);
	dm->power_module = NULL;

	/* Non-matching connector exercises the bl_idx skip (continue). */
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	INIT_LIST_HEAD(&other->base.head);
	other->bl_idx = 0;
	list_add_tail(&other->base.head, &dm->ddev->mode_config.connector_list);

	dm->backlight_caps[1].caps_valid = true;
	dm->backlight_caps[1].aux_support = true;
	dm->backlight_caps[1].brightness_mask = 0x3;
	dm->backlight_caps[1].aux_min_input_signal = 1;
	dm->backlight_caps[1].aux_max_input_signal = 512;
	dm->backlight_caps[1].min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	dm->backlight_caps[1].max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	dm->backlight_link[1] = link;
	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 0, link);

	amdgpu_dm_backlight_set_level(dm, 1, 2000);

	/* power_module is NULL so programming fails; actual stays unchanged. */
	KUNIT_EXPECT_EQ(test, dm->brightness[1], 2000U);
	KUNIT_EXPECT_EQ(test, dm->actual_brightness[1], 0U);
}

/**
 * dm_test_backlight_set_level_pwm_programs_power_module - Test PWM programming path
 * @test: The KUnit test context
 *
 * With aux_support cleared, set_level() passes the PWM range to
 * mod_power_set_brightness() as a percentage. A NULL power_module keeps the
 * call a safe early-false.
 */
static void dm_test_backlight_set_level_pwm_programs_power_module(struct kunit *test)
{
	static const u32 cases[] = { 0, 2000, 38550, 65535 };
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	int i;

	setup_test_dm_ddev(test, dm);
	mutex_init(&dm->dc_lock);
	dm->power_module = NULL;

	dm->backlight_caps[1].caps_valid = true;
	dm->backlight_caps[1].aux_support = false;
	dm->backlight_caps[1].min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	dm->backlight_caps[1].max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	dm->backlight_link[1] = link;
	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 0, link);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		amdgpu_dm_backlight_set_level(dm, 1, cases[i]);
		KUNIT_EXPECT_EQ_MSG(test, dm->brightness[1], cases[i], "case %d", i);
	}

	KUNIT_EXPECT_EQ(test, dm->actual_brightness[1], 0U);
}

/**
 * dm_test_backlight_set_level_reallows_idle - Test idle-optimization toggle path
 * @test: The KUnit test context
 *
 * When ips_support is set and dmub idle is allowed, set_level() disables idle
 * optimizations around the programming call and re-enables them afterwards.
 * disable_idle_power_optimizations keeps dc_allow_idle_optimizations() a safe
 * early return, and ctx->logger is wired because DC_LOG_* dereferences it.
 */
static void dm_test_backlight_set_level_reallows_idle(struct kunit *test)
{
	struct amdgpu_device *adev = dm_kunit_alloc_adev(test);
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct dc_dmub_srv *dmub_srv;
	struct dal_logger *logger;
	struct dc_context *ctx;

	setup_test_dm_ddev(test, dm);
	mutex_init(&dm->dc_lock);
	dm->power_module = NULL;

	/* dm_kunit_alloc_dm() leaves dc->ctx NULL; the idle path dereferences it. */
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dm->dc->ctx = ctx;

	logger = kunit_kzalloc(test, sizeof(*logger), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, logger);
	logger->dev = &adev->ddev;
	dm->dc->ctx->logger = logger;

	dmub_srv = kunit_kzalloc(test, sizeof(*dmub_srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dmub_srv);
	dmub_srv->idle_allowed = true;
	dm->dc->ctx->dmub_srv = dmub_srv;
	dm->dc->caps.ips_support = true;
	/* Keep dc_allow_idle_optimizations() a safe early return. */
	dm->dc->debug.disable_idle_power_optimizations = true;

	dm->backlight_caps[1].caps_valid = true;
	dm->backlight_caps[1].aux_support = true;
	dm->backlight_caps[1].aux_min_input_signal = 1;
	dm->backlight_caps[1].aux_max_input_signal = 512;
	dm->backlight_caps[1].min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	dm->backlight_caps[1].max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	dm->backlight_link[1] = link;
	dm_kunit_add_stream_to_state(test, dm->dc->current_state, 0, link);

	amdgpu_dm_backlight_set_level(dm, 1, 2000);

	KUNIT_EXPECT_EQ(test, dm->brightness[1], 2000U);
}

/**
 * dm_test_backlight_update_status_no_stream - Test update_status wrapper
 * @test: The KUnit test context
 */
static void dm_test_backlight_update_status_no_stream(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct backlight_device *bd;

	setup_test_dm_ddev(test, dm);
	bd = kunit_kzalloc(test, sizeof(*bd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bd);
	dev_set_drvdata(&bd->dev, dm);
	bd->props.brightness = 3456;
	dm->num_of_edps = 2;
	dm->backlight_dev[1] = bd;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_update_status(bd), 0);
	KUNIT_EXPECT_EQ(test, dm->brightness[1], 3456U);
}

static void setup_test_link_service(struct kunit *test, struct dc_link *link)
{
	struct link_service *link_srv;
	struct dc_context *ctx;
	struct dc *dc;

	dc = kunit_kzalloc(test, sizeof(*dc), GFP_KERNEL);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	link_srv = kunit_kzalloc(test, sizeof(*link_srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dc);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	KUNIT_ASSERT_NOT_NULL(test, link_srv);

	dc->ctx = ctx;
	dc->link_srv = link_srv;
	ctx->dc = dc;
	link->dc = dc;
	link->ctx = ctx;
}

static int dm_test_get_backlight_level_mid(const struct dc_link *link)
{
	return (0x101 * AMDGPU_DM_DEFAULT_MIN_BACKLIGHT) + 1000;
}

static int dm_test_get_backlight_level_error(const struct dc_link *link)
{
	return DC_ERROR_UNEXPECTED;
}

static void dm_test_unregister_backlight_device(void *data)
{
	backlight_device_unregister(data);
}

static bool dm_test_get_backlight_level_nits(struct dc_link *link,
					     uint32_t *avg,
					     uint32_t *peak)
{
	*avg = 250000;
	*peak = 300000;

	return true;
}

static bool dm_test_get_backlight_level_nits_fail(struct dc_link *link,
						  uint32_t *avg,
						  uint32_t *peak)
{
	return false;
}

/* Tests for amdgpu_dm_backlight_get_level()/get_brightness() */

/**
 * dm_test_backlight_get_level_pwm_no_power_module - Test PWM readback fallback
 * @test: The KUnit test context
 *
 * PWM readback goes through the power module's LUT. Without a power module
 * for the link, get_level() must return the cached brightness.
 */
static void dm_test_backlight_get_level_pwm_no_power_module(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level = dm_test_get_backlight_level_mid;
	dm->power_module = NULL;
	dm->brightness[0] = 1234;
	dm->backlight_link[0] = link;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_level(dm, 0), 1234U);
}

/**
 * dm_test_backlight_get_level_pwm_error - Test PWM readback fallback
 * @test: The KUnit test context
 */
static void dm_test_backlight_get_level_pwm_error(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level = dm_test_get_backlight_level_error;
	dm->brightness[0] = 4321;
	dm->backlight_link[0] = link;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_level(dm, 0), 4321U);
}

/**
 * dm_test_backlight_get_level_aux_success - Test AUX brightness readback
 * @test: The KUnit test context
 */
static void dm_test_backlight_get_level_aux_success(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level_nits = dm_test_get_backlight_level_nits;
	link->backlight_control_type = BACKLIGHT_CONTROL_AMD_AUX;
	link->dpcd_sink_ext_caps.bits.oled = 1;
	dm->backlight_link[0] = link;
	caps->caps_valid = true;
	caps->aux_support = true;
	caps->aux_min_input_signal = 1;
	caps->aux_max_input_signal = 512;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_level(dm, 0),
			 convert_brightness_to_user(caps, 250000));
}

/**
 * dm_test_backlight_get_level_amd_aux_lcd_reads_pwm - Test forced AMD AUX LCD readback
 * @test: The KUnit test context
 *
 * amdgpu.backlight=1 forces AMD AUX on an LCD, which the power module still
 * drives through PWM in SDR. get_level() must read PWM back, not the AUX nits
 * nobody wrote, so without a power module it returns the cached brightness.
 */
static void dm_test_backlight_get_level_amd_aux_lcd_reads_pwm(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level = dm_test_get_backlight_level_mid;
	link->dc->link_srv->edp_get_backlight_level_nits = dm_test_get_backlight_level_nits;
	link->backlight_control_type = BACKLIGHT_CONTROL_AMD_AUX;
	dm->power_module = NULL;
	dm->brightness[0] = 1234;
	dm->backlight_link[0] = link;
	caps->caps_valid = true;
	caps->aux_support = true;
	caps->aux_min_input_signal = 1;
	caps->aux_max_input_signal = 512;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_level(dm, 0), 1234U);
}

/**
 * dm_test_backlight_get_level_aux_error - Test AUX readback fallback
 * @test: The KUnit test context
 */
static void dm_test_backlight_get_level_aux_error(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level_nits = dm_test_get_backlight_level_nits_fail;
	link->backlight_control_type = BACKLIGHT_CONTROL_AMD_AUX;
	link->dpcd_sink_ext_caps.bits.oled = 1;
	dm->brightness[0] = 6789;
	dm->backlight_link[0] = link;
	caps->caps_valid = true;
	caps->aux_support = true;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_level(dm, 0), 6789U);
}

/**
 * dm_test_backlight_get_brightness_uses_device_index - Test get_brightness wrapper
 * @test: The KUnit test context
 */
static void dm_test_backlight_get_brightness_uses_device_index(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct backlight_device *bd;

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level = dm_test_get_backlight_level_error;
	bd = kunit_kzalloc(test, sizeof(*bd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bd);
	dev_set_drvdata(&bd->dev, dm);
	dm->num_of_edps = 2;
	dm->backlight_dev[1] = bd;
	dm->brightness[1] = 2468;
	dm->backlight_link[1] = link;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_brightness(bd), 2468);
}

/* Tests for amdgpu_dm_register_backlight_device() */

/**
 * dm_test_register_backlight_device_negative_index - Test invalid index no-op
 * @test: The KUnit test context
 */
static void dm_test_register_backlight_device_negative_index(struct kunit *test)
{
	struct amdgpu_device *adev = dm_kunit_alloc_adev(test);
	struct amdgpu_dm_connector *aconnector;

	aconnector = dm_kunit_alloc_connector(test, adev, NULL);
	aconnector->bl_idx = -1;

	amdgpu_dm_register_backlight_device(aconnector);
	KUNIT_EXPECT_NULL(test, adev->dm.backlight_dev[0]);
}

/**
 * dm_test_register_backlight_device_success - Test native backlight registration
 * @test: The KUnit test context
 *
 * A native backlight device must be registered with the calculated
 * properties, and its initial readback must retain the initial brightness.
 */
static void dm_test_register_backlight_device_success(struct kunit *test)
{
	struct amdgpu_device *adev = dm_kunit_alloc_adev(test);
	struct amdgpu_dm_connector *aconnector;
	struct amdgpu_dm_backlight_caps *caps;
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct drm_minor *primary;
	unsigned int max;

	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level = dm_test_get_backlight_level_error;
	primary = kunit_kzalloc(test, sizeof(*primary), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, primary);
	adev->ddev.primary = primary;
	adev->dm.backlight_link[0] = link;

	aconnector = dm_kunit_alloc_connector(test, adev, link);
	aconnector->bl_idx = 0;
	aconnector->base.kdev = adev->ddev.dev;
	caps = &adev->dm.backlight_caps[0];
	caps->min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps->max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	caps->ac_level = 50;
	caps->dc_level = 25;
	max = 0x101 * AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	amdgpu_dm_register_backlight_device(aconnector);

	KUNIT_ASSERT_NOT_NULL(test, adev->dm.backlight_dev[0]);
	KUNIT_EXPECT_EQ(test, adev->dm.backlight_dev[0]->props.max_brightness, max);
	KUNIT_EXPECT_EQ(test, adev->dm.backlight_dev[0]->props.brightness,
			DIV_ROUND_CLOSEST(max * caps->ac_level, 100));
	KUNIT_EXPECT_EQ(test, adev->dm.brightness[0],
			adev->dm.backlight_dev[0]->props.brightness);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
			dm_test_unregister_backlight_device,
			adev->dm.backlight_dev[0]), 0);
}

/**
 * dm_test_register_backlight_device_custom_curve_readback - Test curve + readback
 * @test: The KUnit test context
 *
 * Custom curve data points select the non-linear backlight scale, and a
 * hardware readback that differs from the initial brightness must update both
 * the requested and the actual brightness.
 */
static void dm_test_register_backlight_device_custom_curve_readback(struct kunit *test)
{
	struct amdgpu_device *adev = dm_kunit_alloc_adev(test);
	uint saved_mask = amdgpu_dm_get_dc_debug_mask();
	struct amdgpu_dm_connector *aconnector;
	struct amdgpu_dm_backlight_caps *caps;
	struct dc_link *link = dm_kunit_alloc_link(test);
	struct backlight_device *bd;
	struct drm_minor *primary;
	int ret;

	amdgpu_dm_set_dc_debug_mask(saved_mask & ~DC_DISABLE_CUSTOM_BRIGHTNESS_CURVE);
	setup_test_link_service(test, link);
	link->dc->link_srv->edp_get_backlight_level_nits = dm_test_get_backlight_level_nits;
	link->backlight_control_type = BACKLIGHT_CONTROL_AMD_AUX;
	link->dpcd_sink_ext_caps.bits.oled = 1;
	primary = kunit_kzalloc(test, sizeof(*primary), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, primary);
	adev->ddev.primary = primary;
	adev->dm.backlight_link[0] = link;

	aconnector = dm_kunit_alloc_connector(test, adev, link);
	aconnector->bl_idx = 0;
	aconnector->base.kdev = adev->ddev.dev;
	caps = &adev->dm.backlight_caps[0];
	caps->aux_support = true;
	caps->aux_min_input_signal = 1;
	caps->aux_max_input_signal = 512;
	caps->min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps->max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	caps->data_points = 1;

	amdgpu_dm_register_backlight_device(aconnector);
	amdgpu_dm_set_dc_debug_mask(saved_mask);

	bd = adev->dm.backlight_dev[0];
	KUNIT_ASSERT_NOT_NULL(test, bd);
	ret = kunit_add_action_or_reset(test, dm_test_unregister_backlight_device, bd);
	KUNIT_ASSERT_EQ(test, ret, 0);

	KUNIT_EXPECT_EQ(test, bd->props.scale, BACKLIGHT_SCALE_NON_LINEAR);
	KUNIT_EXPECT_NE(test, adev->dm.brightness[0], (u32)bd->props.brightness);
	KUNIT_EXPECT_EQ(test, adev->dm.actual_brightness[0], adev->dm.brightness[0]);
}

static struct drm_connector *setup_panel_power_savings_connector(struct kunit *test,
							 struct device **device_out,
							 struct dm_connector_state **state_out)
{
	struct dm_connector_state *state;
	struct drm_connector *connector;
	struct amdgpu_device *adev;
	struct device *device;
	int ret;

	adev = dm_kunit_alloc_adev(test);
	ret = drmm_mode_config_init(&adev->ddev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	device = kunit_kzalloc(test, sizeof(*device), GFP_KERNEL);
	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, device);
	KUNIT_ASSERT_NOT_NULL(test, state);

	connector->dev = &adev->ddev;
	connector->state = &state->base;
	dev_set_drvdata(device, connector);
	*device_out = device;
	*state_out = state;

	return connector;
}

static const struct drm_connector_funcs dm_test_pps_connector_funcs = {
	.atomic_duplicate_state = amdgpu_dm_connector_atomic_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static int dm_test_pps_get_modes(struct drm_connector *connector)
{
	return 0;
}

/* update_connector_routing() dereferences the helper funcs unconditionally */
static const struct drm_connector_helper_funcs dm_test_pps_connector_helper_funcs = {
	.get_modes = dm_test_pps_get_modes,
};

static int dm_test_pps_crtc_atomic_check_fail(struct drm_crtc *crtc,
					      struct drm_atomic_commit *state)
{
	return -ENOSPC;
}

static const struct drm_crtc_helper_funcs dm_test_pps_crtc_helper_funcs_fail = {
	.atomic_check = dm_test_pps_crtc_atomic_check_fail,
};

/* The generic helpers accept a commit that allows a modeset it doesn't need */
static int dm_test_pps_crtc_atomic_check_no_modeset(struct drm_crtc *crtc,
						    struct drm_atomic_commit *state)
{
	return state->allow_modeset ? -EINVAL : 0;
}

static const struct drm_crtc_helper_funcs dm_test_pps_crtc_helper_funcs_no_modeset = {
	.atomic_check = dm_test_pps_crtc_atomic_check_no_modeset,
};

/*
 * Build a primary plane, a CRTC, an encoder and an eDP connector that the
 * store can commit to. With @bound, the connector's current state is routed
 * to the CRTC, which is enabled and has @active as its active state. The KUnit
 * device uses the generic atomic helpers, so a commit runs
 * drm_atomic_helper_check() and drm_atomic_helper_commit() rather than the DM
 * implementations. A NULL @crtc_helper_funcs gives the KUnit helper's defaults
 */
static struct drm_connector *
setup_panel_power_savings_pipe(struct kunit *test, struct device **device_out,
			       bool bound, bool active,
			       const struct drm_crtc_helper_funcs *crtc_helper_funcs)
{
	struct amdgpu_dm_connector *aconnector;
	struct drm_display_mode *mode;
	struct drm_crtc_state *crtc_state;
	struct drm_connector *connector;
	struct drm_encoder *encoder;
	struct amdgpu_device *adev;
	struct drm_plane *primary;
	struct drm_crtc *crtc;
	struct device *device;

	adev = dm_kunit_alloc_adev(test);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_active(adev->ddev.dev), 0);
	KUNIT_ASSERT_EQ(test, devm_pm_runtime_enable(adev->ddev.dev), 0);

	primary = drm_kunit_helper_create_primary_plane(test, &adev->ddev, NULL,
							NULL, NULL, 0, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, primary);
	crtc = drm_kunit_helper_create_crtc(test, &adev->ddev, primary, NULL,
					    NULL, crtc_helper_funcs);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc);

	encoder = drmm_kzalloc(&adev->ddev, sizeof(*encoder), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, encoder);
	KUNIT_ASSERT_EQ(test, drmm_encoder_init(&adev->ddev, encoder, NULL,
						DRM_MODE_ENCODER_TMDS, NULL), 0);
	encoder->possible_crtcs = drm_crtc_mask(crtc);

	aconnector = drmm_kzalloc(&adev->ddev, sizeof(*aconnector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aconnector);
	connector = &aconnector->base;
	KUNIT_ASSERT_EQ(test, drmm_connector_init(&adev->ddev, connector,
						  &dm_test_pps_connector_funcs,
						  DRM_MODE_CONNECTOR_eDP, NULL), 0);
	drm_connector_helper_add(connector, &dm_test_pps_connector_helper_funcs);
	KUNIT_ASSERT_EQ(test, drm_connector_attach_encoder(connector, encoder), 0);

	drm_mode_config_reset(&adev->ddev);
	KUNIT_ASSERT_NOT_NULL(test, connector->state);

	if (bound) {
		/* A connector state bound to a CRTC holds a connector reference */
		connector->state->crtc = crtc;
		drm_connector_get(connector);
		connector->state->best_encoder = encoder;
		crtc_state = crtc->state;
		crtc_state->connector_mask = drm_connector_mask(connector);
		crtc_state->encoder_mask = drm_encoder_mask(encoder);
		crtc_state->enable = true;
		crtc_state->active = active;
		mode = drm_kunit_display_mode_from_cea_vic(test, &adev->ddev, 1);
		KUNIT_ASSERT_NOT_NULL(test, mode);
		KUNIT_ASSERT_EQ(test, drm_atomic_set_mode_for_crtc(crtc_state, mode), 0);
	}

	device = kunit_kzalloc(test, sizeof(*device), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, device);
	dev_set_drvdata(device, connector);
	*device_out = device;

	return connector;
}

static void dm_test_pps_expect_no_pm_reference(struct kunit *test,
					       struct drm_connector *connector)
{
#ifdef CONFIG_PM
	KUNIT_EXPECT_EQ(test, atomic_read(&connector->dev->dev->power.usage_count), 0);
#endif
}

static void dm_test_pps_runtime_suspend(struct kunit *test,
					struct drm_connector *connector)
{
#ifdef CONFIG_PM
	struct device *dev = connector->dev->dev;

	pm_runtime_disable(dev);
	KUNIT_ASSERT_EQ(test, pm_runtime_set_suspended(dev), 0);
	pm_runtime_enable(dev);
#endif
}

static void dm_test_pps_expect_still_suspended(struct kunit *test,
					       struct drm_connector *connector)
{
#ifdef CONFIG_PM
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(connector->dev->dev));
#endif
	dm_test_pps_expect_no_pm_reference(test, connector);
}

static void dm_test_free_sysfs_buf(void *data)
{
	free_page((unsigned long)data);
}

static char *dm_test_alloc_sysfs_buf(struct kunit *test)
{
	char *buf;

	buf = (char *)get_zeroed_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dm_test_free_sysfs_buf, buf), 0);

	return buf;
}

/* Tests for panel_power_savings_show()/panel_power_savings_store() */

/**
 * dm_test_panel_power_savings_show_maps_disable_to_zero - Test show output
 * @test: The KUnit test context
 */
static void dm_test_panel_power_savings_show_maps_disable_to_zero(struct kunit *test)
{
	struct dm_connector_state *state;
	struct device *device;
	char *buf;

	setup_panel_power_savings_connector(test, &device, &state);
	buf = dm_test_alloc_sysfs_buf(test);
	state->abm_level = ABM_LEVEL_IMMEDIATE_DISABLE;

	KUNIT_EXPECT_EQ(test, panel_power_savings_show(device, NULL, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "0\n");
}

/**
 * dm_test_panel_power_savings_show_reports_level - Test show output for active level
 * @test: The KUnit test context
 *
 * When abm_level is not the immediate-disable sentinel, show() reports the
 * raw level value.
 */
static void dm_test_panel_power_savings_show_reports_level(struct kunit *test)
{
	struct dm_connector_state *state;
	struct device *device;
	char *buf;

	setup_panel_power_savings_connector(test, &device, &state);
	buf = dm_test_alloc_sysfs_buf(test);
	state->abm_level = 3;

	KUNIT_EXPECT_EQ(test, panel_power_savings_show(device, NULL, buf), 2);
	KUNIT_EXPECT_STREQ(test, buf, "3\n");
}

/**
 * dm_test_panel_power_savings_store_sets_disable - Test zero maps to disable
 * @test: The KUnit test context
 *
 * With no CRTC on the connector, the store commits a connector state that
 * carries the disable sentinel
 */
static void dm_test_panel_power_savings_store_sets_disable(struct kunit *test)
{
	struct drm_connector_state *old_state;
	struct drm_connector *connector;
	struct device *device;
	size_t count = strlen("0");

	connector = setup_panel_power_savings_pipe(test, &device, false, false, NULL);
	to_dm_connector_state(connector->state)->abm_level = 2;
	old_state = connector->state;

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, "0", count),
			 (ssize_t)count);
	KUNIT_EXPECT_PTR_NE(test, connector->state, old_state);
	KUNIT_EXPECT_EQ(test, to_dm_connector_state(connector->state)->abm_level,
			ABM_LEVEL_IMMEDIATE_DISABLE);
}

/**
 * dm_test_panel_power_savings_store_forbidden - Test forbidden update
 * @test: The KUnit test context
 *
 * Once the DRM master owns the level, the store fails without committing and
 * without waking the runtime-suspended GPU
 */
static void dm_test_panel_power_savings_store_forbidden(struct kunit *test)
{
	struct dm_connector_state *dm_state;
	struct drm_connector *connector;
	struct device *device;

	connector = setup_panel_power_savings_pipe(test, &device, false, false, NULL);
	dm_state = to_dm_connector_state(connector->state);
	dm_state->abm_sysfs_forbidden = true;
	dm_state->abm_level = 2;
	dm_test_pps_runtime_suspend(test, connector);

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, "1", 1), -EBUSY);
	KUNIT_EXPECT_PTR_EQ(test, connector->state, &dm_state->base);
	KUNIT_EXPECT_EQ(test, dm_state->abm_level, 2);
	dm_test_pps_expect_still_suspended(test, connector);
}

/**
 * dm_test_panel_power_savings_store_rejects_invalid_text - Test parse failure
 * @test: The KUnit test context
 */
static void dm_test_panel_power_savings_store_rejects_invalid_text(struct kunit *test)
{
	struct drm_connector *connector;
	struct drm_device *drm;
	struct device *device;

	connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	drm = kunit_kzalloc(test, sizeof(*drm), GFP_KERNEL);
	device = kunit_kzalloc(test, sizeof(*device), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, drm);
	KUNIT_ASSERT_NOT_NULL(test, device);

	connector->dev = drm;
	dev_set_drvdata(device, connector);

	KUNIT_EXPECT_LT(test, panel_power_savings_store(device, NULL, "bad", 3), 0);
}

/**
 * dm_test_panel_power_savings_store_rejects_out_of_range - Test range failure
 * @test: The KUnit test context
 */
static void dm_test_panel_power_savings_store_rejects_out_of_range(struct kunit *test)
{
	struct drm_connector *connector;
	struct drm_device *drm;
	struct device *device;

	connector = kunit_kzalloc(test, sizeof(*connector), GFP_KERNEL);
	drm = kunit_kzalloc(test, sizeof(*drm), GFP_KERNEL);
	device = kunit_kzalloc(test, sizeof(*device), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, connector);
	KUNIT_ASSERT_NOT_NULL(test, drm);
	KUNIT_ASSERT_NOT_NULL(test, device);

	connector->dev = drm;
	dev_set_drvdata(device, connector);

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, "5", 1), -EINVAL);
}

struct dm_pps_store_crtc_param {
	const char *name;
	bool active;
	const char *buf;
	int level;
};

static const struct dm_pps_store_crtc_param dm_pps_store_crtc_params[] = {
	{ "inactive", false, "3", 3 },
	{ "active", true, "2", 2 },
};

KUNIT_ARRAY_PARAM_DESC(dm_pps_store_crtc, dm_pps_store_crtc_params, name);

/**
 * dm_test_panel_power_savings_store_crtc - Test store with the CRTC on or off
 * @test: The KUnit test context
 *
 * With the connector's CRTC enabled, active or not, the store commits a
 * connector state that carries the level, without allowing a modeset, and
 * drops its runtime PM reference
 */
static void dm_test_panel_power_savings_store_crtc(struct kunit *test)
{
	const struct dm_pps_store_crtc_param *param = test->param_value;
	struct drm_connector_state *old_state;
	struct drm_connector *connector;
	struct device *device;

	connector = setup_panel_power_savings_pipe(test, &device, true, param->active,
						   &dm_test_pps_crtc_helper_funcs_no_modeset);
	old_state = connector->state;

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, param->buf, 1), 1);
	KUNIT_EXPECT_PTR_NE(test, connector->state, old_state);
	KUNIT_EXPECT_EQ(test, to_dm_connector_state(connector->state)->abm_level,
			param->level);
	KUNIT_EXPECT_FALSE(test, drm_atomic_crtc_needs_modeset(connector->state->crtc->state));
	dm_test_pps_expect_no_pm_reference(test, connector);
}

/**
 * dm_test_panel_power_savings_store_commit_fails - Test store when the commit fails
 * @test: The KUnit test context
 *
 * When atomic check rejects the commit, the write returns the error, the
 * current connector state keeps the old level and the runtime PM reference is
 * dropped
 */
static void dm_test_panel_power_savings_store_commit_fails(struct kunit *test)
{
	struct drm_connector_state *old_state;
	struct drm_connector *connector;
	struct device *device;

	connector = setup_panel_power_savings_pipe(test, &device, true, true,
						   &dm_test_pps_crtc_helper_funcs_fail);
	to_dm_connector_state(connector->state)->abm_level = 1;
	old_state = connector->state;

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, "4", 1), -ENOSPC);
	KUNIT_EXPECT_PTR_EQ(test, connector->state, old_state);
	KUNIT_EXPECT_EQ(test, to_dm_connector_state(connector->state)->abm_level, 1);
	dm_test_pps_expect_no_pm_reference(test, connector);
}

/**
 * dm_test_panel_power_savings_store_same_level - Test store of the current level
 * @test: The KUnit test context
 *
 * Writing the level the connector already has succeeds without a commit, so
 * the connector keeps its state even though atomic check would fail, and the
 * runtime-suspended GPU stays suspended
 */
static void dm_test_panel_power_savings_store_same_level(struct kunit *test)
{
	struct drm_connector_state *old_state;
	struct drm_connector *connector;
	struct device *device;

	connector = setup_panel_power_savings_pipe(test, &device, true, true,
						   &dm_test_pps_crtc_helper_funcs_fail);
	to_dm_connector_state(connector->state)->abm_level = 2;
	old_state = connector->state;
	dm_test_pps_runtime_suspend(test, connector);

	KUNIT_EXPECT_EQ(test, panel_power_savings_store(device, NULL, "2", 1), 1);
	KUNIT_EXPECT_PTR_EQ(test, connector->state, old_state);
	KUNIT_EXPECT_EQ(test, to_dm_connector_state(connector->state)->abm_level, 2);
	dm_test_pps_expect_still_suspended(test, connector);
}

/* Tests for amdgpu_dm_backlight_get_device_index() */

/**
 * dm_test_backlight_device_index_matches_second - Test matching second backlight device
 * @test: The KUnit test context
 */
static void dm_test_backlight_device_index_matches_second(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct backlight_device *bd0;
	struct backlight_device *bd1;

	bd0 = kunit_kzalloc(test, sizeof(*bd0), GFP_KERNEL);
	bd1 = kunit_kzalloc(test, sizeof(*bd1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bd0);
	KUNIT_ASSERT_NOT_NULL(test, bd1);

	dm->num_of_edps = 2;
	dm->backlight_dev[0] = bd0;
	dm->backlight_dev[1] = bd1;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_device_index(dm, bd1), 1);
}

/**
 * dm_test_backlight_device_index_missing_fallback - Test missing backlight device fallback
 * @test: The KUnit test context
 */
static void dm_test_backlight_device_index_missing_fallback(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct backlight_device *known_bd;
	struct backlight_device *unknown_bd;

	known_bd = kunit_kzalloc(test, sizeof(*known_bd), GFP_KERNEL);
	unknown_bd = kunit_kzalloc(test, sizeof(*unknown_bd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, known_bd);
	KUNIT_ASSERT_NOT_NULL(test, unknown_bd);

	dm->num_of_edps = 1;
	dm->backlight_dev[0] = known_bd;

	KUNIT_EXPECT_EQ(test, amdgpu_dm_backlight_get_device_index(dm, unknown_bd), 0);
}

/* Tests for amdgpu_dm_update_backlight_caps() */

/**
 * dm_test_backlight_caps_valid_short_circuit - Test Backlight caps valid short circuit
 * @test: The KUnit test context
 */
static void dm_test_backlight_caps_valid_short_circuit(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	caps->caps_valid = true;
	caps->aux_support = false;
	caps->min_input_signal = 42;
	caps->max_input_signal = 199;

	amdgpu_dm_update_backlight_caps(dm, 0);

	KUNIT_EXPECT_TRUE(test, caps->caps_valid);
	KUNIT_EXPECT_EQ(test, caps->min_input_signal, 42);
	KUNIT_EXPECT_EQ(test, caps->max_input_signal, 199);
}

/**
 * dm_test_backlight_caps_aux_support_noop - Test Backlight caps aux support noop
 * @test: The KUnit test context
 */
static void dm_test_backlight_caps_aux_support_noop(struct kunit *test)
{
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	if (IS_ENABLED(CONFIG_ACPI))
		kunit_skip(test, "caps are queried from ACPI firmware in this build");

	caps->caps_valid = false;
	caps->aux_support = true;
	caps->min_input_signal = 11;
	caps->max_input_signal = 222;

	amdgpu_dm_update_backlight_caps(dm, 0);

	KUNIT_EXPECT_FALSE(test, caps->caps_valid);
	KUNIT_EXPECT_EQ(test, caps->min_input_signal, 11);
	KUNIT_EXPECT_EQ(test, caps->max_input_signal, 222);
}

/* Tests for amdgpu_dm_validate_backlight_caps() */

struct dm_validate_caps_param {
	const char *name;
	int min_input_signal;
	int max_input_signal;
	bool caps_valid;
};

static const struct dm_validate_caps_param dm_validate_caps_params[] = {
	{ "sane", AMDGPU_DM_DEFAULT_MIN_BACKLIGHT, AMDGPU_DM_DEFAULT_MAX_BACKLIGHT, true },
	{ "max_too_large", AMDGPU_DM_DEFAULT_MIN_BACKLIGHT,
	  AMDGPU_DM_DEFAULT_MAX_BACKLIGHT + 1, false },
	{ "negative_min", -1, AMDGPU_DM_DEFAULT_MAX_BACKLIGHT, false },
	{ "narrow_spread", 100, 100 + AMDGPU_DM_MIN_SPREAD - 1, false },
};

KUNIT_ARRAY_PARAM_DESC(dm_validate_caps, dm_validate_caps_params, name);

/**
 * dm_test_validate_backlight_caps - Test the firmware caps sanity check
 * @test: The KUnit test context
 *
 * Caps above the 8-bit range, with a negative min or with a spread narrower
 * than AMDGPU_DM_MIN_SPREAD must be rejected.
 */
static void dm_test_validate_backlight_caps(struct kunit *test)
{
	const struct dm_validate_caps_param *param = test->param_value;
	struct amdgpu_display_manager *dm = dm_kunit_alloc_dm(test);
	struct amdgpu_dm_backlight_caps *caps = &dm->backlight_caps[0];

	dm->adev = dm_kunit_alloc_adev(test);
	caps->caps_valid = true;
	caps->min_input_signal = param->min_input_signal;
	caps->max_input_signal = param->max_input_signal;

	amdgpu_dm_validate_backlight_caps(dm, 0);

	KUNIT_EXPECT_EQ(test, caps->caps_valid, param->caps_valid);
}

/* Tests for get_brightness_range() */

/**
 * dm_test_brightness_range_null_caps - Test Brightness range null caps
 * @test: The KUnit test context
 */
static void dm_test_brightness_range_null_caps(struct kunit *test)
{
	unsigned int min = 99, max = 99;

	KUNIT_EXPECT_EQ(test, get_brightness_range(NULL, &min, &max), 0);
	/* min/max should remain untouched */
	KUNIT_EXPECT_EQ(test, min, 99U);
	KUNIT_EXPECT_EQ(test, max, 99U);
}

/**
 * dm_test_brightness_range_pwm - Test Brightness range pwm
 * @test: The KUnit test context
 */
static void dm_test_brightness_range_pwm(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	KUNIT_EXPECT_EQ(test, get_brightness_range(&caps, &min, &max), 1);
	/* 0x101 * AMDGPU_DM_DEFAULT_MIN_BACKLIGHT, 0x101 * AMDGPU_DM_DEFAULT_MAX_BACKLIGHT */
	KUNIT_EXPECT_EQ(test, min, 0x101U * AMDGPU_DM_DEFAULT_MIN_BACKLIGHT);
	KUNIT_EXPECT_EQ(test, max, 0x101U * AMDGPU_DM_DEFAULT_MAX_BACKLIGHT);
}

/**
 * dm_test_brightness_range_aux - Test Brightness range aux
 * @test: The KUnit test context
 */
static void dm_test_brightness_range_aux(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.aux_support = true;
	caps.aux_min_input_signal = 1;
	caps.aux_max_input_signal = 512;

	KUNIT_EXPECT_EQ(test, get_brightness_range(&caps, &min, &max), 1);
	/* millinits: 1000 * value */
	KUNIT_EXPECT_EQ(test, min, 1000U);
	KUNIT_EXPECT_EQ(test, max, 512000U);
}

/* Tests for convert_brightness_to_user() */

/**
 * dm_test_brightness_to_user_null_caps - Test Brightness to user null caps
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_null_caps(struct kunit *test)
{
	/*
	 * With NULL caps, get_brightness_range fails → passthrough.
	 * We simulate this by passing a zeroed caps struct where
	 * max_input_signal=0 makes max=0 and the function hits
	 * get_brightness_range returning 0 since caps is NULL.
	 */
	KUNIT_EXPECT_EQ(test, convert_brightness_to_user(NULL, 42), 42U);
}

/**
 * dm_test_brightness_to_user_below_min - Test Brightness to user below min
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_below_min(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	/* brightness < min (0x101*AMDGPU_DM_DEFAULT_MIN_BACKLIGHT), should return 0 */
	KUNIT_EXPECT_EQ(test, convert_brightness_to_user(&caps, 100), 0U);
}

/**
 * dm_test_brightness_to_user_at_max - Test Brightness to user at max
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_at_max(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	get_brightness_range(&caps, &min, &max);

	/* At max → should return max */
	KUNIT_EXPECT_EQ(test, convert_brightness_to_user(&caps, max), max);
}

/**
 * dm_test_brightness_to_user_at_min - Test Brightness to user at min
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_at_min(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	get_brightness_range(&caps, &min, &max);

	/* At min → should return 0 */
	KUNIT_EXPECT_EQ(test, convert_brightness_to_user(&caps, min), 0U);
}

/**
 * dm_test_brightness_to_user_midpoint_pwm - Test Brightness to user midpoint pwm
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_midpoint_pwm(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max, mid_hw, result;
	u64 expected;

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	get_brightness_range(&caps, &min, &max);

	/* midpoint of hw range */
	mid_hw = min + (max - min) / 2;
	/* expected = DIV_ROUND_CLOSEST_ULL((u64)max * (mid_hw - min), max - min) */
	expected = DIV_ROUND_CLOSEST_ULL((u64)max * (mid_hw - min), max - min);
	result = convert_brightness_to_user(&caps, mid_hw);

	KUNIT_EXPECT_EQ(test, result, (u32)expected);
}

/**
 * dm_test_brightness_to_millipercent_pwm - Test PWM brightness to millipercent
 * @test: The KUnit test context
 *
 * The user level maps linearly from 0..max to 0..100%, with no curve and no
 * clamp at min_input_signal, and a level above max is capped at 100%
 */
static void dm_test_brightness_to_millipercent_pwm(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};

	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;
	caps.data_points = 1;
	caps.luminance_data[0].input_signal = 128;
	caps.luminance_data[0].luminance = 10;

	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 0), 0U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 1000), 1526U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 32768), 50001U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 65535), 100000U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 70000), 100000U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(NULL, 32768), 50001U);
}

/**
 * dm_test_brightness_to_millipercent_aux - Test AUX brightness to millipercent
 * @test: The KUnit test context
 *
 * Over AUX the user level runs over 0..1000 * aux_max_input_signal and maps
 * linearly to 0..100%, with no curve even when ATIF gives one
 */
static void dm_test_brightness_to_millipercent_aux(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};

	caps.aux_support = true;
	caps.aux_min_input_signal = 1;
	caps.aux_max_input_signal = 512;
	caps.data_points = 1;
	caps.luminance_data[0].input_signal = 128;
	caps.luminance_data[0].luminance = 10;

	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 0), 0U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 256000), 50000U);
	KUNIT_EXPECT_EQ(test, convert_brightness_to_millipercent(&caps, 512000), 100000U);
}

/**
 * dm_test_millipercent_to_user_pwm - Test PWM millipercent back to brightness
 * @test: The KUnit test context
 *
 * Every user level must come back unchanged from its millipercent, and a
 * millipercent above 100% is capped at max
 */
static void dm_test_millipercent_to_user_pwm(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	u32 level;

	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	KUNIT_EXPECT_EQ(test, convert_millipercent_to_user(&caps, 0), 0U);
	KUNIT_EXPECT_EQ(test, convert_millipercent_to_user(&caps, 50000), 32768U);
	KUNIT_EXPECT_EQ(test, convert_millipercent_to_user(&caps, 100000), 65535U);
	KUNIT_EXPECT_EQ(test, convert_millipercent_to_user(&caps, 150000), 65535U);

	for (level = 0; level <= 65535; level++) {
		u32 millipercent = convert_brightness_to_millipercent(&caps, level);

		if (convert_millipercent_to_user(&caps, millipercent) != level) {
			KUNIT_FAIL(test, "level %u came back as %u", level,
				   convert_millipercent_to_user(&caps, millipercent));
			break;
		}
	}
}

/**
 * dm_test_brightness_to_user_above_max - Test Brightness to user above max
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_above_max(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max, result;

	caps.aux_support = false;
	caps.min_input_signal = AMDGPU_DM_DEFAULT_MIN_BACKLIGHT;
	caps.max_input_signal = AMDGPU_DM_DEFAULT_MAX_BACKLIGHT;

	get_brightness_range(&caps, &min, &max);

	/* brightness above max → clamped to max */
	result = convert_brightness_to_user(&caps, max + 1000);

	KUNIT_EXPECT_EQ(test, result, max);
}

/**
 * dm_test_brightness_to_user_aux_above_max - Test AUX brightness to user above max
 * @test: The KUnit test context
 */
static void dm_test_brightness_to_user_aux_above_max(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.aux_support = true;
	caps.aux_min_input_signal = 1;
	caps.aux_max_input_signal = 512;

	get_brightness_range(&caps, &min, &max);

	/* panel-reported average far above max must not wrap in the u32 result */
	KUNIT_EXPECT_EQ(test, convert_brightness_to_user(&caps, U32_MAX), max);
}

/**
 * dm_test_brightness_range_zero_signals - Test Brightness range with zero min and max signals
 * @test: The KUnit test context
 */
static void dm_test_brightness_range_zero_signals(struct kunit *test)
{
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min = 99, max = 99;

	caps.aux_support = false;
	caps.min_input_signal = 0;
	caps.max_input_signal = 0;

	/* Both signals zero → min=max=0 */
	KUNIT_EXPECT_EQ(test, get_brightness_range(&caps, &min, &max), 1);
	KUNIT_EXPECT_EQ(test, min, 0U);
	KUNIT_EXPECT_EQ(test, max, 0U);
}

/* Tests for amdgpu_dm_backlight_fill_props() */

/**
 * dm_test_backlight_fill_props_ac_linear - Test AC brightness and linear scale
 * @test: The KUnit test context
 */
static void dm_test_backlight_fill_props_ac_linear(struct kunit *test)
{
	struct backlight_properties props = {};
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.min_input_signal = 12;
	caps.max_input_signal = 255;
	caps.ac_level = 40;
	caps.dc_level = 20;

	get_brightness_range(&caps, &min, &max);
	amdgpu_dm_backlight_fill_props(&caps, true, false, &props);

	KUNIT_EXPECT_EQ(test, props.brightness,
			 DIV_ROUND_CLOSEST(max * caps.ac_level, 100));
	KUNIT_EXPECT_EQ(test, props.max_brightness, max);
	KUNIT_EXPECT_EQ(test, props.scale, BACKLIGHT_SCALE_LINEAR);
	KUNIT_EXPECT_EQ(test, props.type, BACKLIGHT_RAW);
}

/**
 * dm_test_backlight_fill_props_dc_nonlinear - Test DC brightness and non-linear scale
 * @test: The KUnit test context
 */
static void dm_test_backlight_fill_props_dc_nonlinear(struct kunit *test)
{
	struct backlight_properties props = {};
	struct amdgpu_dm_backlight_caps caps = {};
	unsigned int min, max;

	caps.min_input_signal = 12;
	caps.max_input_signal = 255;
	caps.ac_level = 40;
	caps.dc_level = 20;
	caps.data_points = 2;

	get_brightness_range(&caps, &min, &max);
	amdgpu_dm_backlight_fill_props(&caps, false, true, &props);

	KUNIT_EXPECT_EQ(test, props.brightness,
			 DIV_ROUND_CLOSEST(max * caps.dc_level, 100));
	KUNIT_EXPECT_EQ(test, props.max_brightness, max);
	KUNIT_EXPECT_EQ(test, props.scale, BACKLIGHT_SCALE_NON_LINEAR);
	KUNIT_EXPECT_EQ(test, props.type, BACKLIGHT_RAW);
}

/**
 * dm_test_backlight_fill_props_default_range - Test default properties without caps
 * @test: The KUnit test context
 */
static void dm_test_backlight_fill_props_default_range(struct kunit *test)
{
	struct backlight_properties props = {};

	amdgpu_dm_backlight_fill_props(NULL, false, true, &props);

	KUNIT_EXPECT_EQ(test, props.brightness, MAX_BACKLIGHT_LEVEL);
	KUNIT_EXPECT_EQ(test, props.max_brightness, MAX_BACKLIGHT_LEVEL);
	KUNIT_EXPECT_EQ(test, props.scale, BACKLIGHT_SCALE_LINEAR);
	KUNIT_EXPECT_EQ(test, props.type, BACKLIGHT_RAW);
}

/* Tests for amdgpu_dm_update_connector_ext_caps() */

/**
 * dm_test_update_connector_ext_caps_negative_bl_idx - Test negative backlight index early return
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_negative_bl_idx(struct kunit *test)
{
	struct amdgpu_dm_connector *aconnector;

	aconnector = kunit_kzalloc(test, sizeof(*aconnector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aconnector);

	aconnector->bl_idx = -1;

	amdgpu_dm_update_connector_ext_caps(aconnector);

	KUNIT_SUCCEED(test);
}

/**
 * dm_test_update_connector_ext_caps_non_edp - Test non-eDP connector early return
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_non_edp(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};

	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_HDMI_TYPE_A);
	fixture.adev->dm.backlight_caps[0].aux_support = true;

	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);

	KUNIT_EXPECT_TRUE(test, fixture.adev->dm.backlight_caps[0].aux_support);
	KUNIT_EXPECT_PTR_EQ(test, fixture.adev->dm.backlight_caps[0].ext_caps, NULL);
}

/**
 * dm_test_update_connector_ext_caps_oled_defaults - Test OLED eDP defaults to AUX backlight
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_oled_defaults(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_backlight = amdgpu_dm_get_backlight_param();

	amdgpu_dm_set_backlight_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.link->dpcd_sink_ext_caps.bits.oled = 1;

	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);

	KUNIT_EXPECT_PTR_EQ(test, fixture.adev->dm.backlight_caps[0].ext_caps,
			    &fixture.link->dpcd_sink_ext_caps);
	KUNIT_EXPECT_TRUE(test, fixture.adev->dm.backlight_caps[0].aux_support);
	KUNIT_EXPECT_EQ(test, fixture.link->backlight_control_type,
			BACKLIGHT_CONTROL_AMD_AUX);
	KUNIT_EXPECT_EQ(test, fixture.adev->dm.backlight_caps[0].aux_max_input_signal, 512);
	KUNIT_EXPECT_EQ(test, fixture.adev->dm.backlight_caps[0].aux_min_input_signal, 1);

	/* DPCD panel luminance control selects VESA AUX over AMD AUX. */
	fixture.link->dpcd_caps.panel_luminance_control = true;
	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);
	KUNIT_EXPECT_EQ(test, fixture.link->backlight_control_type, BACKLIGHT_CONTROL_VESA_AUX);

	amdgpu_dm_set_backlight_param(saved_backlight);
}

/**
 * dm_test_update_connector_ext_caps_luminance_values - Test luminance range copy
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_luminance_values(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_backlight = amdgpu_dm_get_backlight_param();

	amdgpu_dm_set_backlight_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.display_info.luminance_range.min_luminance = 2;
	fixture.aconnector->base.display_info.luminance_range.max_luminance = 400;

	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);

	KUNIT_EXPECT_FALSE(test, fixture.adev->dm.backlight_caps[0].aux_support);
	KUNIT_EXPECT_EQ(test, fixture.adev->dm.backlight_caps[0].aux_max_input_signal, 400);
	KUNIT_EXPECT_EQ(test, fixture.adev->dm.backlight_caps[0].aux_min_input_signal, 2);

	amdgpu_dm_set_backlight_param(saved_backlight);
}

/**
 * dm_test_update_connector_ext_caps_force_aux - Test module parameter forces AUX backlight
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_force_aux(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_backlight = amdgpu_dm_get_backlight_param();

	amdgpu_dm_set_backlight_param(1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);

	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);

	KUNIT_EXPECT_TRUE(test, fixture.adev->dm.backlight_caps[0].aux_support);
	KUNIT_EXPECT_EQ(test, fixture.link->backlight_control_type,
			BACKLIGHT_CONTROL_AMD_AUX);

	amdgpu_dm_set_backlight_param(saved_backlight);
}

/**
 * dm_test_update_connector_ext_caps_force_pwm - Test module parameter forces PWM backlight
 * @test: The KUnit test context
 */
static void dm_test_update_connector_ext_caps_force_pwm(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_backlight = amdgpu_dm_get_backlight_param();

	amdgpu_dm_set_backlight_param(0);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.link->dpcd_sink_ext_caps.bits.oled = 1;

	amdgpu_dm_update_connector_ext_caps(fixture.aconnector);

	KUNIT_EXPECT_FALSE(test, fixture.adev->dm.backlight_caps[0].aux_support);
	KUNIT_EXPECT_NE(test, fixture.link->backlight_control_type,
			BACKLIGHT_CONTROL_AMD_AUX);

	amdgpu_dm_set_backlight_param(saved_backlight);
}

/* Tests for amdgpu_dm_should_create_sysfs() */

/**
 * dm_test_should_create_sysfs_abm_forced - Test forced ABM disables sysfs
 * @test: The KUnit test context
 */
static void dm_test_should_create_sysfs_abm_forced(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_eDP;

	KUNIT_EXPECT_FALSE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_should_create_sysfs_non_edp - Test non-eDP connector disables sysfs
 * @test: The KUnit test context
 */
static void dm_test_should_create_sysfs_non_edp(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_HDMI_TYPE_A);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_HDMIA;

	KUNIT_EXPECT_FALSE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_should_create_sysfs_no_backlight_index - Test eDP without backlight index enables sysfs
 * @test: The KUnit test context
 */
static void dm_test_should_create_sysfs_no_backlight_index(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(-1);
	setup_test_connector(test, &fixture, -1, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_eDP;
	fixture.link->panel_type = PANEL_TYPE_LCD;

	KUNIT_EXPECT_TRUE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_should_create_sysfs_oled_no_cacp - Test OLED without CACP disables sysfs
 * @test: The KUnit test context
 *
 * A non-LCD panel that does not support CACP must not expose the sysfs
 * backlight interface.
 */
static void dm_test_should_create_sysfs_oled_no_cacp(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_eDP;
	fixture.link->panel_type = PANEL_TYPE_OLED;
	fixture.link->panel_config.cacp.cacp_supported = false;

	KUNIT_EXPECT_FALSE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_should_create_sysfs_oled_cacp - Test OLED with CACP enables sysfs
 * @test: The KUnit test context
 *
 * An OLED panel that supports CACP must expose the sysfs backlight
 * interface so the ABM/CACP level can be controlled.
 */
static void dm_test_should_create_sysfs_oled_cacp(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_eDP;
	fixture.link->panel_type = PANEL_TYPE_OLED;
	fixture.link->panel_config.cacp.cacp_supported = true;

	KUNIT_EXPECT_TRUE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_should_create_sysfs_lcd_panel - Test LCD eDP panel enables sysfs
 * @test: The KUnit test context
 */
static void dm_test_should_create_sysfs_lcd_panel(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_abm_level_param(-1);
	setup_test_connector(test, &fixture, 0, SIGNAL_TYPE_EDP);
	fixture.aconnector->base.connector_type = DRM_MODE_CONNECTOR_eDP;
	fixture.link->panel_type = PANEL_TYPE_LCD;

	KUNIT_EXPECT_TRUE(test, amdgpu_dm_should_create_sysfs(fixture.aconnector));

	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/* Tests for amdgpu_dm_setup_backlight_device() */

/**
 * dm_test_setup_backlight_device_non_edp - Test non-eDP/LVDS link is skipped
 * @test: The KUnit test context
 */
static void dm_test_setup_backlight_device_non_edp(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	struct amdgpu_display_manager *dm;

	setup_test_connector(test, &fixture, -1, SIGNAL_TYPE_HDMI_TYPE_A);
	fixture.link->type = dc_connection_single;
	dm = &fixture.adev->dm;
	dm->adev = fixture.adev;
	dm->num_of_edps = 0;

	amdgpu_dm_setup_backlight_device(dm, fixture.aconnector);

	/* Non-eDP/LVDS signal → no backlight setup */
	KUNIT_EXPECT_EQ(test, dm->num_of_edps, 0);
	KUNIT_EXPECT_EQ(test, fixture.aconnector->bl_idx, -1);
}

/**
 * dm_test_setup_backlight_device_connection_none - Test disconnected link is skipped
 * @test: The KUnit test context
 */
static void dm_test_setup_backlight_device_connection_none(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	struct amdgpu_display_manager *dm;

	setup_test_connector(test, &fixture, -1, SIGNAL_TYPE_EDP);
	fixture.link->type = dc_connection_none;
	dm = &fixture.adev->dm;
	dm->adev = fixture.adev;
	dm->num_of_edps = 0;

	amdgpu_dm_setup_backlight_device(dm, fixture.aconnector);

	/* Disconnected link → no backlight setup */
	KUNIT_EXPECT_EQ(test, dm->num_of_edps, 0);
	KUNIT_EXPECT_EQ(test, fixture.aconnector->bl_idx, -1);
}

/**
 * dm_test_setup_backlight_device_max_edps - Test setup is skipped when at eDP limit
 * @test: The KUnit test context
 */
static void dm_test_setup_backlight_device_max_edps(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	struct amdgpu_display_manager *dm;

	setup_test_connector(test, &fixture, -1, SIGNAL_TYPE_EDP);
	fixture.link->type = dc_connection_single;
	dm = &fixture.adev->dm;
	dm->adev = fixture.adev;
	dm->num_of_edps = AMDGPU_DM_MAX_NUM_EDP;

	amdgpu_dm_setup_backlight_device(dm, fixture.aconnector);

	/* Already at the eDP limit → no additional setup */
	KUNIT_EXPECT_EQ(test, dm->num_of_edps, AMDGPU_DM_MAX_NUM_EDP);
	KUNIT_EXPECT_EQ(test, fixture.aconnector->bl_idx, -1);
}

/**
 * dm_test_setup_backlight_device_oled_success - Test successful eDP backlight setup
 * @test: The KUnit test context
 */
static void dm_test_setup_backlight_device_oled_success(struct kunit *test)
{
	struct dm_backlight_connector_fixture fixture = {};
	struct amdgpu_display_manager *dm;
	int saved_backlight = amdgpu_dm_get_backlight_param();
	int saved_abm_level = amdgpu_dm_get_abm_level_param();

	amdgpu_dm_set_backlight_param(-1);
	/* Skip ABM property attach (requires full DRM object setup) */
	amdgpu_dm_set_abm_level_param(0);
	setup_test_connector(test, &fixture, -1, SIGNAL_TYPE_EDP);
	fixture.link->type = dc_connection_single;
	fixture.link->dpcd_sink_ext_caps.bits.oled = 1;
	dm = &fixture.adev->dm;
	dm->adev = fixture.adev;
	dm->num_of_edps = 0;

	amdgpu_dm_setup_backlight_device(dm, fixture.aconnector);

	KUNIT_EXPECT_EQ(test, dm->num_of_edps, 1);
	KUNIT_EXPECT_EQ(test, fixture.aconnector->bl_idx, 0);
	KUNIT_EXPECT_PTR_EQ(test, (void *)dm->backlight_link[0],
			    (void *)fixture.link);
	KUNIT_EXPECT_TRUE(test, dm->backlight_caps[0].aux_support);

	amdgpu_dm_set_backlight_param(saved_backlight);
	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

/**
 * dm_test_setup_backlight_device_attaches_abm_property - Test ABM property path
 * @test: The KUnit test context
 */
static void dm_test_setup_backlight_device_attaches_abm_property(struct kunit *test)
{
	struct amdgpu_dm_connector *aconnector;
	struct amdgpu_display_manager *dm;
	struct amdgpu_device *adev;
	struct drm_property *prop;
	struct dc_link *link;
	int saved_abm_level = amdgpu_dm_get_abm_level_param();
	int saved_backlight = amdgpu_dm_get_backlight_param();
	int old_count;
	int ret;

	amdgpu_dm_set_abm_level_param(-1);
	amdgpu_dm_set_backlight_param(-1);
	adev = dm_kunit_alloc_adev(test);
	ret = drmm_mode_config_init(&adev->ddev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	prop = drm_property_create_range(&adev->ddev, 0, "abm level", 0, 4);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, prop);
	adev->mode_info.abm_level_property = prop;

	aconnector = dm_kunit_alloc_connector(test, adev, NULL);
	ret = drmm_connector_init(&adev->ddev, &aconnector->base,
				   &dm_backlight_test_connector_funcs,
				   DRM_MODE_CONNECTOR_eDP, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);

	link = dm_kunit_alloc_link(test);
	link->connector_signal = SIGNAL_TYPE_EDP;
	link->type = dc_connection_single;
	aconnector->dc_link = link;
	aconnector->bl_idx = -1;
	dm = &adev->dm;
	dm->adev = adev;
	dm->ddev = &adev->ddev;
	old_count = aconnector->base.base.properties->count;

	amdgpu_dm_setup_backlight_device(dm, aconnector);

	KUNIT_EXPECT_EQ(test, dm->num_of_edps, 1);
	KUNIT_EXPECT_EQ(test, aconnector->bl_idx, 0);
	KUNIT_EXPECT_EQ(test, aconnector->base.base.properties->count, old_count + 1);
	KUNIT_EXPECT_PTR_EQ(test, aconnector->base.base.properties->properties[old_count], prop);
	KUNIT_EXPECT_EQ(test, aconnector->base.base.properties->values[old_count],
			 (uint64_t)ABM_SYSFS_CONTROL);

	amdgpu_dm_set_backlight_param(saved_backlight);
	amdgpu_dm_set_abm_level_param(saved_abm_level);
}

static struct kunit_case dm_backlight_test_cases[] = {
	/* dm_find_stream_with_link */
	KUNIT_CASE(dm_test_find_stream_with_link_returns_match),
	KUNIT_CASE(dm_test_find_stream_with_link_missing),
	/* amdgpu_dm_backlight_set_level / update_status */
	KUNIT_CASE(dm_test_backlight_set_level_connector_off),
	KUNIT_CASE(dm_test_backlight_set_level_no_stream),
	KUNIT_CASE(dm_test_backlight_set_level_aux_programs_power_module),
	KUNIT_CASE(dm_test_backlight_set_level_pwm_programs_power_module),
	KUNIT_CASE(dm_test_backlight_set_level_reallows_idle),
	KUNIT_CASE(dm_test_backlight_update_status_no_stream),
	/* amdgpu_dm_backlight_get_level / get_brightness */
	KUNIT_CASE(dm_test_backlight_get_level_pwm_no_power_module),
	KUNIT_CASE(dm_test_backlight_get_level_pwm_error),
	KUNIT_CASE(dm_test_backlight_get_level_aux_success),
	KUNIT_CASE(dm_test_backlight_get_level_amd_aux_lcd_reads_pwm),
	KUNIT_CASE(dm_test_backlight_get_level_aux_error),
	KUNIT_CASE(dm_test_backlight_get_brightness_uses_device_index),
	/* amdgpu_dm_register_backlight_device */
	KUNIT_CASE(dm_test_register_backlight_device_negative_index),
	KUNIT_CASE(dm_test_register_backlight_device_success),
	KUNIT_CASE(dm_test_register_backlight_device_custom_curve_readback),
	/* panel_power_savings_show / store */
	KUNIT_CASE(dm_test_panel_power_savings_show_maps_disable_to_zero),
	KUNIT_CASE(dm_test_panel_power_savings_show_reports_level),
	KUNIT_CASE(dm_test_panel_power_savings_store_sets_disable),
	KUNIT_CASE(dm_test_panel_power_savings_store_forbidden),
	KUNIT_CASE(dm_test_panel_power_savings_store_rejects_invalid_text),
	KUNIT_CASE(dm_test_panel_power_savings_store_rejects_out_of_range),
	KUNIT_CASE_PARAM(dm_test_panel_power_savings_store_crtc, dm_pps_store_crtc_gen_params),
	KUNIT_CASE(dm_test_panel_power_savings_store_commit_fails),
	KUNIT_CASE(dm_test_panel_power_savings_store_same_level),
	/* amdgpu_dm_backlight_get_device_index */
	KUNIT_CASE(dm_test_backlight_device_index_matches_second),
	KUNIT_CASE(dm_test_backlight_device_index_missing_fallback),
	/* amdgpu_dm_update_backlight_caps */
	KUNIT_CASE(dm_test_backlight_caps_valid_short_circuit),
	KUNIT_CASE(dm_test_backlight_caps_aux_support_noop),
	/* amdgpu_dm_validate_backlight_caps */
	KUNIT_CASE_PARAM(dm_test_validate_backlight_caps, dm_validate_caps_gen_params),
	/* get_brightness_range */
	KUNIT_CASE(dm_test_brightness_range_null_caps),
	KUNIT_CASE(dm_test_brightness_range_pwm),
	KUNIT_CASE(dm_test_brightness_range_aux),
	/* convert_brightness_to_user */
	KUNIT_CASE(dm_test_brightness_to_user_null_caps),
	KUNIT_CASE(dm_test_brightness_to_user_below_min),
	KUNIT_CASE(dm_test_brightness_to_user_at_max),
	KUNIT_CASE(dm_test_brightness_to_user_at_min),
	KUNIT_CASE(dm_test_brightness_to_user_midpoint_pwm),
	/* convert_brightness_to_millipercent / convert_millipercent_to_user */
	KUNIT_CASE(dm_test_brightness_to_millipercent_pwm),
	KUNIT_CASE(dm_test_brightness_to_millipercent_aux),
	KUNIT_CASE(dm_test_millipercent_to_user_pwm),
	KUNIT_CASE(dm_test_brightness_to_user_above_max),
	KUNIT_CASE(dm_test_brightness_to_user_aux_above_max),
	KUNIT_CASE(dm_test_brightness_range_zero_signals),
	/* amdgpu_dm_backlight_fill_props */
	KUNIT_CASE(dm_test_backlight_fill_props_ac_linear),
	KUNIT_CASE(dm_test_backlight_fill_props_dc_nonlinear),
	KUNIT_CASE(dm_test_backlight_fill_props_default_range),
	/* amdgpu_dm_update_connector_ext_caps */
	KUNIT_CASE(dm_test_update_connector_ext_caps_negative_bl_idx),
	KUNIT_CASE(dm_test_update_connector_ext_caps_non_edp),
	KUNIT_CASE(dm_test_update_connector_ext_caps_oled_defaults),
	KUNIT_CASE(dm_test_update_connector_ext_caps_luminance_values),
	KUNIT_CASE(dm_test_update_connector_ext_caps_force_aux),
	KUNIT_CASE(dm_test_update_connector_ext_caps_force_pwm),
	/* amdgpu_dm_should_create_sysfs */
	KUNIT_CASE(dm_test_should_create_sysfs_abm_forced),
	KUNIT_CASE(dm_test_should_create_sysfs_non_edp),
	KUNIT_CASE(dm_test_should_create_sysfs_no_backlight_index),
	KUNIT_CASE(dm_test_should_create_sysfs_oled_no_cacp),
	KUNIT_CASE(dm_test_should_create_sysfs_oled_cacp),
	KUNIT_CASE(dm_test_should_create_sysfs_lcd_panel),
	/* amdgpu_dm_setup_backlight_device */
	KUNIT_CASE(dm_test_setup_backlight_device_non_edp),
	KUNIT_CASE(dm_test_setup_backlight_device_connection_none),
	KUNIT_CASE(dm_test_setup_backlight_device_max_edps),
	KUNIT_CASE(dm_test_setup_backlight_device_oled_success),
	KUNIT_CASE(dm_test_setup_backlight_device_attaches_abm_property),
	{}
};

static struct kunit_suite dm_backlight_test_suite = {
	.name = "amdgpu_dm_backlight",
	.test_cases = dm_backlight_test_cases,
};

kunit_test_suite(dm_backlight_test_suite);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("KUnit tests for amdgpu_dm_backlight");
MODULE_AUTHOR("AMD");
