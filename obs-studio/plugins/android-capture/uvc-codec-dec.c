/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "uvc-codec-dec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ANDROID__
#include <android/api-level.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <util/base.h>
#endif

#define COLOR_FORMAT_YUV420_PLANAR 19
#define COLOR_FORMAT_YUV420_SEMIPLANAR 21
#define COLOR_FORMAT_P010 54
#define COLOR_FORMAT_I010 58

static uint32_t required_ps_mask(enum uvc_codec_kind kind)
{
	if (kind == UVC_CODEC_HEVC)
		return UVC_H26X_NAL_VPS | UVC_H26X_NAL_SPS | UVC_H26X_NAL_PPS;
	return UVC_H26X_NAL_SPS | UVC_H26X_NAL_PPS;
}

uint32_t uvc_h26x_scan_nal_flags(const uint8_t *data, size_t len, enum uvc_codec_kind codec)
{
	uint32_t flags = 0;
	const uint32_t done_mask = required_ps_mask(codec) | UVC_H26X_NAL_IDR;
	if (!data || len < 4)
		return 0;

	size_t i = 0;
	while (i + 3 < len) {
		size_t sc_len = 0;
		if (data[i] == 0 && data[i + 1] == 0) {
			if (data[i + 2] == 1)
				sc_len = 3;
			else if (i + 4 < len && data[i + 2] == 0 && data[i + 3] == 1)
				sc_len = 4;
		}
		if (sc_len > 0) {
			const size_t nal_pos = i + sc_len;
			if (nal_pos < len) {
				if (codec == UVC_CODEC_H264) {
					const uint8_t t = data[nal_pos] & 0x1Fu;
					if (t == 7)
						flags |= UVC_H26X_NAL_SPS;
					else if (t == 8)
						flags |= UVC_H26X_NAL_PPS;
					else if (t == 5)
						flags |= UVC_H26X_NAL_IDR;
				} else {
					const uint8_t t = (data[nal_pos] >> 1) & 0x3Fu;
					if (t == 32)
						flags |= UVC_H26X_NAL_VPS;
					else if (t == 33)
						flags |= UVC_H26X_NAL_SPS;
					else if (t == 34)
						flags |= UVC_H26X_NAL_PPS;
					else if (t == 19 || t == 20 || t == 21)
						flags |= UVC_H26X_NAL_IDR;
				}
				if ((flags & done_mask) == done_mask)
					break;
			}
			i = nal_pos + 1;
		} else {
			i++;
		}
	}
	return flags;
}

void uvc_h26x_scan_nals(const uint8_t *data, size_t len, enum uvc_codec_kind codec, bool *has_config, bool *has_idr)
{
	const uint32_t flags = uvc_h26x_scan_nal_flags(data, len, codec);
	const uint32_t ps_mask = required_ps_mask(codec);
	if (has_config)
		*has_config = (flags & ps_mask) != 0;
	if (has_idr)
		*has_idr = (flags & UVC_H26X_NAL_IDR) != 0;
}

void uvc_h26x_gate_init(struct uvc_h26x_gate *gate, enum uvc_codec_kind kind)
{
	if (!gate)
		return;
	gate->kind = kind;
	gate->queued_ps_mask = 0;
	gate->keyframe_queued = false;
}

bool uvc_h26x_gate_should_submit(const struct uvc_h26x_gate *gate, uint32_t nal_flags, bool *is_config_only)
{
	if (is_config_only)
		*is_config_only = false;
	if (!gate)
		return false;
	if (gate->keyframe_queued)
		return true;

	const uint32_t req = required_ps_mask(gate->kind);
	if (nal_flags & UVC_H26X_NAL_IDR)
		return ((gate->queued_ps_mask | nal_flags) & req) == req;

	if ((nal_flags & req) != 0) {
		if (is_config_only)
			*is_config_only = true;
		return true;
	}
	return false;
}

void uvc_h26x_gate_on_queued(struct uvc_h26x_gate *gate, uint32_t nal_flags)
{
	if (!gate)
		return;
	const uint32_t req = required_ps_mask(gate->kind);
	gate->queued_ps_mask |= (nal_flags & req);
	if ((nal_flags & UVC_H26X_NAL_IDR) && (gate->queued_ps_mask & req) == req)
		gate->keyframe_queued = true;
}

