// SPDX-License-Identifier: GPL-2.0

/*
 * Copyright 2026 NXP
 */

#include <linux/irqreturn.h>
#include <linux/media-bus-format.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_bridge.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_modes.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "dcif-crc.h"
#include "dcif-drv.h"
#include "dcif-reg.h"

#define DCIF_MAX_PIXEL_CLOCK_KHZ	148500
/* Display size and DPI timing register fields are 12 bits wide */
#define DCIF_MAX_TIMING_VAL		4095

/* -----------------------------------------------------------------------------
 * CRTC
 */

/*
 * For conversion from YCbCr to RGB, the CSC operates as follows:
 *
 * |R|   |A1 A2 A3|   |Y  + D1|
 * |G| = |B1 B2 B3| * |Cb + D2|
 * |B|   |C1 C2 C3|   |Cr + D3|
 *
 * The A, B and C coefficients are expressed as signed Q3.8 fixed point values and
 * the D coefficients as signed Q9.0.
 */
static const u32 dcif_yuv2rgb_coeffs[3][2][6] = {
	[DRM_COLOR_YCBCR_BT601] = {
		[DRM_COLOR_YCBCR_LIMITED_RANGE] = {
			/*
			 * BT.601 limited range:
			 *
			 * |R|   |1.1644  0.0000  1.5960|   |Y  - 16 |
			 * |G| = |1.1644 -0.3917 -0.8129| * |Cb - 128|
			 * |B|   |1.1644  2.0172  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x12a) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x199) | DCIF_CSC_COEF1_L0_B1(0x12a),
			DCIF_CSC_COEF2_L0_B2(0x79c) | DCIF_CSC_COEF2_L0_B3(0x730),
			DCIF_CSC_COEF3_L0_C1(0x12a) | DCIF_CSC_COEF3_L0_C2(0x204),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x1f0),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
		[DRM_COLOR_YCBCR_FULL_RANGE] = {
			/*
			 * BT.601 full range:
			 *
			 * |R|   |1.0000  0.0000  1.4020|   |Y  - 0  |
			 * |G| = |1.0000 -0.3441 -0.7141| * |Cb - 128|
			 * |B|   |1.0000  1.7720  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x100) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x167) | DCIF_CSC_COEF1_L0_B1(0x100),
			DCIF_CSC_COEF2_L0_B2(0x7a8) | DCIF_CSC_COEF2_L0_B3(0x749),
			DCIF_CSC_COEF3_L0_C1(0x100) | DCIF_CSC_COEF3_L0_C2(0x1c6),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x000),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
	},
	[DRM_COLOR_YCBCR_BT709] = {
		[DRM_COLOR_YCBCR_LIMITED_RANGE] = {
			/*
			 * Rec.709 limited range:
			 *
			 * |R|   |1.1644  0.0000  1.7927|   |Y  - 16 |
			 * |G| = |1.1644 -0.2132 -0.5329| * |Cb - 128|
			 * |B|   |1.1644  2.1124  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x12a) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x1cb) | DCIF_CSC_COEF1_L0_B1(0x12a),
			DCIF_CSC_COEF2_L0_B2(0x7c9) | DCIF_CSC_COEF2_L0_B3(0x778),
			DCIF_CSC_COEF3_L0_C1(0x12a) | DCIF_CSC_COEF3_L0_C2(0x21d),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x1f0),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
		[DRM_COLOR_YCBCR_FULL_RANGE] = {
			/*
			 * Rec.709 full range:
			 *
			 * |R|   |1.0000  0.0000  1.5748|   |Y  - 0  |
			 * |G| = |1.0000 -0.1873 -0.4681| * |Cb - 128|
			 * |B|   |1.0000  1.8556  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x100) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x193) | DCIF_CSC_COEF1_L0_B1(0x100),
			DCIF_CSC_COEF2_L0_B2(0x7d0) | DCIF_CSC_COEF2_L0_B3(0x788),
			DCIF_CSC_COEF3_L0_C1(0x100) | DCIF_CSC_COEF3_L0_C2(0x1db),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x000),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
	},
	[DRM_COLOR_YCBCR_BT2020] = {
		[DRM_COLOR_YCBCR_LIMITED_RANGE] = {
			/*
			 * BT.2020 limited range:
			 *
			 * |R|   |1.1644  0.0000  1.6787|   |Y  - 16 |
			 * |G| = |1.1644 -0.1874 -0.6505| * |Cb - 128|
			 * |B|   |1.1644  2.1418  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x12a) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x1ae) | DCIF_CSC_COEF1_L0_B1(0x12a),
			DCIF_CSC_COEF2_L0_B2(0x7d0) | DCIF_CSC_COEF2_L0_B3(0x759),
			DCIF_CSC_COEF3_L0_C1(0x12a) | DCIF_CSC_COEF3_L0_C2(0x224),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x1f0),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
		[DRM_COLOR_YCBCR_FULL_RANGE] = {
			/*
			 * BT.2020 full range:
			 *
			 * |R|   |1.0000  0.0000  1.4746|   |Y  - 0  |
			 * |G| = |1.0000 -0.1646 -0.5714| * |Cb - 128|
			 * |B|   |1.0000  1.8814  0.0000|   |Cr - 128|
			 */
			DCIF_CSC_COEF0_L0_A1(0x100) | DCIF_CSC_COEF0_L0_A2(0x000),
			DCIF_CSC_COEF1_L0_A3(0x179) | DCIF_CSC_COEF1_L0_B1(0x100),
			DCIF_CSC_COEF2_L0_B2(0x7d6) | DCIF_CSC_COEF2_L0_B3(0x76e),
			DCIF_CSC_COEF3_L0_C1(0x100) | DCIF_CSC_COEF3_L0_C2(0x1e2),
			DCIF_CSC_COEF4_L0_C3(0x000) | DCIF_CSC_COEF4_L0_D1(0x000),
			DCIF_CSC_COEF5_L0_D2(0x180) | DCIF_CSC_COEF5_L0_D3(0x180),
		},
	},
};

