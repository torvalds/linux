// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright 2021 Microsoft
 */

#include <linux/hyperv.h>

#include <drm/drm_atomic.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_panic.h>
#include <drm/drm_panic_helper.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>

#include "hyperv_drm.h"

static int hv_drm_blit_to_vram_rect(struct drm_framebuffer *fb,
				    const struct iosys_map *vmap,
				    struct drm_rect *rect)
{
	struct hv_drm_device *hv = to_hv_drm(fb->dev);
	struct iosys_map dst = IOSYS_MAP_INIT_VADDR_IOMEM(hv->vram);
	int idx;

	if (!drm_dev_enter(&hv->dev, &idx))
		return -ENODEV;

	iosys_map_incr(&dst, drm_fb_clip_offset(fb->pitches[0], fb->format, rect));
	drm_fb_memcpy(&dst, fb->pitches, vmap, fb, rect);

	drm_dev_exit(idx);

	return 0;
}

static int hv_drm_connector_get_modes(struct drm_connector *connector)
{
	struct hv_drm_device *hv = to_hv_drm(connector->dev);
	int count;

	count = drm_add_modes_noedid(connector,
				     connector->dev->mode_config.max_width,
				     connector->dev->mode_config.max_height);
	drm_set_preferred_mode(connector, hv->preferred_width,
			       hv->preferred_height);

	return count;
}

static const struct drm_connector_helper_funcs hv_drm_connector_helper_funcs = {
	.get_modes = hv_drm_connector_get_modes,
};

static const struct drm_connector_funcs hv_drm_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static inline int hv_drm_conn_init(struct hv_drm_device *hv)
{
	drm_connector_helper_add(&hv->connector, &hv_drm_connector_helper_funcs);
	return drm_connector_init(&hv->dev, &hv->connector,
				  &hv_drm_connector_funcs,
				  DRM_MODE_CONNECTOR_VIRTUAL);
}

static int hv_drm_check_size(struct hv_drm_device *hv, int w, int h,
			     struct drm_framebuffer *fb)
{
	u32 pitch = w * (hv->screen_depth / 8);

	if (fb)
		pitch = fb->pitches[0];

	if (pitch * h > hv->fb_size)
		return -EINVAL;

	return 0;
}

static const uint32_t hv_drm_formats[] = {
	DRM_FORMAT_XRGB8888,
};

static const uint64_t hv_drm_modifiers[] = {
	DRM_FORMAT_MOD_LINEAR,
	DRM_FORMAT_MOD_INVALID
};

static void hv_drm_crtc_helper_atomic_enable(struct drm_crtc *crtc,
					     struct drm_atomic_commit *state)
{
	struct hv_drm_device *hv = to_hv_drm(crtc->dev);
	struct drm_plane *plane = &hv->plane;
	struct drm_plane_state *plane_state = plane->state;
	struct drm_crtc_state *crtc_state = crtc->state;

	hv_drm_restore_cursor(hv);
	hv_drm_update_situation(hv->hdev, 1,  hv->screen_depth,
				crtc_state->mode.hdisplay,
				crtc_state->mode.vdisplay,
				plane_state->fb->pitches[0]);

	drm_crtc_vblank_on(crtc);
}

static const struct drm_crtc_helper_funcs hv_drm_crtc_helper_funcs = {
	.atomic_check = drm_crtc_helper_atomic_check,
	.atomic_flush = drm_crtc_vblank_atomic_flush,
	.atomic_enable = hv_drm_crtc_helper_atomic_enable,
	.atomic_disable = drm_crtc_vblank_atomic_disable,
};

static const struct drm_crtc_funcs hv_drm_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	DRM_CRTC_VBLANK_TIMER_FUNCS,
};