bool uvc_codec_resolve_output_frame(const struct uvc_codec_output_layout *layout, const uint8_t *buf, size_t buf_cap,
				    int32_t info_offset, int32_t info_size, int64_t pts_us, int api_level,
				    struct uvc_codec_dec_frame *out)
{
	if (!layout || !buf || !out || info_size <= 0)
		return false;

	/* Per Android NDK AMediaCodec_getOutputBuffer documentation:
	 * On API 35 and earlier, out_size is buffer capacity and info.offset should be ignored
	 * (use info.size from the start of the returned buffer). On API 36+, respect info.offset
	 * and bound the valid range by info.size and remaining capacity. */
	const uint8_t *base = buf;
	size_t avail = 0;
	if (api_level > 0 && api_level <= 35) {
		avail = (size_t)info_size;
		if (buf_cap > 0 && avail > buf_cap)
			avail = buf_cap;
	} else {
		if (info_offset < 0 || (size_t)info_offset >= buf_cap)
			return false;
		const size_t base_off = (size_t)info_offset;
		const size_t rem = buf_cap - base_off;
		base = buf + base_off;
		avail = (size_t)info_size < rem ? (size_t)info_size : rem;
	}

	const uint32_t stride = layout->stride ? layout->stride : layout->width;
	const uint32_t slice_h = layout->slice_height >= layout->height ? layout->slice_height : layout->height;
	const uint32_t out_w = layout->crop_width ? layout->crop_width : layout->width;
	const uint32_t out_h = layout->crop_height ? layout->crop_height : layout->height;
	const uint32_t cx = layout->crop_left;
	const uint32_t cy = layout->crop_top;

	if (!stride || !slice_h || !out_w || !out_h)
		return false;
	if (cx > stride || out_w > stride - cx)
		return false;
	if (cy > slice_h || out_h > slice_h - cy)
		return false;

	const size_t y_plane = (size_t)stride * (size_t)slice_h;
	if (y_plane / stride != slice_h)
		return false;
	const size_t y_start = (size_t)cy * (size_t)stride + (size_t)cx;
	const size_t y_end = (size_t)(cy + out_h - 1u) * (size_t)stride + (size_t)cx + (size_t)out_w;
	if (y_end > avail || y_plane > avail)
		return false;

	memset(out, 0, sizeof(*out));
	out->width = out_w;
	out->height = out_h;
	out->pts_us = pts_us >= 0 ? (uint64_t)pts_us : 0;

	if (layout->color_format == COLOR_FORMAT_YUV420_PLANAR) {
		const uint32_t uv_stride = stride / 2u;
		const uint32_t uv_slice_h = slice_h / 2u;
		if (!uv_stride || !uv_slice_h)
			return false;
		const size_t uv_plane = (size_t)uv_stride * (size_t)uv_slice_h;
		if (uv_plane / uv_stride != uv_slice_h)
			return false;
		const size_t uv_x = (size_t)(cx / 2u);
		const size_t uv_y = (size_t)(cy / 2u);
		const size_t uv_w = ((size_t)out_w + 1u) / 2u;
		const size_t uv_h = ((size_t)out_h + 1u) / 2u;
		if (uv_x + uv_w > uv_stride || uv_y + uv_h > uv_slice_h)
			return false;
		const size_t u_rel_end = (uv_y + uv_h - 1u) * (size_t)uv_stride + uv_x + uv_w;
		if (y_plane > avail || avail - y_plane < uv_plane)
			return false;
		if (u_rel_end > avail - y_plane)
			return false;
		if (avail - y_plane - uv_plane < u_rel_end)
			return false;

		out->pixfmt = UVC_CODEC_PIXFMT_I420;
		out->data[0] = base + y_start;
		out->data[1] = base + y_plane + uv_y * (size_t)uv_stride + uv_x;
		out->data[2] = base + y_plane + uv_plane + uv_y * (size_t)uv_stride + uv_x;
		out->linesize[0] = stride;
		out->linesize[1] = uv_stride;
		out->linesize[2] = uv_stride;
		return true;
	}

