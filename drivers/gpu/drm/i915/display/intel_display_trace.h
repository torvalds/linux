/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright © 2021 Intel Corporation
 */

#undef TRACE_SYSTEM
#ifdef I915
#define TRACE_SYSTEM i915
#else
#define TRACE_SYSTEM xe
#endif

#if !defined(__INTEL_DISPLAY_TRACE_H__) || defined(TRACE_HEADER_MULTI_READ)
#define __INTEL_DISPLAY_TRACE_H__

#include <linux/string.h>
#include <linux/string_helpers.h>
#include <linux/types.h>
#include <linux/tracepoint.h>

#include "intel_crtc.h"
#include "intel_display_core.h"
#include "intel_display_limits.h"
#include "intel_display_types.h"
#include "intel_dsb.h"
#include "intel_flipq.h"
#include "intel_vblank.h"

#define __dev_name_display(display) dev_name((display)->drm->dev)
#define __dev_name_drm(obj) dev_name((obj)->dev->dev)
#define __dev_name_kms(obj) dev_name((obj)->base.dev->dev)

/*
 * Using identifiers from enum pipe in TP_printk() will confuse tools that
 * parse /sys/kernel/debug/tracing/{xe,i915}/<event>/format. So we use CPP
 * macros instead.
 */
#define _TRACE_PIPE_A	0
#define _TRACE_PIPE_B	1
#define _TRACE_PIPE_C	2
#define _TRACE_PIPE_D	3

/*
 * FIXME: Several TP_printk() calls below display frame and scanline numbers for
 * all possible pipes (regardless of whether they are available) and that is
 * done with a constant format string. A better approach would be to generate
 * that info dynamically based on available pipes, but, while we do not have
 * that implemented yet, let's assert that the constant format string indeed
 * covers all possible pipes.
 */
static_assert(I915_MAX_PIPES - 1 == _TRACE_PIPE_D);

#define _PIPES_FRAME_AND_SCANLINE_FMT		\
	"pipe A: frame=%u, scanline=%u"		\
	", pipe B: frame=%u, scanline=%u"	\
	", pipe C: frame=%u, scanline=%u"	\
	", pipe D: frame=%u, scanline=%u"

#define _PIPES_FRAME_AND_SCANLINE_VALUES					\
	__entry->frame[_TRACE_PIPE_A], __entry->scanline[_TRACE_PIPE_A]		\
	, __entry->frame[_TRACE_PIPE_B], __entry->scanline[_TRACE_PIPE_B]	\
	, __entry->frame[_TRACE_PIPE_C], __entry->scanline[_TRACE_PIPE_C]	\
	, __entry->frame[_TRACE_PIPE_D], __entry->scanline[_TRACE_PIPE_D]

/*
 * Paranoid sanity check that at least the enumeration starts at the
 * same value as _TRACE_PIPE_A.
 */
static_assert(PIPE_A == _TRACE_PIPE_A);

TRACE_EVENT(intel_pipe_enable,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __array(u32, frame, I915_MAX_PIPES)
			     __array(u32, scanline, I915_MAX_PIPES)
			     __field(char, pipe_name)
			     ),
	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(crtc);
			   struct intel_crtc *it__;
			   __assign_str(dev);
			   memset(__entry->frame, 0,
				  sizeof(__entry->frame[0]) * I915_MAX_PIPES);
			   memset(__entry->scanline, 0,
				  sizeof(__entry->scanline[0]) * I915_MAX_PIPES);
			   for_each_intel_crtc(display, it__) {
				   __entry->frame[it__->pipe] = intel_crtc_get_vblank_counter(it__);
				   __entry->scanline[it__->pipe] = intel_get_crtc_scanline(it__);
			   }
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   ),

	    TP_printk("dev %s, pipe %c enable, " _PIPES_FRAME_AND_SCANLINE_FMT,
		      __get_str(dev), __entry->pipe_name, _PIPES_FRAME_AND_SCANLINE_VALUES)
);