static enum drm_mode_status dcif_crtc_mode_valid(struct drm_crtc *crtc,
						 const struct drm_display_mode *mode)
{
	const struct drm_mode_config *config = &crtc->dev->mode_config;

	if (mode->clock > DCIF_MAX_PIXEL_CLOCK_KHZ)
		return MODE_CLOCK_HIGH;

	if (mode->hsync_start - mode->hdisplay > DCIF_MAX_TIMING_VAL ||
	    mode->hsync_end - mode->hsync_start > DCIF_MAX_TIMING_VAL ||
	    mode->htotal - mode->hsync_end > DCIF_MAX_TIMING_VAL)
		return MODE_H_ILLEGAL;

	if (mode->vsync_start - mode->vdisplay > DCIF_MAX_TIMING_VAL ||
	    mode->vsync_end - mode->vsync_start > DCIF_MAX_TIMING_VAL ||
	    mode->vtotal - mode->vsync_end > DCIF_MAX_TIMING_VAL)
		return MODE_V_ILLEGAL;

	return drm_mode_validate_size(mode, config->max_width, config->max_height);
}

void dcif_set_csc(struct dcif_dev *dcif, const struct drm_plane_state *plane_state)
{
	const u32 *coeffs;

	if (!plane_state->fb->format->is_yuv) {
		regmap_write(dcif->regmap, DCIF_CSC_CTRL_L0, 0);
		return;
	}

	/* Enable CSC YCbCr -> RGB */
	coeffs = dcif_yuv2rgb_coeffs[plane_state->color_encoding][plane_state->color_range];
	regmap_bulk_write(dcif->regmap, DCIF_CSC_COEF0_L0, coeffs, 6);
	regmap_write(dcif->regmap, DCIF_CSC_CTRL_L0,
		     DCIF_CSC_CTRL_L0_CSC_EN | DCIF_CSC_CTRL_L0_CSC_MODE_YCBCR2RGB);
}