	if (layout->color_format == COLOR_FORMAT_YUV420_SEMIPLANAR) {
		const size_t uv_x = (size_t)(cx & ~1u);
		const size_t uv_y = (size_t)(cy / 2u);
		const size_t uv_w_bytes = (((size_t)out_w + 1u) / 2u) * 2u;
		const size_t uv_h = ((size_t)out_h + 1u) / 2u;
		const uint32_t uv_slice_h = slice_h / 2u;
		if (!uv_slice_h || uv_x + uv_w_bytes > stride || uv_y + uv_h > uv_slice_h)
			return false;
		const size_t uv_rel_end = (uv_y + uv_h - 1u) * (size_t)stride + uv_x + uv_w_bytes;
		if (uv_rel_end > avail - y_plane)
			return false;

		out->pixfmt = UVC_CODEC_PIXFMT_NV12;
		out->data[0] = base + y_start;
		out->data[1] = base + y_plane + uv_y * (size_t)stride + uv_x;
		out->linesize[0] = stride;
		out->linesize[1] = stride;
		return true;
	}

	/* Reject unknown / vendor-private color formats instead of misinterpreting as NV12. */
	return false;
}

#ifdef __ANDROID__

struct uvc_codec_dec {
	AMediaCodec *codec;
	enum uvc_codec_kind kind;
	struct uvc_codec_output_layout layout;
	struct uvc_h26x_gate gate;
	int api_level;
	bool logged_bad_layout;
	bool surface;
	bool surface_format_ok;
	bool surface_format_validated;
	bool has_color_standard;
	bool has_color_transfer;
	bool has_color_range;
	int32_t color_standard;
	int32_t color_transfer;
	int32_t color_range;
	char failure_reason[160];
	uint64_t dropped_pre_key;
};

static void dec_set_failure(struct uvc_codec_dec *dec, const char *reason)
{
	if (!dec || !reason)
		return;
	snprintf(dec->failure_reason, sizeof(dec->failure_reason), "%s", reason);
}