TRACE_EVENT(intel_pipe_disable,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __array(u32, frame, I915_MAX_PIPES)
			     __array(u32, scanline, I915_MAX_PIPES)
			     __field(char, pipe_name)
			     ),

	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(crtc);
			   struct intel_crtc *it__;
			   __assign_str(dev);
			   memset(__entry->frame, 0,
				  sizeof(__entry->frame[0]) * I915_MAX_PIPES);
			   memset(__entry->scanline, 0,
				  sizeof(__entry->scanline[0]) * I915_MAX_PIPES);
			   for_each_intel_crtc(display, it__) {
				   __entry->frame[it__->pipe] = intel_crtc_get_vblank_counter(it__);
				   __entry->scanline[it__->pipe] = intel_get_crtc_scanline(it__);
			   }
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   ),

	    TP_printk("dev %s, pipe %c disable, " _PIPES_FRAME_AND_SCANLINE_FMT,
		      __get_str(dev), __entry->pipe_name, _PIPES_FRAME_AND_SCANLINE_VALUES)
);

TRACE_EVENT(intel_crtc_flip_done,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_pipe_crc,
	    TP_PROTO(struct intel_crtc *crtc, const u32 *crcs),
	    TP_ARGS(crtc, crcs),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __array(u32, crcs, 5)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   memcpy(__entry->crcs, crcs, sizeof(__entry->crcs));
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u crc=%08x %08x %08x %08x %08x",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->crcs[0], __entry->crcs[1],
		      __entry->crcs[2], __entry->crcs[3],
		      __entry->crcs[4])
);

TRACE_EVENT(intel_cpu_fifo_underrun,
	    TP_PROTO(struct intel_display *display, enum pipe pipe),
	    TP_ARGS(display, pipe),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_display(display))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display, pipe);
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_pch_fifo_underrun,
	    TP_PROTO(struct intel_display *display, enum pipe pch_transcoder),
	    TP_ARGS(display, pch_transcoder),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_display(display))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   enum pipe pipe = pch_transcoder;
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display, pipe);
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pch transcoder %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_memory_cxsr,
	    TP_PROTO(struct intel_display *display, bool old, bool new),
	    TP_ARGS(display, old, new),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_display(display))
			     __array(u32, frame, I915_MAX_PIPES)
			     __array(u32, scanline, I915_MAX_PIPES)
			     __field(bool, old)
			     __field(bool, new)
			     ),

	    TP_fast_assign(
			   struct intel_crtc *crtc;
			   __assign_str(dev);
			   memset(__entry->frame, 0,
				  sizeof(__entry->frame[0]) * I915_MAX_PIPES);
			   memset(__entry->scanline, 0,
				  sizeof(__entry->scanline[0]) * I915_MAX_PIPES);
			   for_each_intel_crtc(display, crtc) {
				   __entry->frame[crtc->pipe] = intel_crtc_get_vblank_counter(crtc);
				   __entry->scanline[crtc->pipe] = intel_get_crtc_scanline(crtc);
			   }
			   __entry->old = old;
			   __entry->new = new;
			   ),

	    TP_printk("dev %s, cxsr %s->%s, " _PIPES_FRAME_AND_SCANLINE_FMT,
		      __get_str(dev), str_on_off(__entry->old), str_on_off(__entry->new),
		      _PIPES_FRAME_AND_SCANLINE_VALUES)
);

TRACE_EVENT(g4x_wm,
	    TP_PROTO(struct intel_crtc *crtc, const struct g4x_wm_values *wm),
	    TP_ARGS(crtc, wm),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u16, primary)
			     __field(u16, sprite)
			     __field(u16, cursor)
			     __field(u16, sr_plane)
			     __field(u16, sr_cursor)
			     __field(u16, sr_fbc)
			     __field(u16, hpll_plane)
			     __field(u16, hpll_cursor)
			     __field(u16, hpll_fbc)
			     __field(bool, cxsr)
			     __field(bool, hpll)
			     __field(bool, fbc)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->primary = wm->pipe[crtc->pipe].plane[PLANE_PRIMARY];
			   __entry->sprite = wm->pipe[crtc->pipe].plane[PLANE_SPRITE0];
			   __entry->cursor = wm->pipe[crtc->pipe].plane[PLANE_CURSOR];
			   __entry->sr_plane = wm->sr.plane;
			   __entry->sr_cursor = wm->sr.cursor;
			   __entry->sr_fbc = wm->sr.fbc;
			   __entry->hpll_plane = wm->hpll.plane;
			   __entry->hpll_cursor = wm->hpll.cursor;
			   __entry->hpll_fbc = wm->hpll.fbc;
			   __entry->cxsr = wm->cxsr;
			   __entry->hpll = wm->hpll_en;
			   __entry->fbc = wm->fbc_en;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u, wm %d/%d/%d, sr %s/%d/%d/%d, hpll %s/%d/%d/%d, fbc %s",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->primary, __entry->sprite, __entry->cursor,
		      str_yes_no(__entry->cxsr), __entry->sr_plane, __entry->sr_cursor, __entry->sr_fbc,
		      str_yes_no(__entry->hpll), __entry->hpll_plane, __entry->hpll_cursor, __entry->hpll_fbc,
		      str_yes_no(__entry->fbc))
);

