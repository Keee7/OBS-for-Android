/* SPDX-License-Identifier: GPL-2.0-or-later */

#ifdef __ANDROID__

#include <dlfcn.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <android/hardware_buffer.h>
#include <obs-module.h>
#include <util/platform.h>

#include <media/NdkMediaError.h>

#include "android-gpu-surface.h"

typedef media_status_t (*pfn_aimage_get_dataspace_t)(const AImage *image, int32_t *dataSpace);
typedef media_status_t (*pfn_aimagereader_new_with_dataspace_t)(int32_t width, int32_t height, uint64_t usage,
								int32_t maxImages, uint32_t hardwareBufferFormat,
								int32_t dataSpace, AImageReader **reader);

static pthread_once_t ndk_dataspace_once = PTHREAD_ONCE_INIT;
static pfn_aimage_get_dataspace_t pfn_aimage_get_dataspace = NULL;
static pfn_aimagereader_new_with_dataspace_t pfn_aimagereader_new_with_dataspace = NULL;

static void resolve_ndk_dataspace_apis(void)
{
	pfn_aimage_get_dataspace = (pfn_aimage_get_dataspace_t)dlsym(RTLD_DEFAULT, "AImage_getDataSpace");
	pfn_aimagereader_new_with_dataspace =
		(pfn_aimagereader_new_with_dataspace_t)dlsym(RTLD_DEFAULT, "AImageReader_newWithDataSpace");
}

static int32_t query_aimage_dataspace(const AImage *image, int *out_status)
{
	pthread_once(&ndk_dataspace_once, resolve_ndk_dataspace_apis);
	pfn_aimage_get_dataspace_t fn = pfn_aimage_get_dataspace;
	int32_t ds = 0;
	if (!fn || !image) {
		if (out_status)
			*out_status = -1;
		return 0;
	}
	const media_status_t st = fn(image, &ds);
	if (out_status)
		*out_status = (int)st;
	return (st == AMEDIA_OK) ? ds : 0;
}

static media_status_t create_image_reader_with_dataspace(int32_t w, int32_t h, int32_t dataspace,
							 AImageReader **out_reader, bool *used_dataspace_api)
{
	pthread_once(&ndk_dataspace_once, resolve_ndk_dataspace_apis);
	pfn_aimagereader_new_with_dataspace_t fn = pfn_aimagereader_new_with_dataspace;
	if (used_dataspace_api)
		*used_dataspace_api = false;
	if (fn && dataspace != 0) {
		/* AIMAGE_FORMAT_PRIVATE == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED (0x22). */
		const media_status_t st = fn(w, h, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4,
					     (uint32_t)AIMAGE_FORMAT_PRIVATE, dataspace, out_reader);
		if (st == AMEDIA_OK && *out_reader) {
			if (used_dataspace_api)
				*used_dataspace_api = true;
			return AMEDIA_OK;
		}
		blog(LOG_WARNING, "AImageReader_newWithDataSpace(%dx%d, ds=0x%x) failed (%d); falling back to newWithUsage",
		     w, h, (unsigned int)dataspace, (int)st);
		*out_reader = NULL;
	}
	return AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, 4,
					 out_reader);
}

bool android_gpu_surface_host_supported(void)
{
	static pthread_mutex_t probe_mx = PTHREAD_MUTEX_INITIALIZER;
	static bool probed = false;
	static bool supported = false;

	pthread_mutex_lock(&probe_mx);
	if (!probed) {
		struct obs_video_info ovi;
		if (obs_get_video_info(&ovi)) {
			probed = true;
			obs_enter_graphics();
			gs_android_external_texture_t *probe = gs_android_external_texture_create(4, 4);
			if (probe) {
				gs_android_external_texture_destroy(probe);
				supported = true;
			}
			obs_leave_graphics();
			if (!supported)
				blog(LOG_WARNING,
				     "Android GPU Surface interop unsupported; using non-Surface decoding");
		}
	}
	const bool ok = supported;
	pthread_mutex_unlock(&probe_mx);
	return ok;
}

static void check_async_filter_cb(obs_source_t *parent, obs_source_t *filter, void *param)
{
	UNUSED_PARAMETER(parent);
	bool *found = param;
	if (*found || !obs_source_enabled(filter))
		return;
	const uint32_t flags = obs_source_get_output_flags(filter);
	if ((flags & OBS_SOURCE_ASYNC) != 0 && (flags & OBS_SOURCE_VIDEO) != 0)
		*found = true;
}