static void update_output_format(struct uvc_codec_dec *dec, AMediaFormat *fmt)
{
	if (!dec || !fmt)
		return;
	int32_t w = (int32_t)dec->layout.width, h = (int32_t)dec->layout.height;
	int32_t stride = 0, slice_h = 0, color = 0;
	int32_t cl = 0, ct = 0, cr = 0, cb = 0;

	AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
	AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
	if (!AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_STRIDE, &stride) || stride <= 0)
		stride = w;
	if (!AMediaFormat_getInt32(fmt, "slice-height", &slice_h) || slice_h <= 0)
		slice_h = h;
	if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color))
		dec->layout.color_format = color;

	dec->layout.width = w > 0 ? (uint32_t)w : dec->layout.width;
	dec->layout.height = h > 0 ? (uint32_t)h : dec->layout.height;
	dec->layout.stride = (uint32_t)stride;
	dec->layout.slice_height = (uint32_t)slice_h;
	dec->logged_bad_layout = false;

	if (AMediaFormat_getInt32(fmt, "crop-left", &cl) && AMediaFormat_getInt32(fmt, "crop-top", &ct) &&
	    AMediaFormat_getInt32(fmt, "crop-right", &cr) && AMediaFormat_getInt32(fmt, "crop-bottom", &cb) &&
	    cl >= 0 && ct >= 0 && cr >= cl && cb >= ct) {
		dec->layout.crop_left = (uint32_t)cl;
		dec->layout.crop_top = (uint32_t)ct;
		dec->layout.crop_width = (uint32_t)(cr - cl + 1);
		dec->layout.crop_height = (uint32_t)(cb - ct + 1);
	} else {
		dec->layout.crop_left = 0;
		dec->layout.crop_top = 0;
		dec->layout.crop_width = dec->layout.width;
		dec->layout.crop_height = dec->layout.height;
	}

	blog(LOG_INFO, "uvc-codec: 输出格式更新 %ux%u (crop=%u,%u %ux%u stride=%u slice=%u color=0x%x)",
	     dec->layout.width, dec->layout.height, dec->layout.crop_left, dec->layout.crop_top,
	     dec->layout.crop_width, dec->layout.crop_height, dec->layout.stride, dec->layout.slice_height,
	     (unsigned)dec->layout.color_format);

	if (dec->surface) {
		dec->has_color_standard = AMediaFormat_getInt32(fmt, "color-standard", &dec->color_standard);
		dec->has_color_transfer = AMediaFormat_getInt32(fmt, "color-transfer", &dec->color_transfer);
		dec->has_color_range = AMediaFormat_getInt32(fmt, "color-range", &dec->color_range);
		const bool cs_known = dec->has_color_standard && dec->color_standard != 0;
		const bool ct_known = dec->has_color_transfer && dec->color_transfer != 0;
		const bool cr_known = dec->has_color_range && dec->color_range != 0;
		bool ok = true;
		const char *why = NULL;
		const uint32_t fw = dec->layout.width;
		const uint32_t fh = dec->layout.height;
		const uint32_t cw = dec->layout.crop_width;
		const uint32_t ch = dec->layout.crop_height;
		const uint32_t left = dec->layout.crop_left;
		const uint32_t top = dec->layout.crop_top;
		/* The UVC Surface path renders the imported buffer directly without CPU
		 * color conversion. Only enter it when the decoder explicitly reports the
		 * exact SDR/BT.709/limited metadata matching the allowed UVC settings.
		 * 0 or a missing field is treated as unknown, not as a default. */
		if (!fw || !fh || !cw || !ch || left > fw || top > fh || cw > fw - left || ch > fh - top) {
			ok = false;
			why = "invalid output dimensions/crop";
		} else if (!cs_known) {
			ok = false;
			why = "color-standard unknown (require reported BT.709)";
		} else if (dec->color_standard != 1) {
			ok = false;
			why = "color-standard not BT.709 (require reported BT.709)";
		} else if (!ct_known) {
			ok = false;
			why = "color-transfer unknown (require reported SDR)";
		} else if (dec->color_transfer != 3) {
			ok = false;
			why = "color-transfer not SDR (require reported SDR)";
		} else if (!cr_known) {
			ok = false;
			why = "color-range unknown (require reported limited)";
		} else if (dec->color_range != 2) {
			ok = false;
			why = "color-range not limited (require reported limited)";
		} else if (dec->layout.color_format == COLOR_FORMAT_P010 ||
			   dec->layout.color_format == COLOR_FORMAT_I010) {
			ok = false;
			why = "unsupported 10-bit output format";
		} else {
			int32_t profile = 0;
			if (AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_PROFILE, &profile)) {
				if (dec->kind == UVC_CODEC_HEVC && profile == 2) {
					ok = false;
					why = "unsupported HEVC Main10 profile";
				} else if (dec->kind == UVC_CODEC_H264 &&
					   (profile == 0x10 || profile == 0x20 || profile == 0x40)) {
					ok = false;
					why = "unsupported H.264 10-bit/4:2:2/4:4:4 profile";
				}
			}
		}
		dec->surface_format_ok = ok;
		if (!ok) {
			snprintf(dec->failure_reason, sizeof(dec->failure_reason),
				 "%s (color-standard=%d/%d color-transfer=%d/%d color-range=%d/%d color=0x%x %ux%u crop=%u,%u %ux%u)",
				 why, dec->has_color_standard ? 1 : 0, (int)dec->color_standard,
				 dec->has_color_transfer ? 1 : 0, (int)dec->color_transfer,
				 dec->has_color_range ? 1 : 0, (int)dec->color_range,
				 (unsigned)dec->layout.color_format, fw, fh, left, top, cw, ch);
			blog(LOG_WARNING, "uvc-codec: Surface 输出格式不受支持：%s (color-standard=%d/%d "
			     "color-transfer=%d/%d color-range=%d/%d color=0x%x %ux%u crop=%u,%u %ux%u)",
			     why, dec->has_color_standard ? 1 : 0, (int)dec->color_standard,
			     dec->has_color_transfer ? 1 : 0, (int)dec->color_transfer,
			     dec->has_color_range ? 1 : 0, (int)dec->color_range,
			     (unsigned)dec->layout.color_format, fw, fh, left, top, cw, ch);
		} else {
			blog(LOG_INFO,
			     "uvc-codec: Surface 输出格式 %ux%u (crop=%u,%u %ux%u color-standard=%d/%d "
			     "color-transfer=%d/%d color-range=%d/%d color=0x%x)",
			     fw, fh, left, top, cw, ch, dec->has_color_standard ? 1 : 0, (int)dec->color_standard,
			     dec->has_color_transfer ? 1 : 0, (int)dec->color_transfer,
			     dec->has_color_range ? 1 : 0, (int)dec->color_range,
			     (unsigned)dec->layout.color_format);
		}
	}
}