TRACE_EVENT(vlv_wm,
	    TP_PROTO(struct intel_crtc *crtc, const struct vlv_wm_values *wm),
	    TP_ARGS(crtc, wm),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, level)
			     __field(u32, cxsr)
			     __field(u32, primary)
			     __field(u32, sprite0)
			     __field(u32, sprite1)
			     __field(u32, cursor)
			     __field(u32, sr_plane)
			     __field(u32, sr_cursor)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->level = wm->level;
			   __entry->cxsr = wm->cxsr;
			   __entry->primary = wm->pipe[crtc->pipe].plane[PLANE_PRIMARY];
			   __entry->sprite0 = wm->pipe[crtc->pipe].plane[PLANE_SPRITE0];
			   __entry->sprite1 = wm->pipe[crtc->pipe].plane[PLANE_SPRITE1];
			   __entry->cursor = wm->pipe[crtc->pipe].plane[PLANE_CURSOR];
			   __entry->sr_plane = wm->sr.plane;
			   __entry->sr_cursor = wm->sr.cursor;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u, level=%d, cxsr=%d, wm %d/%d/%d/%d, sr %d/%d",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->level, __entry->cxsr,
		      __entry->primary, __entry->sprite0, __entry->sprite1, __entry->cursor,
		      __entry->sr_plane, __entry->sr_cursor)
);

TRACE_EVENT(vlv_fifo_size,
	    TP_PROTO(struct intel_crtc *crtc, u32 sprite0_start, u32 sprite1_start, u32 fifo_size),
	    TP_ARGS(crtc, sprite0_start, sprite1_start, fifo_size),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, sprite0_start)
			     __field(u32, sprite1_start)
			     __field(u32, fifo_size)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->sprite0_start = sprite0_start;
			   __entry->sprite1_start = sprite1_start;
			   __entry->fifo_size = fifo_size;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u, %d/%d/%d",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->sprite0_start, __entry->sprite1_start, __entry->fifo_size)
);

TRACE_EVENT(intel_plane_async_flip,
	    TP_PROTO(struct intel_plane *plane, struct intel_crtc *crtc, bool async_flip),
	    TP_ARGS(plane, crtc, async_flip),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(bool, async_flip)
			     __string(name, plane->base.name)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->async_flip = async_flip;
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u, async_flip=%s",
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline, str_yes_no(__entry->async_flip))
);

TRACE_EVENT(intel_plane_update_noarm,
	    TP_PROTO(const struct intel_plane_state *plane_state, struct intel_crtc *crtc),
	    TP_ARGS(plane_state, crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_drm(plane_state->uapi.plane))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, format)
			     __array(int, src, 4)
			     __array(int, dst, 4)
			     __string(name, plane_state->uapi.plane->name)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->format = plane_state->hw.fb->format->format;
			   memcpy(__entry->src, &plane_state->uapi.src, sizeof(__entry->src));
			   memcpy(__entry->dst, &plane_state->uapi.dst, sizeof(__entry->dst));
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u, format=%p4cc, " DRM_RECT_FP_FMT " -> " DRM_RECT_FMT,
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline, &__entry->format,
		      DRM_RECT_FP_ARG((const struct drm_rect *)__entry->src),
		      DRM_RECT_ARG((const struct drm_rect *)__entry->dst))
);

TRACE_EVENT(intel_plane_update_arm,
	    TP_PROTO(const struct intel_plane_state *plane_state, struct intel_crtc *crtc),
	    TP_ARGS(plane_state, crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_drm(plane_state->uapi.plane))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, format)
			     __array(int, src, 4)
			     __array(int, dst, 4)
			     __string(name, plane_state->uapi.plane->name)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->format = plane_state->hw.fb->format->format;
			   memcpy(__entry->src, &plane_state->uapi.src, sizeof(__entry->src));
			   memcpy(__entry->dst, &plane_state->uapi.dst, sizeof(__entry->dst));
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u, format=%p4cc, " DRM_RECT_FP_FMT " -> " DRM_RECT_FMT,
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline, &__entry->format,
		      DRM_RECT_FP_ARG((const struct drm_rect *)__entry->src),
		      DRM_RECT_ARG((const struct drm_rect *)__entry->dst))
);