bool android_gpu_surface_source_has_async_filter(obs_source_t *source)
{
	bool found = false;
	obs_source_enum_filters(source, check_async_filter_cb, &found);
	return found;
}

void android_gpu_surface_init(struct android_gpu_surface *g)
{
	memset(g, 0, sizeof(*g));
}

void android_gpu_surface_reset_counts_locked(struct android_gpu_surface *g)
{
	memset(&g->counts, 0, sizeof(g->counts));
}

void android_gpu_surface_destroy(struct android_gpu_surface *g, pthread_mutex_t *mx)
{
	obs_enter_graphics();
	pthread_mutex_lock(mx);
	gs_android_external_texture_t *ext = g->external;
	g->external = NULL;
	g->image = NULL;
	g->tex_width = 0;
	g->tex_height = 0;
	g->tex_format = GS_UNKNOWN;
	pthread_mutex_unlock(mx);
	if (ext)
		gs_android_external_texture_destroy(ext);
	obs_leave_graphics();

	pthread_mutex_lock(mx);
	if (g->reader) {
		AImageReader_delete(g->reader);
		g->reader = NULL;
	}
	g->window = NULL;
	g->width = 0;
	g->height = 0;
	g->color_space = GS_CS_SRGB;
	g->color_mode = GS_ANDROID_EXT_COLOR_SRGB;
	g->requested_dataspace = 0;
	g->max_luminance = 0;
	g->full_range = false;
	g->color_logged = false;
	g->cleared = false;
	android_surface_health_reset(&g->health);
	memset(&g->counts, 0, sizeof(g->counts));
	pthread_mutex_unlock(mx);
}

enum android_gpu_window_result android_gpu_surface_acquire_window_locked(struct android_gpu_surface *g, int width,
									  int height, int32_t dataspace,
									  int *api_status)
{
	const int w = width > 0 ? width : 1920;
	const int h = height > 0 ? height : 1080;
	if (api_status)
		*api_status = 0;

	if (!g->reader) {
		bool used_ds_api = false;
		media_status_t st = create_image_reader_with_dataspace(w, h, dataspace, &g->reader, &used_ds_api);
		if (st != AMEDIA_OK || !g->reader) {
			if (api_status)
				*api_status = (int)st;
			g->reader = NULL;
			g->window = NULL;
			return ANDROID_GPU_WINDOW_READER_FAILED;
		}
		if (AImageReader_getWindow(g->reader, &g->window) != AMEDIA_OK || !g->window) {
			AImageReader_delete(g->reader);
			g->reader = NULL;
			g->window = NULL;
			return ANDROID_GPU_WINDOW_GET_WINDOW_FAILED;
		}
		g->requested_dataspace = used_ds_api ? dataspace : 0;
		g->color_logged = false;
		blog(LOG_INFO, "Android GPU Surface reader created: %dx%d dataspace=0x%x (newWithDataSpace=%s)", w, h,
		     (unsigned int)dataspace, used_ds_api ? "yes" : "no");
		android_surface_health_reset(&g->health);
	}
	return ANDROID_GPU_WINDOW_OK;
}

void android_gpu_surface_release_window_locked(struct android_gpu_surface *g)
{
	if (g->reader) {
		AImageReader_delete(g->reader);
		g->reader = NULL;
	}
	g->window = NULL;
	android_surface_health_reset(&g->health);
}