static media_status_t configure_codec(AMediaCodec *mc, const char *mime, uint32_t width, uint32_t height,
				      int32_t color_format, bool low_latency, struct ANativeWindow *window)
{
	AMediaFormat *fmt = AMediaFormat_new();
	if (!fmt)
		return AMEDIA_ERROR_UNKNOWN;
	AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
	AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, (int32_t)width);
	AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)height);
	if (!window && color_format > 0)
		AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, color_format);
	if (low_latency)
		AMediaFormat_setInt32(fmt, "low-latency", 1);
	media_status_t st = AMediaCodec_configure(mc, fmt, window, NULL, 0);
	AMediaFormat_delete(fmt);
	return st;
}

static media_status_t configure_with_color(AMediaCodec *mc, const char *mime, uint32_t width, uint32_t height,
					   int32_t color_format, bool low_latency)
{
	return configure_codec(mc, mime, width, height, color_format, low_latency, NULL);
}

static void init_decoder(struct uvc_codec_dec *dec, AMediaCodec *mc, enum uvc_codec_kind codec, uint32_t width,
			 uint32_t height, int32_t color_format, bool surface)
{
	dec->codec = mc;
	dec->kind = codec;
	dec->api_level = android_get_device_api_level();
	dec->layout.width = width;
	dec->layout.height = height;
	dec->layout.stride = width;
	dec->layout.slice_height = height;
	dec->layout.crop_width = width;
	dec->layout.crop_height = height;
	dec->layout.color_format = color_format;
	dec->surface = surface;
	dec->surface_format_ok = true;
	uvc_h26x_gate_init(&dec->gate, codec);
}

static void log_codec_started(AMediaCodec *mc, const char *mime, uint32_t width, uint32_t height, int api_level,
			      bool surface)
{
	char *codec_name = NULL;
	const char *kind = surface ? "surface" : "bytebuffer";
	if (AMediaCodec_getName(mc, &codec_name) == AMEDIA_OK && codec_name) {
		blog(LOG_INFO, "uvc-codec: 已启动 %s MediaCodec 解码器 [%s] (%ux%u, api=%d, mode=%s)", mime,
		     codec_name, width, height, api_level, kind);
		AMediaCodec_releaseName(mc, codec_name);
	} else {
		blog(LOG_INFO, "uvc-codec: 已启动 %s MediaCodec 解码器 (%ux%u, api=%d, mode=%s)", mime, width, height,
		     api_level, kind);
	}
}

static void copy_err(char *err_buf, size_t err_cap, const char *msg)
{
	if (err_buf && err_cap && msg)
		snprintf(err_buf, err_cap, "%s", msg);
}

struct uvc_codec_dec *uvc_codec_dec_create_surface(enum uvc_codec_kind codec, uint32_t width, uint32_t height,
						   struct ANativeWindow *window, char *err_buf, size_t err_cap)
{
	if (err_buf && err_cap)
		err_buf[0] = '\0';
	if (!width || !height || !window) {
		copy_err(err_buf, err_cap, "invalid surface parameters");
		return NULL;
	}
	const char *mime = (codec == UVC_CODEC_HEVC) ? "video/hevc" : "video/avc";
	AMediaCodec *mc = AMediaCodec_createDecoderByType(mime);
	if (!mc) {
		blog(LOG_ERROR, "uvc-codec: 创建 %s MediaCodec 解码器失败", mime);
		copy_err(err_buf, err_cap, "createDecoderByType failed");
		return NULL;
	}

	media_status_t st = configure_codec(mc, mime, width, height, 0, true, window);
	if (st != AMEDIA_OK)
		st = configure_codec(mc, mime, width, height, 0, false, window);
	if (st != AMEDIA_OK) {
		blog(LOG_ERROR, "uvc-codec: 配置 %s Surface 解码器失败 (%ux%u, status=%d)", mime, width, height,
		     (int)st);
		char detail[64];
		snprintf(detail, sizeof(detail), "configure surface failed (status=%d)", (int)st);
		copy_err(err_buf, err_cap, detail);
		AMediaCodec_delete(mc);
		return NULL;
	}

	st = AMediaCodec_start(mc);
	if (st != AMEDIA_OK) {
		blog(LOG_ERROR, "uvc-codec: 启动 %s Surface 解码器失败 (status=%d)", mime, (int)st);
		char detail[64];
		snprintf(detail, sizeof(detail), "start surface decoder failed (status=%d)", (int)st);
		copy_err(err_buf, err_cap, detail);
		AMediaCodec_delete(mc);
		return NULL;
	}