static void dcif_set_bus_format(struct dcif_dev *dcif, const u32 bus_format)
{
	struct drm_device *drm = &dcif->drm;
	u32 reg = 0;

	switch (bus_format) {
	case MEDIA_BUS_FMT_RGB565_1X16:
		reg |= DCIF_DPI_CTRL_DATA_PATTERN(PATTERN_RGB565);
		break;
	case MEDIA_BUS_FMT_RGB888_1X24:
		reg |= DCIF_DPI_CTRL_DATA_PATTERN(PATTERN_RGB888);
		break;
	case MEDIA_BUS_FMT_RBG888_1X24:
		reg |= DCIF_DPI_CTRL_DATA_PATTERN(PATTERN_RBG888);
		break;
	case MEDIA_BUS_FMT_BGR888_1X24:
		reg |= DCIF_DPI_CTRL_DATA_PATTERN(PATTERN_BGR888);
		break;
	case MEDIA_BUS_FMT_GBR888_1X24:
		reg |= DCIF_DPI_CTRL_DATA_PATTERN(PATTERN_GBR888);
		break;
	default:
		dev_err(drm->dev, "Unknown media bus format 0x%x\n", bus_format);
		break;
	}

	regmap_update_bits(dcif->regmap, DCIF_DPI_CTRL, DCIF_DPI_CTRL_DATA_PATTERN_MASK, reg);
}

static void dcif_set_mode(struct dcif_dev *dcif, const struct drm_display_mode *m,
			  u32 bus_flags)
{
	u32 reg = 0;

	if (m->flags & DRM_MODE_FLAG_NHSYNC)
		reg |= DCIF_DPI_CTRL_HSYNC_POL_LOW;
	if (m->flags & DRM_MODE_FLAG_NVSYNC)
		reg |= DCIF_DPI_CTRL_VSYNC_POL_LOW;
	if (bus_flags & DRM_BUS_FLAG_DE_LOW)
		reg |= DCIF_DPI_CTRL_DE_POL_LOW;
	if (bus_flags & DRM_BUS_FLAG_PIXDATA_DRIVE_NEGEDGE)
		reg |= DCIF_DPI_CTRL_PCLK_EDGE_FALLING;

	regmap_update_bits(dcif->regmap, DCIF_DPI_CTRL, DCIF_DPI_CTRL_POL_MASK, reg);

	/* config display timings */
	reg = DCIF_DISP_SIZE_DISP_WIDTH(m->hdisplay) |
	      DCIF_DISP_SIZE_DISP_HEIGHT(m->vdisplay);
	regmap_write(dcif->regmap, DCIF_DISP_SIZE, reg);

	reg = DCIF_DPI_HSYN_PAR_BP_H(m->htotal - m->hsync_end) |
	      DCIF_DPI_HSYN_PAR_FP_H(m->hsync_start - m->hdisplay);
	regmap_write(dcif->regmap, DCIF_DPI_HSYN_PAR, reg);

	reg = DCIF_DPI_VSYN_PAR_BP_V(m->vtotal - m->vsync_end) |
	      DCIF_DPI_VSYN_PAR_FP_V(m->vsync_start - m->vdisplay);
	regmap_write(dcif->regmap, DCIF_DPI_VSYN_PAR, reg);

	reg = DCIF_DPI_VSYN_HSYN_WIDTH_PW_V(m->vsync_end - m->vsync_start) |
	      DCIF_DPI_VSYN_HSYN_WIDTH_PW_H(m->hsync_end - m->hsync_start);
	regmap_write(dcif->regmap, DCIF_DPI_VSYN_HSYN_WIDTH, reg);
}

static void dcif_enable_plane_panic(struct dcif_dev *dcif)
{
	u32 reg;

	/* Set FIFO Panic watermarks, low 1/3, high 2/3. */
	reg = DCIF_PANIC_THRES_LOW(1 * PANIC0_THRES_MAX / 3) |
	      DCIF_PANIC_THRES_HIGH(2 * PANIC0_THRES_MAX / 3) |
	      DCIF_PANIC_THRES_REQ_EN;
	regmap_write(dcif->regmap, DCIF_PANIC_THRES(0), reg);
	regmap_write(dcif->regmap, DCIF_PANIC_THRES(1), reg);

	regmap_set_bits(dcif->regmap, DCIF_IE1(dcif->cpu_domain),
			DCIF_INT1_FIFO_PANIC0 | DCIF_INT1_FIFO_PANIC1);
}