void android_gpu_surface_note_frame_locked(struct android_gpu_surface *g, uint32_t width, uint32_t height,
					   enum video_colorspace space, enum video_range_type range,
					   enum video_trc trc, bool is_bt2020, bool high_bit_depth,
					   uint16_t max_luminance, uint64_t now_ns)
{
	UNUSED_PARAMETER(space);
	g->width = width;
	g->height = height;
	g->max_luminance = max_luminance;
	g->full_range = (range == VIDEO_RANGE_FULL);
	if (trc == VIDEO_TRC_PQ) {
		g->color_mode = GS_ANDROID_EXT_COLOR_PQ_16F;
		g->color_space = GS_CS_709_EXTENDED;
	} else if (trc == VIDEO_TRC_HLG) {
		g->color_mode = GS_ANDROID_EXT_COLOR_HLG_16F;
		g->color_space = GS_CS_709_EXTENDED;
	} else if (is_bt2020) {
		g->color_mode = GS_ANDROID_EXT_COLOR_BT2020_SDR_16F;
		g->color_space = GS_CS_SRGB_16F;
	} else if (high_bit_depth) {
		g->color_mode = GS_ANDROID_EXT_COLOR_SDR_16F;
		g->color_space = GS_CS_SRGB_16F;
	} else {
		g->color_mode = GS_ANDROID_EXT_COLOR_SRGB;
		g->color_space = GS_CS_SRGB;
	}
	g->cleared = false;
	g->counts.submits++;
	android_surface_health_on_submit(&g->health, now_ns);
}

void android_gpu_surface_render_latest_locked(struct android_gpu_surface *g, uint64_t now_ns, bool playing,
					      struct android_gpu_render_result *out)
{
	memset(out, 0, sizeof(*out));
	AImageReader *reader = g->reader;
	AImage *new_img = NULL;
	int acquire_fence_fd = -1;
	bool gpu_failed = false;
	const char *fail_reason = NULL;

	if (reader) {
		const media_status_t acq = AImageReader_acquireLatestImageAsync(reader, &new_img, &acquire_fence_fd);
		if (acq != AMEDIA_OK || !new_img) {
			if (acquire_fence_fd >= 0) {
				close(acquire_fence_fd);
				acquire_fence_fd = -1;
			}
			new_img = NULL;
			if (acq == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
				g->counts.acq_no_buf++;
				if (android_surface_health_on_no_buffer(&g->health, now_ns, playing)) {
					out->log_event = ANDROID_GPU_EVENT_STALL;
					out->stall_misses = g->health.stall_misses;
					out->submitted_seq = g->health.submitted_seq;
					out->acquired_seq = g->health.acquired_seq;
					out->has_acquired_frame = g->health.has_acquired_frame;
					gpu_failed = true;
					fail_reason = "surface-stall";
				}
			} else {
				g->counts.acq_err++;
				out->log_event = ANDROID_GPU_EVENT_ACQUIRE_ERROR;
				out->acq_status = (int)acq;
				gpu_failed = true;
				fail_reason = "acquire-error";
			}
		} else {
			g->counts.acq_ok++;
		}
	}