	struct uvc_codec_dec *dec = calloc(1, sizeof(*dec));
	if (!dec) {
		AMediaCodec_stop(mc);
		AMediaCodec_delete(mc);
		copy_err(err_buf, err_cap, "out of memory");
		return NULL;
	}
	init_decoder(dec, mc, codec, width, height, 0, true);
	log_codec_started(mc, mime, width, height, dec->api_level, true);
	return dec;
}

struct uvc_codec_dec *uvc_codec_dec_create(enum uvc_codec_kind codec, uint32_t width, uint32_t height)
{
	if (!width || !height)
		return NULL;
	const char *mime = (codec == UVC_CODEC_HEVC) ? "video/hevc" : "video/avc";
	AMediaCodec *mc = AMediaCodec_createDecoderByType(mime);
	if (!mc) {
		blog(LOG_ERROR, "uvc-codec: 创建 %s MediaCodec 解码器失败", mime);
		return NULL;
	}

	/* Request explicit standard linear YUV420 formats (NV12 first, then I420)
	 * rather than YUV420Flexible so output buffer plane layout is well-defined. */
	int32_t chosen_color = COLOR_FORMAT_YUV420_SEMIPLANAR;
	media_status_t st = configure_with_color(mc, mime, width, height, COLOR_FORMAT_YUV420_SEMIPLANAR, true);
	if (st != AMEDIA_OK)
		st = configure_with_color(mc, mime, width, height, COLOR_FORMAT_YUV420_SEMIPLANAR, false);
	if (st != AMEDIA_OK) {
		chosen_color = COLOR_FORMAT_YUV420_PLANAR;
		st = configure_with_color(mc, mime, width, height, COLOR_FORMAT_YUV420_PLANAR, true);
	}
	if (st != AMEDIA_OK)
		st = configure_with_color(mc, mime, width, height, COLOR_FORMAT_YUV420_PLANAR, false);
	if (st != AMEDIA_OK) {
		chosen_color = 0;
		st = configure_with_color(mc, mime, width, height, 0, false);
	}
	if (st != AMEDIA_OK) {
		blog(LOG_ERROR, "uvc-codec: 配置 %s 解码器失败 (%ux%u, status=%d)", mime, width, height, (int)st);
		AMediaCodec_delete(mc);
		return NULL;
	}

	st = AMediaCodec_start(mc);
	if (st != AMEDIA_OK) {
		blog(LOG_ERROR, "uvc-codec: 启动 %s 解码器失败 (status=%d)", mime, (int)st);
		AMediaCodec_delete(mc);
		return NULL;
	}

	struct uvc_codec_dec *dec = calloc(1, sizeof(*dec));
	if (!dec) {
		AMediaCodec_stop(mc);
		AMediaCodec_delete(mc);
		return NULL;
	}
	init_decoder(dec, mc, codec, width, height, chosen_color, false);

	AMediaFormat *out_fmt = AMediaCodec_getOutputFormat(mc);
	if (out_fmt) {
		update_output_format(dec, out_fmt);
		AMediaFormat_delete(out_fmt);
	}
	log_codec_started(mc, mime, width, height, dec->api_level, false);
	return dec;
}

void uvc_codec_dec_destroy(struct uvc_codec_dec *dec)
{
	if (!dec)
		return;
	if (dec->codec) {
		AMediaCodec_stop(dec->codec);
		AMediaCodec_delete(dec->codec);
		dec->codec = NULL;
	}
	free(dec);
}

bool uvc_codec_dec_is_surface(const struct uvc_codec_dec *dec)
{
	return dec && dec->surface;
}

bool uvc_codec_dec_get_output_size(const struct uvc_codec_dec *dec, uint32_t *width, uint32_t *height)
{
	if (!dec)
		return false;
	const uint32_t w = dec->layout.crop_width ? dec->layout.crop_width : dec->layout.width;
	const uint32_t h = dec->layout.crop_height ? dec->layout.crop_height : dec->layout.height;
	if (!w || !h)
		return false;
	if (width)
		*width = w;
	if (height)
		*height = h;
	return true;
}

const char *uvc_codec_dec_failure_reason(const struct uvc_codec_dec *dec)
{
	if (!dec || !dec->failure_reason[0])
		return "unknown";
	return dec->failure_reason;
}