static void dcif_disable_plane_panic(struct dcif_dev *dcif)
{
	regmap_clear_bits(dcif->regmap, DCIF_IE1(dcif->cpu_domain),
			  DCIF_INT1_FIFO_PANIC0 | DCIF_INT1_FIFO_PANIC1);
	regmap_clear_bits(dcif->regmap, DCIF_PANIC_THRES(0), DCIF_PANIC_THRES_REQ_EN);
	regmap_clear_bits(dcif->regmap, DCIF_PANIC_THRES(1), DCIF_PANIC_THRES_REQ_EN);
}

static void dcif_enable_controller(struct dcif_dev *dcif)
{
	/* Enable Display; the layers are enabled by the plane update. */
	regmap_set_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_DISP_ON);
}

void dcif_disable_controller(struct dcif_dev *dcif)
{
	u32 reg;
	int ret;
	int i;

	dcif_plane_disable_layer(dcif, 1);
	dcif_plane_disable_layer(dcif, 0);

	for (i = 0; i < 2; i++) {
		ret = regmap_read_poll_timeout(dcif->regmap, DCIF_CTRLDESC0(i), reg,
					       !(reg & DCIF_CTRLDESC0_SHADOW_LOAD_EN),
					       1000, 42000); /* Wait ~2 frame times max */
		if (ret)
			drm_err(&dcif->drm, "Failed to disable layer %d!\n", i);
	}

	/* Disable Display */
	regmap_clear_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_DISP_ON);

	ret = regmap_read_poll_timeout(dcif->regmap, DCIF_DISP_SR0, reg,
				       !(reg & DCIF_DISP_SR0_DPI_BUSY),
				       1000, 42000); /* Wait ~2 frame times max */
	if (ret)
		drm_err(&dcif->drm, "Timeout waiting for DPI to go idle!\n");
}

static void dcif_shadow_load_enable(struct dcif_dev *dcif)
{
	regmap_write_bits(dcif->regmap, DCIF_CTRLDESC0(0), DCIF_CTRLDESC0_SHADOW_LOAD_EN,
			  DCIF_CTRLDESC0_SHADOW_LOAD_EN);
}

static void dcif_reset_block(struct dcif_dev *dcif)
{
	u32 reg;
	int ret;

	/* Hold pixel fetches and let pending AXI reads finish before resetting. */
	regmap_set_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_AXI_RD_HOLD);

	ret = regmap_read_poll_timeout(dcif->regmap, DCIF_DISP_SR0, reg,
				       !(reg & DCIF_DISP_SR0_AXI_RD_BUSY),
				       10, 1000);
	if (ret)
		drm_err(&dcif->drm, "Timeout waiting for AXI reads to finish!\n");

	regmap_set_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_SW_RST);

	regmap_clear_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_SW_RST);

	regmap_clear_bits(dcif->regmap, DCIF_DISP_CTRL, DCIF_DISP_CTRL_AXI_RD_HOLD);
}

static void dcif_crtc_atomic_destroy_state(struct drm_crtc *crtc,
					   struct drm_crtc_state *state)
{
	__drm_atomic_helper_crtc_destroy_state(state);
	kfree(to_dcif_crtc_state(state));
}

static struct drm_crtc_state *dcif_crtc_atomic_create_state(struct drm_crtc *crtc)
{
	struct dcif_crtc_state *state;

	state = kzalloc_obj(*state, GFP_KERNEL);
	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_crtc_state_init(&state->base, crtc);

	return &state->base;
}

static struct drm_crtc_state *dcif_crtc_atomic_duplicate_state(struct drm_crtc *crtc)
{
	struct dcif_crtc_state *old = to_dcif_crtc_state(crtc->state);
	struct dcif_crtc_state *new;

	if (WARN_ON(!crtc->state))
		return NULL;

	new = kzalloc_obj(*new, GFP_KERNEL);
	if (!new)
		return NULL;

	__drm_atomic_helper_crtc_duplicate_state(crtc, &new->base);

	new->bus_format = old->bus_format;
	new->bus_flags = old->bus_flags;
	new->crc.source = old->crc.source;
	dcif_copy_roi(&old->crc.roi, &new->crc.roi);

	return &new->base;
}