	if (new_img) {
		AHardwareBuffer *hb = NULL;
		int32_t iw = 0, ih = 0;
		AImageCropRect crop = {0};
		bool ok = AImage_getHardwareBuffer(new_img, &hb) == AMEDIA_OK && hb != NULL &&
			  AImage_getWidth(new_img, &iw) == AMEDIA_OK && AImage_getHeight(new_img, &ih) == AMEDIA_OK &&
			  iw > 0 && ih > 0;
		if (ok) {
			if (AImage_getCropRect(new_img, &crop) != AMEDIA_OK || crop.right <= crop.left ||
			    crop.bottom <= crop.top || crop.left < 0 || crop.top < 0 || crop.right > iw ||
			    crop.bottom > ih) {
				crop.left = 0;
				crop.top = 0;
				crop.right = g->width > 0 && (int32_t)g->width <= iw ? (int32_t)g->width : iw;
				crop.bottom = g->height > 0 && (int32_t)g->height <= ih ? (int32_t)g->height : ih;
			}
			g->counts.last_buf_w = iw;
			g->counts.last_buf_h = ih;
			g->counts.last_crop = crop;
			const uint32_t vis_w = (uint32_t)(crop.right - crop.left);
			const uint32_t vis_h = (uint32_t)(crop.bottom - crop.top);
			const enum gs_color_format desired_format =
				(g->color_mode == GS_ANDROID_EXT_COLOR_SRGB) ? GS_RGBA : GS_RGBA16F;
			if (g->external &&
			    (g->tex_width != vis_w || g->tex_height != vis_h || g->tex_format != desired_format)) {
				gs_android_external_texture_t *replacement =
					gs_android_external_texture_create_ex(vis_w, vis_h, desired_format);
				if (replacement) {
					gs_android_external_texture_destroy(g->external);
					g->external = replacement;
					g->image = NULL;
					g->tex_width = vis_w;
					g->tex_height = vis_h;
					g->tex_format = desired_format;
					g->counts.tex_recreates++;
				} else {
					out->log_event = ANDROID_GPU_EVENT_TEX_RESIZE_FAIL;
					out->vis_w = vis_w;
					out->vis_h = vis_h;
					gpu_failed = true;
					fail_reason = "tex-resize-fail";
				}
			}
			if (!gpu_failed && !g->external) {
				g->external = gs_android_external_texture_create_ex(vis_w, vis_h, desired_format);
				g->tex_width = g->external ? vis_w : 0;
				g->tex_height = g->external ? vis_h : 0;
				g->tex_format = g->external ? desired_format : GS_UNKNOWN;
				if (g->external) {
					g->counts.tex_recreates++;
				} else {
					out->log_event = ANDROID_GPU_EVENT_TEX_CREATE_FAIL;
					out->vis_w = vis_w;
					out->vis_h = vis_h;
					gpu_failed = true;
					fail_reason = "tex-create-fail";
				}
			}
			if (!gpu_failed && g->external && desired_format == GS_RGBA16F) {
				const float sdr_white = obs_get_video_sdr_white_level();
				const float hdr_peak = obs_get_video_hdr_nominal_peak_level();
				float hlg_peak = hdr_peak > 1000.0f ? 1000.0f : hdr_peak;
				if (hlg_peak < 1.0f)
					hlg_peak = 1000.0f;
				const float max_nits =
					(g->color_mode == GS_ANDROID_EXT_COLOR_HLG_16F) ? hlg_peak : 10000.0f;
				const float max_over_sdr =
					(sdr_white > 0.0f) ? (max_nits / sdr_white) : (max_nits / 300.0f);
				const float hlg_exp = 0.2f + (0.42f * log10f(hlg_peak / 1000.0f));
				gs_android_external_texture_set_color_params(
					g->external, g->color_mode, max_over_sdr, hlg_exp, (float)g->max_luminance,
					hdr_peak);
				if (!g->color_logged) {
					g->color_logged = true;
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					int ds_st = 0;
					const int32_t ds = query_aimage_dataspace(new_img, &ds_st);
					blog(LOG_INFO,
					     "Android GPU Surface 10-bit/HDR active: mode=%d cs=%d full=%d %ux%u buf_fmt=%u req_ds=0x%x img_ds=0x%x(st=%d) max_lum=%u sdr_white=%.0f hdr_peak=%.0f",
					     (int)g->color_mode, (int)g->color_space, g->full_range ? 1 : 0, vis_w,
					     vis_h, desc.format, (unsigned int)g->requested_dataspace,
					     (unsigned int)ds, ds_st, (unsigned int)g->max_luminance, sdr_white,
					     hdr_peak);
				}
			}
			if (!gpu_failed && g->external && gs_android_external_texture_set_buffer(g->external, hb)) {
				g->counts.import_ok++;
				const float u0 = (float)crop.left / (float)iw;
				const float du = (float)vis_w / (float)iw;
				const float v0 = (float)crop.top / (float)ih;
				const float dv = (float)vis_h / (float)ih;
				float matrix[16] = {
					du, 0.0f, 0.0f, 0.0f,
					0.0f, -dv, 0.0f, 0.0f,
					0.0f, 0.0f, 1.0f, 0.0f,
					u0, v0 + dv, 0.0f, 1.0f,
				};
				const int in_fence = acquire_fence_fd;
				acquire_fence_fd = -1;
				int release_fence_fd = -1;
				gs_texture_t *rendered = gs_android_external_texture_render_fenced(
					g->external, matrix, in_fence, &release_fence_fd);
				if (rendered) {
					g->image = rendered;
					g->counts.render_ok++;
					android_surface_health_on_acquire(&g->health, now_ns, true);
					out->rendered_new_frame = true;
				} else {
					g->counts.render_fail++;
					out->log_event = ANDROID_GPU_EVENT_TEX_RENDER_FAIL;
					out->iw = iw;
					out->ih = ih;
					out->vis_w = vis_w;
					out->vis_h = vis_h;
					out->had_fence = in_fence >= 0;
					gpu_failed = true;
					fail_reason = "tex-render-fail";
				}
				AImage_deleteAsync(new_img, release_fence_fd);
				new_img = NULL;
			} else if (!gpu_failed) {
				g->counts.import_fail++;
				out->log_event = ANDROID_GPU_EVENT_IMPORT_FAIL;
				out->iw = iw;
				out->ih = ih;
				out->vis_w = vis_w;
				out->vis_h = vis_h;
				out->crop = crop;
				gpu_failed = true;
				fail_reason = "import-fail";
			}
		} else {
			g->counts.import_fail++;
			out->log_event = ANDROID_GPU_EVENT_AIMAGE_QUERY_FAIL;
			out->iw = iw;
			out->ih = ih;
			out->hardware_buffer = (void *)hb;
			gpu_failed = true;
			fail_reason = "aimage-query-fail";
		}
		if (new_img) {
			AImage_deleteAsync(new_img, acquire_fence_fd);
			acquire_fence_fd = -1;
		}
	}