TRACE_EVENT(intel_plane_disable_arm,
	    TP_PROTO(struct intel_plane *plane, struct intel_crtc *crtc),
	    TP_ARGS(plane, crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __string(name, plane->base.name)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_plane_scaler_update_arm,
	    TP_PROTO(struct intel_plane *plane,
		     int scaler_id, int x, int y, int w, int h),
	    TP_ARGS(plane, scaler_id, x, y, w, h),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __field(char, pipe_name)
			     __field(int, scaler_id)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(int, x)
			     __field(int, y)
			     __field(int, w)
			     __field(int, h)
			     __string(name, plane->base.name)
			     ),

	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(plane);
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display, plane->pipe);
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->scaler_id = scaler_id;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->x = x;
			   __entry->y = y;
			   __entry->w = w;
			   __entry->h = h;
			   ),

	    TP_printk("dev %s, pipe %c, scaler %d, plane %s, frame=%u, scanline=%u, " DRM_RECT_FMT,
		      __get_str(dev), __entry->pipe_name, __entry->scaler_id,
		      __get_str(name), __entry->frame, __entry->scanline,
		      __entry->w, __entry->h, __entry->x, __entry->y)
);

TRACE_EVENT(intel_pipe_scaler_update_arm,
	    TP_PROTO(struct intel_crtc *crtc, int scaler_id,
		     int x, int y, int w, int h),
	    TP_ARGS(crtc, scaler_id, x, y, w, h),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(int, scaler_id)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(int, x)
			     __field(int, y)
			     __field(int, w)
			     __field(int, h)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->scaler_id = scaler_id;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->x = x;
			   __entry->y = y;
			   __entry->w = w;
			   __entry->h = h;
			   ),

	    TP_printk("dev %s, pipe %c, scaler %d frame=%u, scanline=%u, " DRM_RECT_FMT,
		      __get_str(dev), __entry->pipe_name, __entry->scaler_id,
		      __entry->frame, __entry->scanline,
		      __entry->w, __entry->h, __entry->x, __entry->y)
);

TRACE_EVENT(intel_scaler_disable_arm,
	    TP_PROTO(struct intel_crtc *crtc, int scaler_id),
	    TP_ARGS(crtc, scaler_id),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(int, scaler_id)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->scaler_id = scaler_id;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, scaler %d, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __entry->scaler_id,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_fbc_activate,
	    TP_PROTO(struct intel_plane *plane),
	    TP_ARGS(plane),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __string(name, plane->base.name)
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(plane->base.dev);
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display,
									 plane->pipe);
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_fbc_deactivate,
	    TP_PROTO(struct intel_plane *plane),
	    TP_ARGS(plane),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __string(name, plane->base.name)
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(plane->base.dev);
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display,
									 plane->pipe);
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_fbc_nuke,
	    TP_PROTO(struct intel_plane *plane),
	    TP_ARGS(plane),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(plane))
			     __string(name, plane->base.name)
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   struct intel_display *display = to_intel_display(plane->base.dev);
			   struct intel_crtc *crtc = intel_crtc_for_pipe(display,
									 plane->pipe);
			   __assign_str(dev);
			   __assign_str(name);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, %s, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __get_str(name),
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_dsb_commit,
	    TP_PROTO(struct intel_crtc *crtc, enum intel_dsb_id dsb_id),
	    TP_ARGS(crtc, dsb_id),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, dsb_id)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->dsb_id = dsb_id;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, DSB %d, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __entry->dsb_id,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_dsb_done,
	    TP_PROTO(struct intel_crtc *crtc, enum intel_dsb_id dsb_id),
	    TP_ARGS(crtc, dsb_id),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, dsb_id)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->dsb_id = dsb_id;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, DSB %d, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name, __entry->dsb_id,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_flipq_add,
	    TP_PROTO(struct intel_crtc *crtc,
		     enum intel_flipq_id flipq_id,
		     enum intel_dsb_id dsb_id,
		     u32 pts, u32 curr_pts),
	    TP_ARGS(crtc, flipq_id, dsb_id, pts, curr_pts),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, flipq_id)
			     __field(u32, dsb_id)
			     __field(u32, pts)
			     __field(u32, curr_pts)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->flipq_id = flipq_id;
			   __entry->dsb_id = dsb_id;
			   __entry->pts = pts;
			   __entry->curr_pts = curr_pts;
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, FQ %d, DSB %d, PTS %u, current PTS %u, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->flipq_id, __entry->dsb_id,
		      __entry->pts, __entry->curr_pts,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_flipq_done,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_crtc_vblank_work_start,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_crtc_vblank_work_end,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_pipe_update_start,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, min)
			     __field(u32, max)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = intel_crtc_get_vblank_counter(crtc);
			   __entry->scanline = intel_get_crtc_scanline(crtc);
			   __entry->min = crtc->debug.min_vbl;
			   __entry->max = crtc->debug.max_vbl;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u, min=%u, max=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->min, __entry->max)
);