/* Returns 1 when the access unit passed the gate and was handed to MediaCodec,
 * 0 when the CSD/keyframe gate dropped it, or < 0 on a fatal input error. */
static int submit_input_buffer(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us)
{
	const uint32_t nal_flags = uvc_h26x_scan_nal_flags(data, len, dec->kind);
	bool is_config_only = false;
	if (!uvc_h26x_gate_should_submit(&dec->gate, nal_flags, &is_config_only)) {
		dec->dropped_pre_key++;
		return 0;
	}

	ssize_t in_idx = AMediaCodec_dequeueInputBuffer(dec->codec, 5000);
	if (in_idx >= 0) {
		size_t cap = 0;
		uint8_t *in_buf = AMediaCodec_getInputBuffer(dec->codec, (size_t)in_idx, &cap);
		if (in_buf && cap >= len) {
			memcpy(in_buf, data, len);
			const uint32_t flags = is_config_only ? AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG : 0;
			media_status_t qst = AMediaCodec_queueInputBuffer(dec->codec, (size_t)in_idx, 0, len,
									  (int64_t)pts_us, flags);
			if (qst != AMEDIA_OK) {
				dec_set_failure(dec, "queueInputBuffer failed");
				return UVC_CODEC_DEC_ERR_FATAL;
			}
			uvc_h26x_gate_on_queued(&dec->gate, nal_flags);
		} else {
			AMediaCodec_queueInputBuffer(dec->codec, (size_t)in_idx, 0, 0, (int64_t)pts_us, 0);
		}
	} else if (dec->surface && in_idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
		dec_set_failure(dec, "dequeueInputBuffer failed");
		return UVC_CODEC_DEC_ERR_FATAL;
	}
	return 1;
}

static int decode_surface_internal(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
				   uvc_codec_dec_surface_accept_cb accept_cb,
				   uvc_codec_dec_surface_rendered_cb rendered_cb, void *opaque)
{
	int submitted = submit_input_buffer(dec, data, len, pts_us);
	if (submitted <= 0)
		return submitted < 0 ? submitted : 0;

	int rendered = 0;
	for (int iter = 0; iter < 8; ++iter) {
		AMediaCodecBufferInfo info;
		memset(&info, 0, sizeof(info));
		const int64_t timeout = (iter == 0) ? 2000 : 0;
		ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(dec->codec, &info, timeout);
		if (out_idx >= 0) {
			const bool config_only = (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) != 0;
			const bool has_frame = !config_only && info.size > 0;
			/* In-band parameter sets may provide color metadata only after start.
			 * Validate the first displayable frame of each output format. */
			if (has_frame && !dec->surface_format_validated) {
				AMediaFormat *fmt = AMediaCodec_getOutputFormat(dec->codec);
				if (fmt) {
					update_output_format(dec, fmt);
					AMediaFormat_delete(fmt);
				} else {
					dec->surface_format_ok = false;
					dec_set_failure(dec, "cannot query Surface output format");
				}
				if (!dec->surface_format_ok) {
					AMediaCodec_releaseOutputBuffer(dec->codec, (size_t)out_idx, false);
					return UVC_CODEC_DEC_ERR_UNSUPPORTED;
				}
				dec->surface_format_validated = true;
			}
			bool render = false;
			if (has_frame)
				render = accept_cb ? accept_cb(info.presentationTimeUs, opaque) : true;
			media_status_t rst = AMediaCodec_releaseOutputBuffer(dec->codec, (size_t)out_idx, render);
			if (rst != AMEDIA_OK) {
				dec_set_failure(dec, render ? "releaseOutputBuffer(render=true) failed"
							    : "releaseOutputBuffer(render=false) failed");
				return UVC_CODEC_DEC_ERR_FATAL;
			}
			if (render) {
				rendered++;
				if (rendered_cb)
					rendered_cb(info.presentationTimeUs, opaque);
			}
		} else if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			dec->surface_format_validated = false;
		} else if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
			continue;
		} else if (out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
			break;
		} else {
			dec_set_failure(dec, "dequeueOutputBuffer failed");
			return UVC_CODEC_DEC_ERR_FATAL;
		}
	}
	return rendered;
}

int uvc_codec_dec_decode_surface(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
				 uvc_codec_dec_surface_accept_cb accept_cb,
				 uvc_codec_dec_surface_rendered_cb rendered_cb, void *opaque)
{
	if (!dec || !dec->codec || !dec->surface || !data || len == 0)
		return 0;
	return decode_surface_internal(dec, data, len, pts_us, accept_cb, rendered_cb, opaque);
}

