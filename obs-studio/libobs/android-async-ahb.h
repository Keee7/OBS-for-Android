/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <android/hardware_buffer.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "obs-internal.h"

/* Unified single-AHB (R8G8B8A8_UNORM) layout table for non-packed-422 async video frames.
 * Packed 4:2:2 (YUY2/UYVY/YVYU) already uses tex[0] directly as (W+1)/2 x H GS_RGBA. */
static inline bool android_async_ahb_layout(enum video_format format, bool full_range, uint8_t trc, uint32_t cx,
					    uint32_t cy, uint32_t *ahb_w, uint32_t *ahb_h, const char **tech_out)
{
	if (!cx || !cy)
		return false;

	switch (format) {
	case VIDEO_FORMAT_NV12:
		if ((trc != VIDEO_TRC_DEFAULT && trc != VIDEO_TRC_SRGB) || (cx % 8) != 0 || (cy % 4) != 0)
			return false;
		*ahb_w = cx / 2;
		*ahb_h = (cy * 3) / 4;
		*tech_out = "NV12_Reverse_RawRGBA";
		return true;

	case VIDEO_FORMAT_I420:
		if ((trc != VIDEO_TRC_DEFAULT && trc != VIDEO_TRC_SRGB) || (cx % 8) != 0 || (cy % 4) != 0)
			return false;
		*ahb_w = cx / 2;
		*ahb_h = (cy * 3) / 4;
		*tech_out = "I420_Reverse_RawRGBA";
		return true;

	case VIDEO_FORMAT_I422:
		if ((cx % 8) != 0 || (cy % 2) != 0)
			return false;
		*ahb_w = cx / 2;
		*ahb_h = cy;
		*tech_out = "I422_Reverse_RawRGBA";
		return true;

	case VIDEO_FORMAT_I444:
		if ((cx % 4) != 0 || (cy % 4) != 0)
			return false;
		*ahb_w = cx;
		*ahb_h = (cy * 3) / 4;
		*tech_out = "I444_Reverse_RawRGBA";
		return true;

	case VIDEO_FORMAT_P010:
		if ((cx % 4) != 0 || (cy % 4) != 0)
			return false;
		*ahb_w = cx;
		*ahb_h = (cy * 3) / 4;
		if (trc == VIDEO_TRC_PQ)
			*tech_out = "P010_PQ_2020_709_Reverse_RawRGBA";
		else if (trc == VIDEO_TRC_HLG)
			*tech_out = "P010_HLG_2020_709_Reverse_RawRGBA";
		else
			*tech_out = "P010_SRGB_Reverse_RawRGBA";
		return true;

	case VIDEO_FORMAT_Y800:
		if ((cx % 8) != 0 || (cy % 2) != 0)
			return false;
		*ahb_w = cx / 2;
		*ahb_h = cy / 2;
		*tech_out = full_range ? "Y800_Full_RawRGBA" : "Y800_Limited_RawRGBA";
		return true;

	case VIDEO_FORMAT_BGR3:
		if ((cx % 4) != 0 || (cy % 2) != 0)
			return false;
		*ahb_w = (cx * 3) / 2;
		*ahb_h = cy / 2;
		*tech_out = full_range ? "BGR3_Full_RawRGBA" : "BGR3_Limited_RawRGBA";
		return true;

	case VIDEO_FORMAT_RGBA:
		if ((cx % 4) != 0)
			return false;
		*ahb_w = cx;
		*ahb_h = cy;
		*tech_out = full_range ? "RGBA_Full_RawRGBA" : "RGBA_Limited_RawRGBA";
		return true;

	case VIDEO_FORMAT_BGRA:
		if ((cx % 4) != 0)
			return false;
		*ahb_w = cx;
		*ahb_h = cy;
		*tech_out = full_range ? "BGRA_Full_RawRGBA" : "BGRA_Limited_RawRGBA";
		return true;

	case VIDEO_FORMAT_BGRX:
		if ((cx % 4) != 0)
			return false;
		*ahb_w = cx;
		*ahb_h = cy;
		*tech_out = full_range ? "BGRX_Full_RawRGBA" : "BGRX_Limited_RawRGBA";
		return true;

	default:
		return false;
	}
}