static int hv_drm_plane_atomic_check(struct drm_plane *plane,
				     struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct hv_drm_device *hv = to_hv_drm(plane->dev);
	struct drm_framebuffer *fb = plane_state->fb;
	struct drm_crtc *crtc = plane_state->crtc;
	struct drm_crtc_state *crtc_state = NULL;
	int ret;

	if (crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state, crtc);

	ret = drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret)
		return ret;

	if (!plane_state->visible)
		return 0;

	if (fb->pitches[0] * fb->height > hv->fb_size) {
		drm_err(&hv->dev, "fb size requested by %s for %dX%d (pitch %d) greater than %ld\n",
			current->comm, fb->width, fb->height, fb->pitches[0], hv->fb_size);
		return -EINVAL;
	}

	return 0;
}

static void hv_drm_plane_atomic_update(struct drm_plane *plane,
				       struct drm_atomic_commit *state)
{
	struct hv_drm_device *hv = to_hv_drm(plane->dev);
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_plane_state = to_drm_shadow_plane_state(new_state);
	struct drm_rect damage;
	struct drm_rect dst_clip;
	struct drm_atomic_helper_damage_iter iter;

	drm_atomic_helper_damage_iter_init(&iter, old_state, new_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		dst_clip = new_state->dst;

		if (!drm_rect_intersect(&dst_clip, &damage))
			continue;

		hv_drm_blit_to_vram_rect(new_state->fb, &shadow_plane_state->data[0], &damage);
		hv_drm_update_dirt(hv->hdev, &damage);
	}
}

static int hv_drm_plane_get_scanout_buffer(struct drm_plane *plane,
					   struct drm_scanout_buffer *sb)
{
	struct hv_drm_device *hv = to_hv_drm(plane->dev);
	struct iosys_map map = IOSYS_MAP_INIT_VADDR_IOMEM(hv->vram);

	if (plane->state && plane->state->fb) {
		sb->format = plane->state->fb->format;
		sb->width = plane->state->fb->width;
		sb->height = plane->state->fb->height;
		sb->pitch[0] = plane->state->fb->pitches[0];
		sb->map[0] = map;
		return 0;
	}
	return -ENODEV;
}

static void hv_drm_plane_panic_flush(struct drm_plane *plane)
{
	struct hv_drm_device *hv = to_hv_drm(plane->dev);
	struct drm_rect rect;

	if (plane->state && plane->state->fb) {
		rect.x1 = 0;
		rect.y1 = 0;
		rect.x2 = plane->state->fb->width;
		rect.y2 = plane->state->fb->height;

		hv_drm_update_dirt(hv->hdev, &rect);
	}

	vmbus_initiate_unload(true);
}

static const struct drm_plane_helper_funcs hv_drm_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = hv_drm_plane_atomic_check,
	.atomic_update = hv_drm_plane_atomic_update,
	.get_scanout_buffer = hv_drm_plane_get_scanout_buffer,
	.panic_flush = hv_drm_plane_panic_flush,
};

static const struct drm_plane_funcs hv_drm_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
	DRM_PANIC_PLANE_FUNCS,
};

static const u32 hv_drm_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

static int hv_drm_cursor_atomic_check(struct drm_plane *plane,
				      struct drm_atomic_commit *state)
{
	struct drm_plane_state *plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc *crtc = plane_state->crtc;
	struct drm_crtc_state *crtc_state = NULL;
	int ret;

	if (crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state, crtc);

	ret = drm_atomic_helper_check_plane_state(plane_state, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  true, true);
	if (ret)
		return ret;

	if (!plane_state->visible)
		return 0;

	if (plane_state->crtc_w > SYNTHVID_CURSOR_MAX_X ||
	    plane_state->crtc_h > SYNTHVID_CURSOR_MAX_Y) {
		drm_dbg(plane->dev, "Invalid cursor size %ux%u\n",
			plane_state->crtc_w, plane_state->crtc_h);
		return -EINVAL;
	}

	return 0;
}

/*
 * Copy the cursor image to the cache, bottom-up as the host wants it. Fully
 * transparent columns and rows at the right and bottom, like the padding of
 * a cursor buffer of the maximum size, are left out.
 */