TRACE_EVENT(intel_pipe_update_vblank_evaded,
	    TP_PROTO(struct intel_crtc *crtc),
	    TP_ARGS(crtc),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     __field(u32, min)
			     __field(u32, max)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = crtc->debug.start_vbl_count;
			   __entry->scanline = crtc->debug.scanline_start;
			   __entry->min = crtc->debug.min_vbl;
			   __entry->max = crtc->debug.max_vbl;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u, min=%u, max=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline,
		      __entry->min, __entry->max)
);

TRACE_EVENT(intel_pipe_update_end,
	    TP_PROTO(struct intel_crtc *crtc, u32 frame, int scanline_end),
	    TP_ARGS(crtc, frame, scanline_end),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_kms(crtc))
			     __field(char, pipe_name)
			     __field(u32, frame)
			     __field(u32, scanline)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->pipe_name = pipe_name(crtc->pipe);
			   __entry->frame = frame;
			   __entry->scanline = scanline_end;
			   ),

	    TP_printk("dev %s, pipe %c, frame=%u, scanline=%u",
		      __get_str(dev), __entry->pipe_name,
		      __entry->frame, __entry->scanline)
);

TRACE_EVENT(intel_frontbuffer_invalidate,
	    TP_PROTO(struct intel_display *display,
		     unsigned int frontbuffer_bits, unsigned int origin),
	    TP_ARGS(display, frontbuffer_bits, origin),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_display(display))
			     __field(unsigned int, frontbuffer_bits)
			     __field(unsigned int, origin)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->frontbuffer_bits = frontbuffer_bits;
			   __entry->origin = origin;
			   ),

	    TP_printk("dev %s, frontbuffer_bits=0x%08x, origin=%u",
		      __get_str(dev), __entry->frontbuffer_bits, __entry->origin)
);

TRACE_EVENT(intel_frontbuffer_flush,
	    TP_PROTO(struct intel_display *display,
		     unsigned int frontbuffer_bits, unsigned int origin),
	    TP_ARGS(display, frontbuffer_bits, origin),

	    TP_STRUCT__entry(
			     __string(dev, __dev_name_display(display))
			     __field(unsigned int, frontbuffer_bits)
			     __field(unsigned int, origin)
			     ),

	    TP_fast_assign(
			   __assign_str(dev);
			   __entry->frontbuffer_bits = frontbuffer_bits;
			   __entry->origin = origin;
			   ),

	    TP_printk("dev %s, frontbuffer_bits=0x%08x, origin=%u",
		      __get_str(dev), __entry->frontbuffer_bits, __entry->origin)
);

TRACE_EVENT(intel_reg_rw,
	TP_PROTO(bool write, intel_reg_t reg, u32 val, int len),

	TP_ARGS(write, reg, val, len),

	TP_STRUCT__entry(
		__field(u32, val)
		__field(u32, reg)
		__field(u16, write)
		__field(u16, len)
		),

	TP_fast_assign(
		__entry->val = val;
		__entry->reg = intel_reg_offset(reg);
		__entry->write = write;
		__entry->len = len;
		),

	TP_printk("%5s reg=0x%x, len=%d, val=0x%0*x",
		  __entry->write ? "write" : "read",
		  __entry->reg, __entry->len,
		  __entry->len * 2, __entry->val)
);

#endif /* __INTEL_DISPLAY_TRACE_H__ */

/* This part must be outside protection */
#undef TRACE_INCLUDE_PATH
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_PATH ../../drivers/gpu/drm/i915/display
#define TRACE_INCLUDE_FILE intel_display_trace
#include <trace/define_trace.h>