int uvc_codec_dec_decode(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
			 uvc_codec_dec_cb cb, void *opaque)
{
	if (!dec || !dec->codec || !data || len == 0)
		return 0;
	if (dec->surface)
		return decode_surface_internal(dec, data, len, pts_us, NULL, NULL, NULL);

	int submitted = submit_input_buffer(dec, data, len, pts_us);
	if (submitted <= 0)
		return submitted < 0 ? UVC_CODEC_DEC_ERR_FATAL : 0;

	int delivered = 0;
	for (int iter = 0; iter < 8; ++iter) {
		AMediaCodecBufferInfo info;
		memset(&info, 0, sizeof(info));
		const int64_t timeout = (iter == 0) ? 2000 : 0;
		ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(dec->codec, &info, timeout);
		if (out_idx >= 0) {
			size_t out_cap = 0;
			const uint8_t *out_buf = AMediaCodec_getOutputBuffer(dec->codec, (size_t)out_idx, &out_cap);
			if (out_buf && info.size > 0 && cb) {
				struct uvc_codec_dec_frame frame;
				if (uvc_codec_resolve_output_frame(&dec->layout, out_buf, out_cap, info.offset,
								   info.size, info.presentationTimeUs, dec->api_level,
								   &frame)) {
					cb(&frame, opaque);
					delivered++;
				} else if (!dec->logged_bad_layout) {
					dec->logged_bad_layout = true;
					blog(LOG_WARNING,
					     "uvc-codec: 跳过不支持或越界的输出布局 (color=0x%x stride=%u slice=%u crop=%u,%u %ux%u off=%d size=%d cap=%zu api=%d)",
					     (unsigned)dec->layout.color_format, dec->layout.stride,
					     dec->layout.slice_height, dec->layout.crop_left, dec->layout.crop_top,
					     dec->layout.crop_width, dec->layout.crop_height, (int)info.offset,
					     (int)info.size, out_cap, dec->api_level);
				}
			}
			AMediaCodec_releaseOutputBuffer(dec->codec, (size_t)out_idx, false);
		} else if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
			AMediaFormat *new_fmt = AMediaCodec_getOutputFormat(dec->codec);
			if (new_fmt) {
				update_output_format(dec, new_fmt);
				AMediaFormat_delete(new_fmt);
			}
		} else if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
			continue;
		} else {
			break;
		}
	}

	return delivered;
}

#else

struct uvc_codec_dec *uvc_codec_dec_create(enum uvc_codec_kind codec, uint32_t width, uint32_t height)
{
	(void)codec;
	(void)width;
	(void)height;
	return NULL;
}

struct uvc_codec_dec *uvc_codec_dec_create_surface(enum uvc_codec_kind codec, uint32_t width, uint32_t height,
						   struct ANativeWindow *window, char *err_buf, size_t err_cap)
{
	(void)codec;
	(void)width;
	(void)height;
	(void)window;
	if (err_buf && err_cap)
		err_buf[0] = '\0';
	return NULL;
}

bool uvc_codec_dec_is_surface(const struct uvc_codec_dec *dec)
{
	(void)dec;
	return false;
}

bool uvc_codec_dec_get_output_size(const struct uvc_codec_dec *dec, uint32_t *width, uint32_t *height)
{
	(void)dec;
	(void)width;
	(void)height;
	return false;
}

const char *uvc_codec_dec_failure_reason(const struct uvc_codec_dec *dec)
{
	(void)dec;
	return "unsupported";
}

void uvc_codec_dec_destroy(struct uvc_codec_dec *dec)
{
	(void)dec;
}

int uvc_codec_dec_decode_surface(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
				 uvc_codec_dec_surface_accept_cb accept_cb,
				 uvc_codec_dec_surface_rendered_cb rendered_cb, void *opaque)
{
	(void)dec;
	(void)data;
	(void)len;
	(void)pts_us;
	(void)accept_cb;
	(void)rendered_cb;
	(void)opaque;
	return 0;
}

int uvc_codec_dec_decode(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
			 uvc_codec_dec_cb cb, void *opaque)
{
	(void)dec;
	(void)data;
	(void)len;
	(void)pts_us;
	(void)cb;
	(void)opaque;
	return 0;
}

#endif