static void hv_drm_cursor_load(struct hv_drm_cursor *cursor,
			       const struct drm_plane_state *state,
			       const struct iosys_map *map)
{
	size_t pitch = state->fb->pitches[0];
	size_t offset = (state->src_y >> 16) * pitch + (state->src_x >> 16) *
		SYNTHVID_CURSOR_ARGB_PIXEL_SIZE;
	u32 hot_x = clamp_t(s32, state->hotspot_x, 0, state->crtc_w - 1);
	u32 hot_y = clamp_t(s32, state->hotspot_y, 0, state->crtc_h - 1);
	u32 width = 0, height = 0;
	u32 x, y;

	for (y = 0; y < state->crtc_h; y++) {
		for (x = state->crtc_w; x; x--) {
			if (iosys_map_rd(map,
					 (offset + y * pitch + x *
					  SYNTHVID_CURSOR_ARGB_PIXEL_SIZE - 1),
					 u8))
				break;
		}

		if (x) {
			width = max(width, x);
			height = y + 1;
		}
	}

	if (!width) {
		hv_drm_cursor_set_hidden(cursor);
		return;
	}

	/* Keep the hotspot within the image */
	width = max(width, hot_x + 1);
	height = max(height, hot_y + 1);

	for (y = 0; y < height; y++)
		iosys_map_memcpy_from((cursor->image + (height - 1 - y) *
				       width * SYNTHVID_CURSOR_ARGB_PIXEL_SIZE),
				      map, offset + y * pitch,
				      width * SYNTHVID_CURSOR_ARGB_PIXEL_SIZE);

	cursor->width = width;
	cursor->height = height;
	cursor->hot_x = hot_x;
	cursor->hot_y = hot_y;
}

static void hv_drm_cursor_hide(struct hv_drm_device *hv)
{
	struct hv_drm_cursor *cursor = hv->cursor;

	scoped_guard(mutex, &cursor->lock) {
		hv_drm_cursor_set_hidden(cursor);
		hv_drm_update_cursor(hv, true);
	}
}

static void hv_drm_cursor_atomic_update(struct drm_plane *plane,
					struct drm_atomic_commit *state)
{
	struct hv_drm_device *hv = to_hv_drm(plane->dev);
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_shadow_plane_state *shadow_plane_state = to_drm_shadow_plane_state(new_state);
	struct hv_drm_cursor *cursor = hv->cursor;
	bool shape;

	if (!new_state->visible) {
		if (old_state->visible)
			hv_drm_cursor_hide(hv);
		return;
	}

	shape = !old_state->visible || old_state->fb != new_state->fb ||
		old_state->src_x != new_state->src_x ||
		old_state->src_y != new_state->src_y ||
		old_state->src_w != new_state->src_w ||
		old_state->src_h != new_state->src_h ||
		old_state->hotspot_x != new_state->hotspot_x ||
		old_state->hotspot_y != new_state->hotspot_y;

	scoped_guard(mutex, &cursor->lock) {
		if (shape)
			hv_drm_cursor_load(cursor, new_state,
					   &shadow_plane_state->data[0]);

		cursor->x = new_state->crtc_x;
		cursor->y = new_state->crtc_y;
		hv_drm_update_cursor(hv, shape);
	}
}

static void hv_drm_cursor_atomic_disable(struct drm_plane *plane,
					 struct drm_atomic_commit *state)
{
	hv_drm_cursor_hide(to_hv_drm(plane->dev));
}

static const struct drm_plane_helper_funcs hv_drm_cursor_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = hv_drm_cursor_atomic_check,
	.atomic_update = hv_drm_cursor_atomic_update,
	.atomic_disable = hv_drm_cursor_atomic_disable,
};

static const struct drm_encoder_funcs hv_drm_simple_encoder_funcs_cleanup = {
	.destroy = drm_encoder_cleanup,
};

