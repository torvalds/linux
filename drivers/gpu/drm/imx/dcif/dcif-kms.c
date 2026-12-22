// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright 2026 NXP
 */

#include <linux/device.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_bridge_connector.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#include "dcif-drv.h"
#include "dcif-reg.h"

static const struct drm_encoder_funcs dcif_kms_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static int dcif_kms_link_supplier(struct dcif_dev *dcif, struct device_node *np)
{
	struct device *dev = dcif->drm.dev;
	struct platform_device *pdev;
	struct device_link *link;

	pdev = of_find_device_by_node(np);
	if (!pdev)
		return 0;

	link = device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_CONSUMER);
	put_device(&pdev->dev);
	if (!link)
		return dev_err_probe(dev, -EINVAL, "failed to create device link to %pOF\n", np);

	return 0;
}

/*
 * Enforce suspend/resume ordering by making the display CSR (pixel clock mux)
 * and the LDB (a child of the LVDS CSR) providers of the DCIF: they are
 * suspended after and resumed before the DCIF.
 */
static int dcif_kms_link_suppliers(struct dcif_dev *dcif, struct drm_bridge *bridge)
{
	struct device_node *np = dcif->drm.dev->of_node;
	struct of_phandle_args args;
	int idx, ret;

	idx = of_property_match_string(np, "clock-names", "pix");
	if (idx >= 0) {
		ret = of_parse_phandle_with_args(np, "clocks", "#clock-cells", idx, &args);
		if (ret)
			return ret;

		ret = dcif_kms_link_supplier(dcif, args.np);
		of_node_put(args.np);
		if (ret)
			return ret;
	}

	return dcif_kms_link_supplier(dcif, bridge->of_node);
}

static int dcif_kms_init(struct dcif_dev *dcif)
{
	struct drm_device *drm = &dcif->drm;
	struct device_node *np = drm->dev->of_node;
	struct drm_connector *connector;
	int ret;

	ret = dcif_crtc_init(dcif);
	if (ret)
		return ret;

	struct drm_bridge *bridge __free(drm_bridge_put) = of_drm_get_bridge_by_endpoint(np, 0, 0);
	if (IS_ERR(bridge))
		return dev_err_probe(drm->dev, PTR_ERR(bridge), "Failed to find bridge\n");

	ret = dcif_kms_link_suppliers(dcif, bridge);
	if (ret)
		return ret;

	dcif->encoder.possible_crtcs = drm_crtc_mask(&dcif->crtc);
	ret = drm_encoder_init(drm, &dcif->encoder, &dcif_kms_encoder_funcs,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret) {
		drm_err(drm, "failed to initialize encoder: %d\n", ret);
		return ret;
	}

	ret = drm_bridge_attach(&dcif->encoder, bridge, NULL, DRM_BRIDGE_ATTACH_NO_CONNECTOR);
	if (ret) {
		drm_err(drm, "failed to attach bridge to encoder: %d\n", ret);
		return ret;
	}

	connector = drm_bridge_connector_init(drm, &dcif->encoder);
	if (IS_ERR(connector)) {
		drm_err(drm, "failed to initialize bridge connector: %ld\n", PTR_ERR(connector));
		return PTR_ERR(connector);
	}

	return 0;
}

static struct drm_framebuffer *
dcif_fb_create(struct drm_device *dev, struct drm_file *file,
	       const struct drm_format_info *info,
	       const struct drm_mode_fb_cmd2 *mode_cmd)
{
	if (mode_cmd->pitches[0] > DCIF_CTRLDESC3_PITCH_MAX) {
		drm_dbg_kms(dev, "FB pitch (%u) exceeds HW limit (%lu)\n",
			    mode_cmd->pitches[0], DCIF_CTRLDESC3_PITCH_MAX);
		return ERR_PTR(-EINVAL);
	}

	return drm_gem_fb_create(dev, file, info, mode_cmd);
}

static int dcif_atomic_check(struct drm_device *drm, struct drm_atomic_commit *state)
{
	struct drm_crtc_state *old_crtc_state, *new_crtc_state;
	struct drm_crtc *crtc;
	int i;

	for_each_oldnew_crtc_in_state(state, crtc, old_crtc_state, new_crtc_state, i)
		if (!old_crtc_state->active && new_crtc_state->active)
			new_crtc_state->mode_changed = true;

	return drm_atomic_helper_check(drm, state);
}

static const struct drm_mode_config_funcs dcif_mode_config_funcs = {
	.fb_create     = dcif_fb_create,
	.atomic_check  = dcif_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs dcif_mode_config_helpers = {
	.atomic_commit_tail = drm_atomic_helper_commit_tail_rpm,
};

int dcif_kms_prepare(struct dcif_dev *dcif)
{
	struct drm_device *drm = &dcif->drm;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;

	ret = dcif_kms_init(dcif);
	if (ret)
		return ret;

	drm->mode_config.min_width	= 1;
	drm->mode_config.min_height	= 1;
	drm->mode_config.max_width	= 1920;
	drm->mode_config.max_height	= 1920;
	drm->mode_config.funcs		= &dcif_mode_config_funcs;
	drm->mode_config.helper_private	= &dcif_mode_config_helpers;

	ret = drm_vblank_init(drm, 1);
	if (ret < 0) {
		drm_err(drm, "failed to initialize vblank: %d\n", ret);
		return ret;
	}

	drm_mode_config_reset(drm);

	drmm_kms_helper_poll_init(drm);

	return 0;
}