	out->failed = gpu_failed;
	out->fail_reason = fail_reason;
	out->texture = g->image;
	out->draw_w = g->tex_width;
	out->draw_h = g->tex_height;
	out->color_space = g->color_space;
	out->drawable = g->image && g->tex_width && g->tex_height;
}

enum android_gpu_drain_result android_gpu_surface_drain_hidden_locked(struct android_gpu_surface *g,
								      uint64_t now_ns, int *out_status)
{
	if (out_status)
		*out_status = 0;
	if (!g->reader || g->cleared || !android_surface_health_should_drain_hidden(&g->health, now_ns))
		return ANDROID_GPU_DRAIN_NONE;

	AImage *img = NULL;
	int acq_fence = -1;
	const media_status_t acq = AImageReader_acquireLatestImageAsync(g->reader, &img, &acq_fence);
	if (acq == AMEDIA_OK && img) {
		AImage_deleteAsync(img, acq_fence);
		android_surface_health_on_acquire(&g->health, now_ns, false);
		return ANDROID_GPU_DRAIN_OK;
	}
	if (acq_fence >= 0)
		close(acq_fence);
	if (acq == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
		return ANDROID_GPU_DRAIN_NO_BUFFER;
	if (out_status)
		*out_status = (int)acq;
	return ANDROID_GPU_DRAIN_ERROR;
}

size_t android_gpu_surface_describe_render_event(const struct android_gpu_render_result *r, char *buf,
						 size_t buflen)
{
	if (!r || !buf || buflen == 0)
		return 0;
	int n = 0;
	switch (r->log_event) {
	case ANDROID_GPU_EVENT_STALL:
		n = snprintf(buf, buflen,
			     "Android GPU Surface stalled (%u consecutive misses, submitted=%" PRIu64
			     ", acquired=%" PRIu64 ", rendered=%s)",
			     r->stall_misses, r->submitted_seq, r->acquired_seq,
			     r->has_acquired_frame ? "yes" : "no");
		break;
	case ANDROID_GPU_EVENT_ACQUIRE_ERROR:
		n = snprintf(buf, buflen, "AImageReader_acquireLatestImageAsync failed (%d)", r->acq_status);
		break;
	case ANDROID_GPU_EVENT_TEX_RESIZE_FAIL:
		n = snprintf(buf, buflen, "Android GPU external texture resize create(%ux%u) failed", r->vis_w,
			     r->vis_h);
		break;
	case ANDROID_GPU_EVENT_TEX_CREATE_FAIL:
		n = snprintf(buf, buflen, "Android GPU external texture create(%ux%u) failed", r->vis_w,
			     r->vis_h);
		break;
	case ANDROID_GPU_EVENT_TEX_RENDER_FAIL:
		n = snprintf(buf, buflen, "Android GPU OES->2D render failed (buf=%dx%d vis=%ux%u had_fence=%s)",
			     r->iw, r->ih, r->vis_w, r->vis_h, r->had_fence ? "yes" : "no");
		break;
	case ANDROID_GPU_EVENT_IMPORT_FAIL:
		n = snprintf(buf, buflen,
			     "Android GPU buffer import failed (buf=%dx%d vis=%ux%u crop=%d,%d,%d,%d)", r->iw,
			     r->ih, r->vis_w, r->vis_h, r->crop.left, r->crop.top, r->crop.right,
			     r->crop.bottom);
		break;
	case ANDROID_GPU_EVENT_AIMAGE_QUERY_FAIL:
		n = snprintf(buf, buflen, "Android GPU AImage metadata/buffer query failed (iw=%d ih=%d hb=%p)",
			     r->iw, r->ih, r->hardware_buffer);
		break;
	default:
		buf[0] = '\0';
		return 0;
	}
	if (n < 0)
		buf[0] = '\0';
	return n > 0 ? (size_t)n : 0;
}

bool android_gpu_surface_stage_and_emit(struct android_gpu_surface *g, pthread_mutex_t *mx, void *opaque,
					android_gpu_async_emit_cb cb)
{
	if (!g || !mx || !cb)
		return false;
	bool staged = false;
	uint32_t w = 0, h = 0;
	gs_stagesurf_t *stage = NULL;

	obs_enter_graphics();
	pthread_mutex_lock(mx);
	if (g->image && !g->cleared && g->tex_width > 0 && g->tex_height > 0 && g->tex_format == GS_RGBA) {
		w = g->tex_width;
		h = g->tex_height;
		stage = gs_stagesurface_create(w, h, GS_RGBA);
		if (stage)
			gs_stage_texture(stage, g->image);
	}
	pthread_mutex_unlock(mx);

	if (stage) {
		uint8_t *mapped = NULL;
		uint32_t linesize = 0;
		if (gs_stagesurface_map(stage, &mapped, &linesize) && mapped && linesize > 0) {
			struct obs_source_frame frame = {0};
			frame.format = VIDEO_FORMAT_RGBA;
			frame.width = w;
			frame.height = h;
			frame.data[0] = mapped;
			frame.linesize[0] = linesize;
			frame.full_range = true;
			frame.timestamp = os_gettime_ns();
			cb(opaque, &frame);
			gs_stagesurface_unmap(stage);
			staged = true;
		}
		gs_stagesurface_destroy(stage);
	}
	obs_leave_graphics();
	return staged;
}

enum gs_color_space android_gpu_surface_get_color_space(enum gs_color_space source_space, size_t count,
							const enum gs_color_space *preferred_spaces)
{
	enum gs_color_space space = source_space;
	for (size_t i = 0; i < count; ++i) {
		space = preferred_spaces[i];
		if (space == source_space)
			break;
	}
	return space;
}

void android_gpu_surface_draw_texture(gs_texture_t *tex, uint32_t width, uint32_t height,
				      enum gs_color_space source_space)
{
	if (!tex || !width || !height)
		return;
	const enum gs_color_space current_space = gs_get_color_space();
	const char *tech_name = "Draw";
	float multiplier = 1.0f;
	bool linear_srgb = false;

	switch (source_space) {
	case GS_CS_SRGB:
		linear_srgb = (current_space != GS_CS_SRGB);
		if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_SRGB_16F:
		if (current_space == GS_CS_SRGB) {
			linear_srgb = true;
		} else if (current_space == GS_CS_709_SCRGB) {
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
		}
		break;
	case GS_CS_709_EXTENDED:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawTonemap";
			linear_srgb = true;
			break;
		case GS_CS_709_SCRGB:
			tech_name = "DrawMultiply";
			multiplier = obs_get_video_sdr_white_level() / 80.0f;
			break;
		case GS_CS_709_EXTENDED:
			break;
		}
		break;
	case GS_CS_709_SCRGB:
		switch (current_space) {
		case GS_CS_SRGB:
		case GS_CS_SRGB_16F:
			tech_name = "DrawMultiplyTonemap";
			multiplier = 80.0f / obs_get_video_sdr_white_level();
			linear_srgb = true;
			break;
		case GS_CS_709_EXTENDED:
			tech_name = "DrawMultiply";
			multiplier = 80.0f / obs_get_video_sdr_white_level();
			break;
		case GS_CS_709_SCRGB:
			break;
		}
		break;
	}

	const bool prev_linear = gs_set_linear_srgb(linear_srgb);
	gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *mult_param = gs_effect_get_param_by_name(draw, "multiplier");
	if (mult_param)
		gs_effect_set_float(mult_param, multiplier);
	while (gs_effect_loop(draw, tech_name))
		obs_source_draw(tex, 0, 0, width, height, false);
	gs_set_linear_srgb(prev_linear);
}

#endif /* __ANDROID__ */