static inline void android_async_ahb_populate_planes(enum video_format format, uint32_t w, uint32_t h, uint8_t *base,
						     uint8_t *data[MAX_AV_PLANES], uint32_t linesize[MAX_AV_PLANES])
{
	const size_t y_size = (size_t)w * (size_t)h;
	data[0] = base;
	data[1] = NULL;
	data[2] = NULL;

	switch (format) {
	case VIDEO_FORMAT_NV12:
		linesize[0] = w;
		linesize[1] = w;
		data[1] = base + y_size;
		break;

	case VIDEO_FORMAT_P010:
		linesize[0] = w * 2;
		linesize[1] = w * 2;
		data[1] = base + y_size * 2;
		break;

	case VIDEO_FORMAT_I420:
		linesize[0] = w;
		linesize[1] = w / 2;
		linesize[2] = w / 2;
		data[1] = base + y_size;
		data[2] = base + y_size + (y_size / 4);
		break;

	case VIDEO_FORMAT_I422:
		linesize[0] = w;
		linesize[1] = w / 2;
		linesize[2] = w / 2;
		data[1] = base + y_size;
		data[2] = base + y_size + (y_size / 2);
		break;

	case VIDEO_FORMAT_I444:
		linesize[0] = w;
		linesize[1] = w;
		linesize[2] = w;
		data[1] = base + y_size;
		data[2] = base + y_size * 2;
		break;

	case VIDEO_FORMAT_Y800:
		linesize[0] = w;
		break;

	case VIDEO_FORMAT_BGR3:
		linesize[0] = w * 3;
		break;

	case VIDEO_FORMAT_RGBA:
	case VIDEO_FORMAT_BGRA:
	case VIDEO_FORMAT_BGRX:
		linesize[0] = w * 4;
		break;

	default:
		break;
	}
}

static inline enum gs_color_format android_async_ahb_unorm_format(enum video_format format,
								  enum gs_color_format fallback)
{
	switch (format) {
	case VIDEO_FORMAT_RGBA:
		return GS_RGBA_UNORM;
	case VIDEO_FORMAT_BGRA:
		return GS_BGRA_UNORM;
	case VIDEO_FORMAT_BGRX:
		return GS_BGRX_UNORM;
	default:
		return fallback;
	}
}

static inline void android_async_ahb_clear_planes(struct obs_source_frame *frame)
{
	frame->data[0] = NULL;
	frame->data[1] = NULL;
	frame->data[2] = NULL;
}

static inline bool android_async_ahb_upload_cpu_fallback(gs_texture_t *tex[MAX_AV_PLANES],
							 const struct obs_source_frame *frame)
{
	void *vaddr = NULL;
	if (AHardwareBuffer_lock((AHardwareBuffer *)frame->android_ahb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL,
				 &vaddr) != 0 ||
	    !vaddr)
		return false;

	uint8_t *planes[MAX_AV_PLANES] = {0};
	uint32_t linesizes[MAX_AV_PLANES] = {0};
	linesizes[0] = frame->linesize[0];
	android_async_ahb_populate_planes(frame->format, frame->width, frame->height, (uint8_t *)vaddr, planes,
					  linesizes);
	bool ok = true;
	for (size_t c = 0; c < 3; c++) {
		if (tex[c] && planes[c]) {
			gs_texture_set_image(tex[c], planes[c], linesizes[c], false);
			if (gs_android_texture_last_upload_failed(tex[c]))
				ok = false;
		}
	}
	AHardwareBuffer_unlock((AHardwareBuffer *)frame->android_ahb, NULL);
	return ok;
}

#endif /* __ANDROID__ */