static void dcif_crtc_mode_set_nofb(struct drm_crtc_state *crtc_state)
{
	struct dcif_crtc_state *dcif_crtc_state = to_dcif_crtc_state(crtc_state);
	struct drm_device *drm = crtc_state->crtc->dev;
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc_state->crtc);
	struct drm_display_mode *m = &crtc_state->adjusted_mode;

	dev_dbg(drm->dev, "Pixel clock: %dkHz\n", m->crtc_clock);
	dev_dbg(drm->dev, "Bridge bus_flags: 0x%08X\n", dcif_crtc_state->bus_flags);
	dev_dbg(drm->dev, "Mode flags: 0x%08X\n", m->flags);

	dcif_reset_block(dcif);

	dcif_set_bus_format(dcif, dcif_crtc_state->bus_format);

	dcif_set_mode(dcif, m, dcif_crtc_state->bus_flags);
}

static void dcif_crtc_queue_state_event(struct drm_crtc *crtc)
{
	struct drm_pending_vblank_event *event;

	scoped_guard(spinlock_irq, &crtc->dev->event_lock) {
		event = crtc->state->event;
		if (!event)
			return;

		crtc->state->event = NULL;

		if (drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, event);
		else
			drm_crtc_send_vblank_event(crtc, event);
	}
}

static struct drm_bridge *dcif_crtc_get_bridge(struct drm_crtc *crtc,
					       struct drm_crtc_state *crtc_state)
{
	struct drm_connector_state *conn_state;
	struct drm_encoder *encoder;
	struct drm_connector *conn;
	struct drm_bridge *bridge;
	int i;

	for_each_new_connector_in_state(crtc_state->state, conn, conn_state, i) {
		if (crtc != conn_state->crtc)
			continue;

		encoder = conn_state->best_encoder;

		bridge = drm_bridge_chain_get_first_bridge(encoder);
		if (bridge)
			return bridge;
	}

	return NULL;
}

static bool dcif_bus_format_supported(u32 bus_format)
{
	switch (bus_format) {
	case MEDIA_BUS_FMT_RGB565_1X16:
	case MEDIA_BUS_FMT_RGB888_1X24:
	case MEDIA_BUS_FMT_RBG888_1X24:
	case MEDIA_BUS_FMT_BGR888_1X24:
	case MEDIA_BUS_FMT_GBR888_1X24:
		return true;
	default:
		return false;
	}
}

static int dcif_crtc_query_output_bus_format(struct drm_crtc *crtc,
					     struct drm_crtc_state *crtc_state)
{
	struct dcif_crtc_state *dcif_state = to_dcif_crtc_state(crtc_state);
	struct drm_bridge_state *bridge_state;
	u32 bus_format;

	dcif_state->bus_format = MEDIA_BUS_FMT_RGB888_1X24;
	dcif_state->bus_flags = 0;

	struct drm_bridge *bridge __free(drm_bridge_put) = dcif_crtc_get_bridge(crtc, crtc_state);
	if (!bridge)
		return 0;

	bridge_state = drm_atomic_get_new_bridge_state(crtc_state->state, bridge);
	if (!bridge_state)
		return 0;

	/* Bridges not negotiating a bus format leave it unspecified: keep RGB888. */
	bus_format = bridge_state->input_bus_cfg.format;
	if (bus_format && bus_format != MEDIA_BUS_FMT_FIXED) {
		if (!dcif_bus_format_supported(bus_format))
			return -EINVAL;

		dcif_state->bus_format = bus_format;
	}
	dcif_state->bus_flags = bridge_state->input_bus_cfg.flags;

	return 0;
}

static void dcif_crtc_get_crc_roi(struct drm_crtc_state *crtc_state, struct drm_rect *roi)
{
	struct dcif_crtc_state *dcif_state = to_dcif_crtc_state(crtc_state);
	struct drm_display_mode *m = &crtc_state->adjusted_mode;

	if (dcif_state->crc.source == DCIF_CRC_SRC_FRAME)
		drm_rect_init(roi, 0, 0, m->hdisplay, m->vdisplay);
	else
		dcif_copy_roi(&dcif_state->crc.roi, roi);
}

static int dcif_crtc_check_crc_roi(struct drm_crtc_state *crtc_state)
{
	struct dcif_crtc_state *dcif_state = to_dcif_crtc_state(crtc_state);
	struct drm_display_mode *m = &crtc_state->adjusted_mode;
	struct drm_rect *roi = &dcif_state->crc.roi;

	if (!crtc_state->enable || dcif_state->crc.source != DCIF_CRC_SRC_FRAME_ROI)
		return 0;

	if (roi->x1 < 0 || roi->y1 < 0 || roi->x2 > m->hdisplay || roi->y2 > m->vdisplay)
		return -EINVAL;

	return 0;
}