static inline int hv_drm_pipe_init(struct hv_drm_device *hv)
{
	struct drm_device *dev = &hv->dev;
	struct drm_encoder *encoder = &hv->encoder;
	struct drm_plane *plane = &hv->plane;
	struct drm_plane *cursor = &hv->cursor_plane;
	struct drm_crtc *crtc = &hv->crtc;
	struct drm_connector *connector = &hv->connector;
	int ret;

	ret = drm_universal_plane_init(dev, plane, 0,
				       &hv_drm_plane_funcs,
				       hv_drm_formats, ARRAY_SIZE(hv_drm_formats),
				       hv_drm_modifiers,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(plane, &hv_drm_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(plane);

	ret = drm_universal_plane_init(dev, cursor, 0,
				       &hv_drm_plane_funcs,
				       hv_drm_cursor_formats,
				       ARRAY_SIZE(hv_drm_cursor_formats),
				       hv_drm_modifiers,
				       DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(cursor, &hv_drm_cursor_helper_funcs);

	/* The cursor image reaches the host's clients with straight alpha */
	ret = drm_plane_create_blend_mode_property(cursor,
						   BIT(DRM_MODE_BLEND_COVERAGE));
	if (ret)
		return ret;

	ret = drm_crtc_init_with_planes(dev, crtc, plane, cursor,
					&hv_drm_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(crtc, &hv_drm_crtc_helper_funcs);

	encoder->possible_crtcs = drm_crtc_mask(crtc);
	ret = drm_encoder_init(dev, encoder,
			       &hv_drm_simple_encoder_funcs_cleanup,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret)
		return ret;

	ret = hv_drm_conn_init(hv);
	if (ret) {
		drm_err(dev, "Failed to initialized connector.\n");
		return ret;
	}

	return drm_connector_attach_encoder(connector, encoder);
}

static enum drm_mode_status
hv_drm_mode_valid(struct drm_device *dev,
		  const struct drm_display_mode *mode)
{
	struct hv_drm_device *hv = to_hv_drm(dev);

	if (hv_drm_check_size(hv, mode->hdisplay, mode->vdisplay, NULL))
		return MODE_BAD;

	return MODE_OK;
}

static const struct drm_mode_config_funcs hv_drm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.mode_valid = hv_drm_mode_valid,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/*
 * Like drm_atomic_helper_commit_tail(), but wait for the commit's vblank
 * events rather than for the vblank counter to advance. The host can delay
 * the vblank timer for longer than drm_atomic_helper_wait_for_vblanks()
 * waits before warning.
 */
static void hv_drm_atomic_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *dev = state->dev;

	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	drm_atomic_helper_fake_vblank(state);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_wait_for_flip_done(dev, state);
	drm_atomic_helper_cleanup_planes(dev, state);
}

static const struct drm_mode_config_helper_funcs hv_drm_mode_config_helper_funcs = {
	.atomic_commit_tail = hv_drm_atomic_commit_tail,
};

int hv_drm_mode_config_init(struct hv_drm_device *hv)
{
	struct drm_device *dev = &hv->dev;
	int ret;

	ret = drmm_mode_config_init(dev);
	if (ret) {
		drm_err(dev, "Failed to initialized mode setting.\n");
		return ret;
	}

	dev->mode_config.min_width = 0;
	dev->mode_config.min_height = 0;
	dev->mode_config.max_width = hv->screen_width_max;
	dev->mode_config.max_height = hv->screen_height_max;
	dev->mode_config.cursor_width = SYNTHVID_CURSOR_MAX_X;
	dev->mode_config.cursor_height = SYNTHVID_CURSOR_MAX_Y;

	dev->mode_config.preferred_depth = hv->screen_depth;
	dev->mode_config.prefer_shadow = 0;

	dev->mode_config.funcs = &hv_drm_mode_config_funcs;
	dev->mode_config.helper_private = &hv_drm_mode_config_helper_funcs;

	ret = hv_drm_pipe_init(hv);
	if (ret) {
		drm_err(dev, "Failed to initialized pipe.\n");
		return ret;
	}

	ret = drm_vblank_init(dev, 1);
	if (ret)
		return ret;

	return drm_mode_config_create_initial_state(dev);
}