static int dcif_crtc_atomic_check(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	bool enable_primary = crtc_state->plane_mask & drm_plane_mask(crtc->primary);
	int ret;

	if (crtc_state->active && !enable_primary)
		return -EINVAL;

	if (drm_atomic_crtc_needs_modeset(crtc_state)) {
		ret = dcif_crtc_query_output_bus_format(crtc, crtc_state);
		if (ret)
			return ret;
	}

	return dcif_crtc_check_crc_roi(crtc_state);
}

static void dcif_crtc_atomic_flush(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct drm_crtc_state *old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);
	struct dcif_crtc_state *old_dcif_crtc_state = to_dcif_crtc_state(old_crtc_state);
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct dcif_crtc_state *dcif_crtc_state = to_dcif_crtc_state(crtc_state);
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc);

	dcif_shadow_load_enable(dcif);

	dcif_crtc_queue_state_event(crtc);

	if (drm_atomic_crtc_needs_modeset(crtc_state))
		return;

	if (dcif->has_crc &&
	    (disable_dcif_crc_needed(dcif_crtc_state, old_dcif_crtc_state) ||
	     update_dcif_crc_needed(dcif_crtc_state, old_dcif_crtc_state)))
		dcif_crc_source_disable(dcif, 0);

	if (dcif->has_crc &&
	    (enable_dcif_crc_needed(dcif_crtc_state, old_dcif_crtc_state) ||
	     update_dcif_crc_needed(dcif_crtc_state, old_dcif_crtc_state))) {
		struct drm_rect roi;

		dcif_crtc_get_crc_roi(crtc_state, &roi);
		dcif_crc_source_enable(dcif, dcif_crtc_state->crc.source, &roi, 0);
	}
}

static void dcif_crtc_atomic_enable(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct dcif_crtc_state *dcif_crtc_state = to_dcif_crtc_state(crtc_state);
	struct drm_display_mode *adj = &crtc_state->adjusted_mode;
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc);
	struct drm_device *drm = crtc->dev;
	int ret;

	dev_dbg(drm->dev, "mode " DRM_MODE_FMT "\n", DRM_MODE_ARG(adj));

	/* enable power when we start to set mode for CRTC */
	ret = pm_runtime_resume_and_get(drm->dev);
	if (ret < 0) {
		drm_err(drm, "failed to resume DCIF, ret = %d\n", ret);
		return;
	}
	dcif->crtc_pm_enabled = true;

	dcif_crtc_mode_set_nofb(crtc_state);

	drm_crtc_vblank_on(crtc);

	dcif_enable_plane_panic(dcif);
	dcif_enable_controller(dcif);

	if (dcif->has_crc && dcif_crtc_state->crc.source != DCIF_CRC_SRC_NONE) {
		struct drm_rect roi;

		dcif_crtc_get_crc_roi(crtc_state, &roi);
		dcif_crc_source_enable(dcif, dcif_crtc_state->crc.source, &roi, 0);
	}
}

static void dcif_crtc_atomic_disable(struct drm_crtc *crtc,
				     struct drm_atomic_commit *state)
{
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc);
	struct drm_device *drm = crtc->dev;

	if (dcif->has_crc)
		dcif_crc_source_disable(dcif, 0);

	dcif_disable_controller(dcif);
	dcif_disable_plane_panic(dcif);

	drm_crtc_vblank_off(crtc);

	if (dcif->crtc_pm_enabled) {
		dcif->crtc_pm_enabled = false;
		pm_runtime_put_sync(drm->dev);
	}

	scoped_guard(spinlock_irq, &crtc->dev->event_lock) {
		if (crtc->state->event && !crtc->state->active) {
			drm_crtc_send_vblank_event(crtc, crtc->state->event);
			crtc->state->event = NULL;
		}
	}
}

static const struct drm_crtc_helper_funcs dcif_crtc_helper_funcs = {
	.mode_valid	= dcif_crtc_mode_valid,
	.atomic_check	= dcif_crtc_atomic_check,
	.atomic_flush	= dcif_crtc_atomic_flush,
	.atomic_enable	= dcif_crtc_atomic_enable,
	.atomic_disable	= dcif_crtc_atomic_disable,
};

static int dcif_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc);
	int domain = dcif->cpu_domain;

	regmap_write(dcif->regmap, DCIF_IS0(domain), DCIF_INT0_VS_BLANK);
	regmap_set_bits(dcif->regmap, DCIF_IE0(domain), DCIF_INT0_VS_BLANK);

	return 0;
}

static void dcif_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct dcif_dev *dcif = crtc_to_dcif_dev(crtc);
	int domain = dcif->cpu_domain;

	/* Disable and clear VS_BLANK IRQ */
	regmap_clear_bits(dcif->regmap, DCIF_IE0(domain), DCIF_INT0_VS_BLANK);
	regmap_write(dcif->regmap, DCIF_IS0(domain), DCIF_INT0_VS_BLANK);
}

static const struct drm_crtc_funcs dcif_crtc_funcs = {
	.destroy		= drm_crtc_cleanup,
	.set_config		= drm_atomic_helper_set_config,
	.page_flip		= drm_atomic_helper_page_flip,
	.atomic_create_state	= dcif_crtc_atomic_create_state,
	.atomic_duplicate_state	= dcif_crtc_atomic_duplicate_state,
	.atomic_destroy_state	= dcif_crtc_atomic_destroy_state,
	.enable_vblank		= dcif_crtc_enable_vblank,
	.disable_vblank		= dcif_crtc_disable_vblank,
	.set_crc_source		= dcif_crc_source_set,
	.verify_crc_source	= dcif_crc_source_verify,
};

irqreturn_t dcif_irq_handler(int irq, void *data)
{
	struct drm_device *drm = data;
	struct dcif_dev *dcif = to_dcif_dev(drm);
	int domain = dcif->cpu_domain;
	u32 enabled0, enabled1;
	u32 stat0, stat1, crc;
	u32 panic;

	regmap_read(dcif->regmap, DCIF_IE0(domain), &enabled0);
	regmap_read(dcif->regmap, DCIF_IE1(domain), &enabled1);
	regmap_read(dcif->regmap, DCIF_IS0(domain), &stat0);
	regmap_read(dcif->regmap, DCIF_IS1(domain), &stat1);
	regmap_write(dcif->regmap, DCIF_IS0(domain), stat0);
	regmap_write(dcif->regmap, DCIF_IS1(domain), stat1);

	if (enabled0 & stat0 & DCIF_INT0_VS_BLANK) {
		drm_crtc_handle_vblank(&dcif->crtc);

		scoped_guard(spinlock_irqsave, &drm->event_lock) {
			if (dcif->crc_is_enabled) {
				regmap_read(dcif->regmap, DCIF_CRC_VAL_R(0), &crc);
				drm_crtc_add_crc_entry(&dcif->crtc, false, 0, &crc);
				dev_dbg(drm->dev, "crc=0x%x\n",  crc);
			}
		}
	}

	panic = enabled1 & stat1 & (DCIF_INT1_FIFO_PANIC0 | DCIF_INT1_FIFO_PANIC1);
	if (panic)
		dev_dbg_ratelimited(drm->dev, "FIFO panic on %s\n",
				    panic == (DCIF_INT1_FIFO_PANIC0 | DCIF_INT1_FIFO_PANIC1) ?
				    "layers 0 & 1" : panic == DCIF_INT1_FIFO_PANIC0 ? "layer 0" :
				    "layer 1");

	if (!(enabled0 & stat0) && !(enabled1 & stat1))
		return IRQ_NONE;

	return IRQ_HANDLED;
}

int dcif_crtc_init(struct dcif_dev *dcif)
{
	int ret;

	ret = dcif_plane_init(dcif);
	if (ret)
		return ret;

	drm_crtc_helper_add(&dcif->crtc, &dcif_crtc_helper_funcs);
	ret = drm_crtc_init_with_planes(&dcif->drm, &dcif->crtc, &dcif->planes.primary, NULL,
					&dcif_crtc_funcs, NULL);
	if (ret) {
		drm_err(&dcif->drm, "failed to initialize CRTC: %d\n", ret);
		return ret;
	}

	return 0;
}
