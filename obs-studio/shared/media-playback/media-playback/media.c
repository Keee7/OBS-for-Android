/*
 * Copyright (c) 2023 Lain Bailey <lain@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <util/platform.h>

#include <assert.h>
#ifdef __ANDROID__
#include <obs-android.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <libavcodec/mediacodec.h>
#endif

#include "media-playback.h"
#include "media.h"
#include "closest-format.h"

#include <libavdevice/avdevice.h>
#include <libavutil/imgutils.h>

#ifdef __ANDROID__
static int android_media_read(void *opaque, uint8_t *buf, int size)
{
	mp_media_t *m = opaque;
	ssize_t n;
	do { n = read(m->android_fd, buf, size); } while (n < 0 && errno == EINTR);
	return n > 0 ? (int)n : n == 0 ? AVERROR_EOF : AVERROR(errno);
}

static int64_t android_media_seek(void *opaque, int64_t offset, int whence)
{
	mp_media_t *m = opaque;
	if (whence == AVSEEK_SIZE) {
		struct stat st;
		return fstat(m->android_fd, &st) == 0 && S_ISREG(st.st_mode) ? st.st_size : AVERROR(ENOSYS);
	}
	off_t result = lseek(m->android_fd, offset, whence & ~AVSEEK_FORCE);
	return result < 0 ? AVERROR(errno) : result;
}
#endif

static int64_t base_sys_ts = 0;

static inline enum video_format convert_pixel_format(int f)
{
	switch (f) {
	case AV_PIX_FMT_NONE:
		return VIDEO_FORMAT_NONE;
	case AV_PIX_FMT_YUV420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_YUYV422:
		return VIDEO_FORMAT_YUY2;
	case AV_PIX_FMT_YUV422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV422P10LE:
		return VIDEO_FORMAT_I210;
	case AV_PIX_FMT_YUV444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_YUV444P12LE:
		return VIDEO_FORMAT_I412;
	case AV_PIX_FMT_UYVY422:
		return VIDEO_FORMAT_UYVY;
	case AV_PIX_FMT_YVYU422:
		return VIDEO_FORMAT_YVYU;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_RGBA:
		return VIDEO_FORMAT_RGBA;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_YUVA420P:
		return VIDEO_FORMAT_I40A;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_YUVA422P:
		return VIDEO_FORMAT_I42A;
	case AV_PIX_FMT_YUVA444P:
		return VIDEO_FORMAT_YUVA;
	case AV_PIX_FMT_YUVA444P12LE:
		return VIDEO_FORMAT_YA2L;
	case AV_PIX_FMT_BGR0:
		return VIDEO_FORMAT_BGRX;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	default:;
	}

	return VIDEO_FORMAT_NONE;
}

static inline enum audio_format convert_sample_format(int f)
{
	switch (f) {
	case AV_SAMPLE_FMT_U8:
		return AUDIO_FORMAT_U8BIT;
	case AV_SAMPLE_FMT_S16:
		return AUDIO_FORMAT_16BIT;
	case AV_SAMPLE_FMT_S32:
		return AUDIO_FORMAT_32BIT;
	case AV_SAMPLE_FMT_FLT:
		return AUDIO_FORMAT_FLOAT;
	case AV_SAMPLE_FMT_U8P:
		return AUDIO_FORMAT_U8BIT_PLANAR;
	case AV_SAMPLE_FMT_S16P:
		return AUDIO_FORMAT_16BIT_PLANAR;
	case AV_SAMPLE_FMT_S32P:
		return AUDIO_FORMAT_32BIT_PLANAR;
	case AV_SAMPLE_FMT_FLTP:
		return AUDIO_FORMAT_FLOAT_PLANAR;
	default:;
	}

	return AUDIO_FORMAT_UNKNOWN;
}

static inline enum speaker_layout convert_speaker_layout(uint8_t channels)
{
	switch (channels) {
	case 0:
		return SPEAKERS_UNKNOWN;
	case 1:
		return SPEAKERS_MONO;
	case 2:
		return SPEAKERS_STEREO;
	case 3:
		return SPEAKERS_2POINT1;
	case 4:
		return SPEAKERS_4POINT0;
	case 5:
		return SPEAKERS_4POINT1;
	case 6:
		return SPEAKERS_5POINT1;
	case 8:
		return SPEAKERS_7POINT1;
	default:
		return SPEAKERS_UNKNOWN;
	}
}

static inline enum video_colorspace convert_color_space(enum AVColorSpace s, enum AVColorTransferCharacteristic trc,
							enum AVColorPrimaries color_primaries)
{
	switch (s) {
	case AVCOL_SPC_BT709:
		return (trc == AVCOL_TRC_IEC61966_2_1) ? VIDEO_CS_SRGB : VIDEO_CS_709;
	case AVCOL_SPC_FCC:
	case AVCOL_SPC_BT470BG:
	case AVCOL_SPC_SMPTE170M:
	case AVCOL_SPC_SMPTE240M:
		return VIDEO_CS_601;
	case AVCOL_SPC_BT2020_NCL:
		return (trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ;
	default:
		return (color_primaries == AVCOL_PRI_BT2020)
			       ? ((trc == AVCOL_TRC_ARIB_STD_B67) ? VIDEO_CS_2100_HLG : VIDEO_CS_2100_PQ)
			       : VIDEO_CS_DEFAULT;
	}
}

static inline enum video_range_type convert_color_range(enum AVColorRange r)
{
	return r == AVCOL_RANGE_JPEG ? VIDEO_RANGE_FULL : VIDEO_RANGE_DEFAULT;
}

static inline struct mp_decode *get_packet_decoder(mp_media_t *media, const AVPacket *pkt)
{
	if (media->has_audio && pkt->stream_index == media->a.stream->index)
		return &media->a;
	if (media->has_video && pkt->stream_index == media->v.stream->index)
		return &media->v;

	return NULL;
}

void mp_media_free_packet(struct mp_media *media, AVPacket *pkt)
{
	av_packet_unref(pkt);
	da_push_back(media->packet_pool, &pkt);
}

static int mp_media_next_packet(mp_media_t *media)
{
	AVPacket *pkt;
	AVPacket **const cached = da_end(media->packet_pool);
	if (cached) {
		pkt = *cached;
		da_pop_back(media->packet_pool);
	} else {
		pkt = av_packet_alloc();
	}

	int ret = av_read_frame(media->fmt, pkt);
	if (ret < 0) {
		if (ret != AVERROR_EOF && ret != AVERROR_EXIT)
			blog(LOG_WARNING, "MP: av_read_frame failed: %s (%d)", av_err2str(ret), ret);
		return ret;
	}

	struct mp_decode *d = get_packet_decoder(media, pkt);
	if (d && pkt->size) {
		mp_decode_push_packet(d, pkt);
	} else {
		mp_media_free_packet(media, pkt);
	}

	return ret;
}

static inline bool mp_media_ready_to_start(mp_media_t *m)
{
	if (m->has_audio && !m->a.eof && !m->a.frame_ready)
		return false;
	if (m->has_video && !m->v.eof && !m->v.frame_ready)
		return false;
	return true;
}

static inline bool mp_decode_frame(struct mp_decode *d)
{
	return d->frame_ready || mp_decode_next(d);
}

static inline int get_sws_colorspace(enum AVColorSpace cs)
{
	switch (cs) {
	case AVCOL_SPC_BT709:
		return SWS_CS_ITU709;
	case AVCOL_SPC_FCC:
		return SWS_CS_FCC;
	case AVCOL_SPC_BT470BG:
		return SWS_CS_ITU624;
	case AVCOL_SPC_SMPTE170M:
		return SWS_CS_SMPTE170M;
	case AVCOL_SPC_SMPTE240M:
		return SWS_CS_SMPTE240M;
	case AVCOL_SPC_BT2020_NCL:
		return SWS_CS_BT2020;
	default:
		break;
	}

	return SWS_CS_ITU709;
}

static inline int get_sws_range(enum AVColorRange r)
{
	return r == AVCOL_RANGE_JPEG ? 1 : 0;
}

#define FIXED_1_0 (1 << 16)

static bool mp_media_init_scaling(mp_media_t *m)
{
	int space = get_sws_colorspace(m->v.frame->colorspace);
	int range = get_sws_range(m->v.frame->color_range);
	const int *coeff = sws_getCoefficients(space);

	m->swscale = sws_getCachedContext(NULL, m->v.frame->width, m->v.frame->height, m->v.frame->format,
					  m->v.frame->width, m->v.frame->height, m->scale_format, SWS_POINT, NULL, NULL,
					  NULL);
	if (!m->swscale) {
		blog(LOG_WARNING, "MP: Failed to initialize scaler");
		return false;
	}

	sws_setColorspaceDetails(m->swscale, coeff, range, coeff, range, 0, FIXED_1_0, FIXED_1_0);

	int ret = av_image_alloc(m->scale_pic, m->scale_linesizes, m->v.frame->width, m->v.frame->height,
				 m->scale_format, 32);
	if (ret < 0) {
		blog(LOG_WARNING, "MP: Failed to create scale pic data");
		return false;
	}

	return true;
}

static bool mp_media_update_scaling(mp_media_t *m)
{
	AVFrame *f = m->v.frame;
	if (!m->scale_initialized || m->scale_input_width != f->width ||
	    m->scale_input_height != f->height || m->scale_input_format != f->format ||
	    m->scale_input_colorspace != f->colorspace || m->scale_input_range != f->color_range) {
		sws_freeContext(m->swscale);
		m->swscale = NULL;
		av_freep(&m->scale_pic[0]);
		memset(m->scale_pic, 0, sizeof(m->scale_pic));
		memset(m->scale_linesizes, 0, sizeof(m->scale_linesizes));
		m->scale_initialized = false;
#ifdef __ANDROID__
		if (f->format == AV_PIX_FMT_MEDIACODEC) {
			m->scale_format = f->format;
			m->scale_input_width = f->width;
			m->scale_input_height = f->height;
			m->scale_input_format = f->format;
			m->scale_input_colorspace = f->colorspace;
			m->scale_input_range = f->color_range;
			m->scale_initialized = true;
			return true;
		}
#endif
		m->scale_format = closest_format(f->format);
		if (m->scale_format != f->format && !mp_media_init_scaling(m))
			return false;
		m->scale_input_width = f->width;
		m->scale_input_height = f->height;
		m->scale_input_format = f->format;
		m->scale_input_colorspace = f->colorspace;
		m->scale_input_range = f->color_range;
		m->scale_initialized = true;
	}

	return true;
}

bool mp_media_prepare_frames(mp_media_t *m)
{
	bool actively_seeking = m->seek_next_ts && m->pause;

	while (!mp_media_ready_to_start(m)) {
		if (!m->eof) {
			int ret = mp_media_next_packet(m);
			if (ret == AVERROR_EOF || ret == AVERROR_EXIT) {
				if (!actively_seeking) {
					m->eof = true;
				} else {
					break;
				}
			} else if (ret < 0) {
				return false;
			}
		}

		/* kind of a cheap fix, but because a stinger might be
		 * interrupted and restart playback, the request_preload signal
		 * might happen when the current frame is invalid, so clear out
		 * these pointers to signify they're not valid. (the obsframe
		 * structure is only used in the media thread, so this isn't a
		 * threading issue) */
		m->obsframe.data[0] = NULL;

		if (m->has_video && !mp_decode_frame(&m->v))
			return false;
		if (m->has_audio && !mp_decode_frame(&m->a))
			return false;
	}

	if (m->has_video && m->v.frame_ready && !mp_media_update_scaling(m))
		return false;

	return true;
}

static inline int64_t mp_media_get_next_min_pts(mp_media_t *m)
{
	int64_t min_next_ns = 0x7FFFFFFFFFFFFFFFLL;

	if (m->has_video && m->v.frame_ready) {
		if (m->v.frame_pts < min_next_ns)
			min_next_ns = m->v.frame_pts;
	}
	if (m->has_audio && m->a.frame_ready) {
		if (m->a.frame_pts < min_next_ns)
			min_next_ns = m->a.frame_pts;
	}

	return min_next_ns;
}

static inline int64_t mp_media_get_base_pts(mp_media_t *m)
{
	int64_t base_ts = 0;

	if (m->has_video && m->v.next_pts > base_ts)
		base_ts = m->v.next_pts;
	if (m->has_audio && m->a.next_pts > base_ts)
		base_ts = m->a.next_pts;

	return base_ts;
}

/* maximum timestamp variance in nanoseconds */
#define MAX_TS_VAR 2000000000LL

static inline bool mp_is_network_or_uri_input(const mp_media_t *m)
{
	if (!m->is_local_file)
		return true;
	return m->path && strstr(m->path, "://") != NULL && strncmp(m->path, "content://", 10) != 0 &&
	       strncmp(m->path, "file://", 7) != 0;
}

static inline bool mp_media_can_play_frame(mp_media_t *m, struct mp_decode *d)
{
	if (m->full_decode)
		return d->frame_ready;
	return d->frame_ready && (d->frame_pts <= m->next_pts_ns || (d->frame_pts - m->next_pts_ns > MAX_TS_VAR));
}

void mp_media_next_audio(mp_media_t *m)
{
	struct mp_decode *d = &m->a;
	struct obs_source_audio audio = {0};
	AVFrame *f = d->frame;

	if (!mp_media_can_play_frame(m, d))
		return;

	d->frame_ready = false;
	if (!m->a_cb)
		return;

	for (size_t i = 0; i < MAX_AV_PLANES; i++)
		audio.data[i] = f->data[i];

	audio.samples_per_sec = f->sample_rate * m->speed / 100;
	audio.speakers = convert_speaker_layout(f->ch_layout.nb_channels);
	audio.format = convert_sample_format(f->format);
	audio.frames = f->nb_samples;
	audio.timestamp = m->full_decode ? d->frame_pts
					 : m->base_ts + d->frame_pts - m->start_ts + m->play_sys_ts - base_sys_ts;

	if (audio.format == AUDIO_FORMAT_UNKNOWN)
		return;

	m->a_cb(m->opaque, &audio);
}

void mp_media_next_video(mp_media_t *m, bool preload)
{
	struct mp_decode *d = &m->v;
	struct obs_source_frame *frame = &m->obsframe;
	enum video_format new_format;
	enum video_colorspace new_space;
	enum video_range_type new_range;
	AVFrame *f = d->frame;

	if (!preload) {
		if (!mp_media_can_play_frame(m, d))
			return;

		d->frame_ready = false;

		if (!m->v_cb)
			return;
	} else if (!d->frame_ready) {
		return;
	}

	if (!f->width || !f->height) {
		blog(LOG_ERROR, "MP: media frame width or height are zero ('%s': %" PRIu32 "x%" PRIu32 ")",
		     mp_is_network_or_uri_input(m) ? "<network input>" : m->path, f->width, f->height);
		return;
	}

#ifdef __ANDROID__
	if (d->android_surface && f->format == AV_PIX_FMT_MEDIACODEC) {
		const AVCodecParameters *cp = d->stream ? d->stream->codecpar : NULL;
		const enum AVColorSpace av_spc =
			(f->colorspace != AVCOL_SPC_UNSPECIFIED || !cp) ? f->colorspace : cp->color_space;
		const enum AVColorTransferCharacteristic av_trc =
			(f->color_trc != AVCOL_TRC_UNSPECIFIED || !cp) ? f->color_trc : cp->color_trc;
		const enum AVColorPrimaries av_pri =
			(f->color_primaries != AVCOL_PRI_UNSPECIFIED || !cp) ? f->color_primaries : cp->color_primaries;
		const enum AVColorRange av_rng =
			(f->color_range != AVCOL_RANGE_UNSPECIFIED || !cp) ? f->color_range : cp->color_range;
		const bool is_bt2020 = av_spc == AVCOL_SPC_BT2020_NCL || av_spc == AVCOL_SPC_BT2020_CL ||
				       av_pri == AVCOL_PRI_BT2020;
		new_space = convert_color_space(av_spc, av_trc, av_pri);
		new_range = m->force_range == VIDEO_RANGE_DEFAULT ? convert_color_range(av_rng) : m->force_range;
		enum video_trc trc = VIDEO_TRC_DEFAULT;
		switch (av_trc) {
		case AVCOL_TRC_BT709:
		case AVCOL_TRC_GAMMA22:
		case AVCOL_TRC_GAMMA28:
		case AVCOL_TRC_SMPTE170M:
		case AVCOL_TRC_SMPTE240M:
		case AVCOL_TRC_IEC61966_2_1:
			trc = VIDEO_TRC_SRGB;
			break;
		case AVCOL_TRC_SMPTE2084:
			trc = VIDEO_TRC_PQ;
			break;
		case AVCOL_TRC_ARIB_STD_B67:
			trc = VIDEO_TRC_HLG;
			break;
		default:
			break;
		}
		if (!m->is_local_file && !d->got_first_keyframe) {
			if (!(f->flags & AV_FRAME_FLAG_KEY))
				return;
			d->got_first_keyframe = true;
		}
		AVMediaCodecBuffer *mc_buf = (AVMediaCodecBuffer *)f->data[3];
		int v_width = f->width;
		int v_height = f->height;
		const bool full_range_fallback = (new_range == VIDEO_RANGE_FULL);
		const int rel = mc_buf ? av_mediacodec_release_buffer(mc_buf, full_range_fallback ? 0 : 1)
				       : AVERROR_INVALIDDATA;
		av_frame_unref(f);
		if (preload)
			d->frame_ready = false;
		if (full_range_fallback) {
			blog(LOG_INFO, "MP: full-range video on MediaCodec Surface; falling back to ByteBuffer decode");
			if (m->v_gpu_fail_cb)
				m->v_gpu_fail_cb(m->opaque);
			return;
		}
		if (rel < 0) {
			blog(LOG_WARNING, "MP: av_mediacodec_release_buffer failed (%d)", rel);
			if (m->v_gpu_fail_cb)
				m->v_gpu_fail_cb(m->opaque);
			return;
		}
		if (m->v_gpu_cb)
			m->v_gpu_cb(m->opaque, (uint32_t)v_width, (uint32_t)v_height, new_space, new_range, trc,
				    is_bt2020, d->android_high_bit_depth, d->max_luminance, preload);
		return;
	}
#endif

	bool flip = false;
	if (m->swscale) {
		int ret = sws_scale(m->swscale, (const uint8_t *const *)f->data, f->linesize, 0, f->height,
				    m->scale_pic, m->scale_linesizes);
		if (ret < 0)
			return;

		flip = m->scale_linesizes[0] < 0 && m->scale_linesizes[1] == 0;
		for (size_t i = 0; i < 4; i++) {
			frame->data[i] = m->scale_pic[i];
			frame->linesize[i] = abs(m->scale_linesizes[i]);
		}

	} else {
		flip = f->linesize[0] < 0 && f->linesize[1] == 0;

		for (size_t i = 0; i < MAX_AV_PLANES; i++) {
			frame->data[i] = f->data[i];
			frame->linesize[i] = abs(f->linesize[i]);
		}
	}

	if (flip)
		frame->data[0] -= frame->linesize[0] * ((size_t)f->height - 1);

	new_format = convert_pixel_format(m->scale_format);
	new_space = convert_color_space(f->colorspace, f->color_trc, f->color_primaries);
	new_range = m->force_range == VIDEO_RANGE_DEFAULT ? convert_color_range(f->color_range) : m->force_range;

	if (new_format != frame->format || new_space != m->cur_space || new_range != m->cur_range) {
		bool success;

		frame->format = new_format;
		frame->full_range = new_range == VIDEO_RANGE_FULL;

		success = video_format_get_parameters_for_format(new_space, new_range, new_format, frame->color_matrix,
								 frame->color_range_min, frame->color_range_max);

		frame->format = new_format;
		m->cur_space = new_space;
		m->cur_range = new_range;

		if (!success) {
			frame->format = VIDEO_FORMAT_NONE;
			return;
		}
	}

	if (frame->format == VIDEO_FORMAT_NONE)
		return;

	frame->timestamp = m->full_decode ? d->frame_pts
					  : (m->base_ts + d->frame_pts - m->start_ts + m->play_sys_ts - base_sys_ts);

	frame->width = f->width;
	frame->height = f->height;
	frame->max_luminance = d->max_luminance;
	frame->flip = flip;
	frame->flags = m->is_linear_alpha ? OBS_SOURCE_FRAME_LINEAR_ALPHA : 0;
	switch (f->color_trc) {
	case AVCOL_TRC_BT709:
	case AVCOL_TRC_GAMMA22:
	case AVCOL_TRC_GAMMA28:
	case AVCOL_TRC_SMPTE170M:
	case AVCOL_TRC_SMPTE240M:
	case AVCOL_TRC_IEC61966_2_1:
		frame->trc = VIDEO_TRC_SRGB;
		break;
	case AVCOL_TRC_SMPTE2084:
		frame->trc = VIDEO_TRC_PQ;
		break;
	case AVCOL_TRC_ARIB_STD_B67:
		frame->trc = VIDEO_TRC_HLG;
		break;
	default:
		frame->trc = VIDEO_TRC_DEFAULT;
	}

	if (!m->is_local_file && !d->got_first_keyframe) {
		if (!(f->flags & AV_FRAME_FLAG_KEY))
			return;

		d->got_first_keyframe = true;
	}

	if (preload) {
		if (m->seek_next_ts && m->v_seek_cb) {
			m->v_seek_cb(m->opaque, frame);
		} else if (!m->request_preload) {
			m->v_preload_cb(m->opaque, frame);
		}
	} else {
		m->v_cb(m->opaque, frame);
	}
}

static void mp_media_calc_next_ns(mp_media_t *m)
{
	int64_t min_next_ns = mp_media_get_next_min_pts(m);
	int64_t delta = min_next_ns - m->next_pts_ns;

	if (m->seek_next_ts) {
		delta = 0;
		m->seek_next_ts = false;
	} else {
#ifdef _DEBUG
		assert(delta >= 0);
#endif
		if (delta < 0)
			delta = 0;
		if (delta > 3000000000)
			delta = 0;
	}

	m->next_ns += delta;
	m->next_pts_ns = min_next_ns;
}

static void seek_to(mp_media_t *m, int64_t pos)
{
	AVStream *stream = m->fmt->streams[0];
	int64_t seek_pos = pos;
	int seek_flags;

	if (m->fmt->duration == AV_NOPTS_VALUE)
		seek_flags = AVSEEK_FLAG_FRAME;
	else
		seek_flags = AVSEEK_FLAG_BACKWARD;

	int64_t seek_target = seek_flags == AVSEEK_FLAG_BACKWARD
				      ? av_rescale_q(seek_pos, AV_TIME_BASE_Q, stream->time_base)
				      : seek_pos;

	if (m->is_local_file) {
		int ret = av_seek_frame(m->fmt, 0, seek_target, seek_flags);
		if (ret < 0) {
			blog(LOG_WARNING, "MP: Failed to seek: %s", av_err2str(ret));
		}
	}

	if (m->has_video && m->is_local_file) {
		mp_decode_flush(&m->v);
		if (m->seek_next_ts && m->pause && m->v_preload_cb && mp_media_prepare_frames(m))
			mp_media_next_video(m, true);
	}
	if (m->has_audio && m->is_local_file)
		mp_decode_flush(&m->a);
}

static bool mp_media_abort_requested(mp_media_t *m)
{
	bool abort = false;
	pthread_mutex_lock(&m->mutex);
	abort = m->kill || m->stopping || m->reset;
	pthread_mutex_unlock(&m->mutex);
	return abort;
}

static void mp_decode_drop_frame(struct mp_decode *d)
{
	AVFrame *frame = d->in_frame;

#ifdef __ANDROID__
	if (d->android_surface && frame && frame->format == AV_PIX_FMT_MEDIACODEC && frame->data[3])
		av_mediacodec_release_buffer((AVMediaCodecBuffer *)frame->data[3], 0);
#endif
	if (d->in_frame)
		av_frame_unref(d->in_frame);
	if (d->hw_frame && d->hw_frame != d->in_frame)
		av_frame_unref(d->hw_frame);
	if (d->sw_frame && d->sw_frame != d->in_frame)
		av_frame_unref(d->sw_frame);
	d->frame_ready = false;
	d->frame = NULL;
}

static void mp_decode_restore_frame(struct mp_decode *d, AVFrame *held, int64_t frame_pts, int64_t next_pts)
{
	if (!d->in_frame)
		return;
	av_frame_unref(d->in_frame);
	av_frame_move_ref(d->in_frame, held);
	d->frame = d->in_frame;
	d->frame_pts = frame_pts;
	d->next_pts = next_pts;
	d->eof = false;
	d->frame_ready = true;
}

/* Decode forward from the demux keyframe, dropping audio/video frames earlier
 * than target_ns so the ready frame is at the requested position instead of the
 * preceding keyframe. Discarded frames are unreferenced immediately; when the
 * target lies past EOF the last decoded frame of each stream is restored. */
static bool mp_media_decode_discard_before_target(mp_media_t *m, int64_t target_ns)
{
	bool video_done = !m->has_video;
	bool audio_done = !m->has_audio;
	AVFrame *last_video = NULL;
	AVFrame *last_audio = NULL;
	bool have_last_video = false;
	bool have_last_audio = false;
	int64_t last_video_pts = 0, last_video_next = 0;
	int64_t last_audio_pts = 0, last_audio_next = 0;
	bool interrupted = false;
	bool ok = true;
	int64_t audio_target_ns = target_ns;

	while (!(video_done && audio_done)) {
		if (mp_media_abort_requested(m)) {
			interrupted = true;
			break;
		}

		if (m->has_video && !video_done) {
			if (m->v.frame_ready) {
				if (m->v.frame_pts >= target_ns) {
					video_done = true;
					if (m->v.frame_pts > audio_target_ns)
						audio_target_ns = m->v.frame_pts;
				} else {
					AVFrame *src = m->v.frame ? m->v.frame : m->v.in_frame;
					if (!last_video)
						last_video = av_frame_alloc();
					if (last_video && src) {
						av_frame_unref(last_video);
						have_last_video = av_frame_ref(last_video, src) == 0;
					} else {
						have_last_video = false;
					}
					if (have_last_video) {
						last_video_pts = m->v.frame_pts;
						last_video_next = m->v.next_pts;
					}
					mp_decode_drop_frame(&m->v);
				}
			} else if (m->v.eof) {
				video_done = true;
			}
		}

		if (m->has_audio && !audio_done) {
			if (m->a.frame_ready) {
				/* Wait for the video target frame to be known so audio
				 * never starts ahead of the video frame we resume at. */
				if (video_done && m->a.frame_pts >= audio_target_ns) {
					audio_done = true;
				} else if (video_done) {
					AVFrame *src = m->a.frame ? m->a.frame : m->a.in_frame;
					if (!last_audio)
						last_audio = av_frame_alloc();
					if (last_audio && src) {
						av_frame_unref(last_audio);
						have_last_audio = av_frame_ref(last_audio, src) == 0;
					} else {
						have_last_audio = false;
					}
					if (have_last_audio) {
						last_audio_pts = m->a.frame_pts;
						last_audio_next = m->a.next_pts;
					}
					mp_decode_drop_frame(&m->a);
				}
			} else if (m->a.eof) {
				audio_done = true;
			}
		}

		if (video_done && audio_done)
			break;

		const bool need_video = m->has_video && !video_done && !m->v.frame_ready && !m->v.eof;
		const bool need_audio = m->has_audio && !audio_done && !m->a.frame_ready && !m->a.eof;
		if (!need_video && !need_audio) {
			if (m->has_video && !video_done && !m->v.frame_ready)
				video_done = true;
			if (m->has_audio && !audio_done && !m->a.frame_ready)
				audio_done = true;
			continue;
		}

		if (!m->eof) {
			int ret = mp_media_next_packet(m);
			if (ret == AVERROR_EOF || ret == AVERROR_EXIT) {
				m->eof = true;
			} else if (ret < 0) {
				ok = false;
				break;
			}
		}

		m->obsframe.data[0] = NULL;

		if (need_video && !mp_decode_frame(&m->v)) {
			ok = false;
			break;
		}
		if (need_audio && !mp_decode_frame(&m->a)) {
			ok = false;
			break;
		}
	}

	if (ok && !interrupted) {
		if (m->has_video && !m->v.frame_ready && have_last_video)
			mp_decode_restore_frame(&m->v, last_video, last_video_pts, last_video_next);
		if (m->has_audio && !m->a.frame_ready && have_last_audio)
			mp_decode_restore_frame(&m->a, last_audio, last_audio_pts, last_audio_next);
	}

	av_frame_free(&last_video);
	av_frame_free(&last_audio);
	return ok && !interrupted;
}

/* Initial resume seek: keep the existing demux keyframe fallback, but decode
 * forward on the worker thread to the requested position before presenting or
 * resuming playback. Only used for the initial reopen seek, leaving normal
 * user seeks and other media sources on the existing path. */
static bool seek_to_exact(mp_media_t *m, int64_t pos)
{
	AVStream *stream = NULL;
	int stream_index = 0;

	if (m->has_video && m->v.stream) {
		stream = m->v.stream;
		stream_index = stream->index;
	} else if (m->has_audio && m->a.stream) {
		stream = m->a.stream;
		stream_index = stream->index;
	} else if (m->fmt && m->fmt->nb_streams > 0) {
		stream = m->fmt->streams[0];
		stream_index = 0;
	}
	if (!stream)
		return false;

	int seek_flags;
	if (m->fmt->duration == AV_NOPTS_VALUE)
		seek_flags = AVSEEK_FLAG_FRAME;
	else
		seek_flags = AVSEEK_FLAG_BACKWARD;

	int64_t seek_target = seek_flags == AVSEEK_FLAG_BACKWARD
				      ? av_rescale_q(pos, AV_TIME_BASE_Q, stream->time_base)
				      : pos;

	if (m->is_local_file) {
		int ret = av_seek_frame(m->fmt, stream_index, seek_target, seek_flags);
		if (ret < 0)
			blog(LOG_WARNING, "MP: Failed to seek: %s", av_err2str(ret));

		if (m->has_video)
			mp_decode_flush(&m->v);
		if (m->has_audio)
			mp_decode_flush(&m->a);
		m->eof = false;

		if (!mp_media_decode_discard_before_target(m, pos * 1000)) {
			if (!mp_media_abort_requested(m))
				blog(LOG_WARNING, "MP: Initial exact seek decode failed");
			return false;
		}
	}

	if (m->pause && m->seek_next_ts && m->v_preload_cb && m->has_video) {
		if (mp_media_prepare_frames(m))
			mp_media_next_video(m, true);
	}
	return true;
}

bool mp_media_reset(mp_media_t *m)
{
	bool stopping;
	bool active;

	int64_t next_ts = mp_media_get_base_pts(m);
	int64_t offset = next_ts - m->next_pts_ns;
	int64_t start_time = m->fmt->start_time;
	if (start_time == AV_NOPTS_VALUE)
		start_time = 0;

	m->eof = false;
	m->base_ts += next_ts;
	m->seek_next_ts = false;

	seek_to(m, start_time);

	pthread_mutex_lock(&m->mutex);
	stopping = m->stopping;
	active = m->active;
	m->stopping = false;
	pthread_mutex_unlock(&m->mutex);

	if (!mp_media_prepare_frames(m))
		return false;

	if (active) {
		if (!m->play_sys_ts)
			m->play_sys_ts = (int64_t)os_gettime_ns();
		m->start_ts = m->next_pts_ns = mp_media_get_next_min_pts(m);
		if (m->next_ns)
			m->next_ns += offset;
	} else {
		m->start_ts = m->next_pts_ns = mp_media_get_next_min_pts(m);
		m->play_sys_ts = (int64_t)os_gettime_ns();
		m->next_ns = 0;
	}

	/* Do not clear m->pause here: a pause request may already have been
	 * applied before the worker's startup reset, and explicit stop/restart
	 * paths clear pause themselves (mp_media_play/mp_media_stop/eof). */

	if (!active && m->is_local_file && m->v_preload_cb)
		mp_media_next_video(m, true);
	if (stopping && m->stop_cb)
		m->stop_cb(m->opaque);
	return true;
}

static inline bool mp_media_sleep(mp_media_t *m)
{
	bool timeout = false;

	if (!m->next_ns) {
		m->next_ns = os_gettime_ns();
	} else {
		const uint64_t t = os_gettime_ns();
		if (m->next_ns > t) {
			const uint32_t delta_ms = (uint32_t)((m->next_ns - t + 500000) / 1000000);
			if (delta_ms > 0) {
				static const uint32_t timeout_ms = 200;
				timeout = delta_ms > timeout_ms;
				os_sleep_ms(timeout ? timeout_ms : delta_ms);
			}
		}
	}

	return timeout;
}

bool mp_media_eof(mp_media_t *m)
{
	bool v_ended = !m->has_video || !m->v.frame_ready;
	bool a_ended = !m->has_audio || !m->a.frame_ready;
	bool eof = v_ended && a_ended;

	if (eof) {
		bool looping;
		bool hold;

		pthread_mutex_lock(&m->mutex);
		looping = m->looping;
		if (!looping) {
			m->active = false;
			m->stopping = true;
			m->pause = false;
		}
		hold = !looping && m->hold_at_eof;
		if (hold) {
			/* A control request queued before EOF must not reposition the finished item. */
			m->reset = false;
			m->seek = false;
			m->reset_ts = false;
			m->preload_frame = false;
		}
		pthread_mutex_unlock(&m->mutex);

		if (hold) {
			/* Keep the final timestamp/frame and notify once. The worker
			 * then blocks on the semaphore until killed; the caller must
			 * destroy the media rather than reuse it. */
			if (m->stop_cb)
				m->stop_cb(m->opaque);
		} else {
			mp_media_reset(m);
		}
	}

	return eof;
}

static int interrupt_callback(void *data)
{
	mp_media_t *m = data;
	bool stop = false;
	uint64_t ts = os_gettime_ns();

	if ((ts - m->interrupt_poll_ts) > 20000000) {
		pthread_mutex_lock(&m->mutex);
		stop = m->kill || m->stopping;
		pthread_mutex_unlock(&m->mutex);

		m->interrupt_poll_ts = ts;
	}

	return stop;
}

static bool init_avformat(mp_media_t *m)
{
	const AVInputFormat *format = NULL;

	if (m->format_name && *m->format_name) {
		format = av_find_input_format(m->format_name);
		if (!format) {
			if (mp_is_network_or_uri_input(m))
				blog(LOG_INFO, "MP: Unable to find input format '%s'", m->format_name);
			else
				blog(LOG_INFO, "MP: Unable to find input format for '%s'", m->path);
		}
	}

	AVDictionary *opts = NULL;
	const bool is_rist = strncmp(m->path, "rist://", 7) == 0;
	const bool is_srt = strncmp(m->path, "srt://", 6) == 0;
	const bool is_rtsp = strncmp(m->path, "rtsp://", 7) == 0 || strncmp(m->path, "rtsps://", 8) == 0;
	if (m->buffering && !m->is_local_file && !is_rist)
		av_dict_set_int(&opts, "buffer_size", m->buffering, 0);

	if (m->ffmpeg_options) {
		int ret = av_dict_parse_string(&opts, m->ffmpeg_options, "=", " ", 0);
		if (ret)
			blog(LOG_WARNING, "Failed to parse FFmpeg options: %s (options redacted)", av_err2str(ret));
	}

	m->fmt = avformat_alloc_context();
	if (!m->fmt) { av_dict_free(&opts); return false; }
#ifdef __ANDROID__
	if (m->is_local_file && strncmp(m->path, "content://", 10) == 0) {
		m->android_fd = obs_android_storage_open(m->path, "r");
		if (m->android_fd < 0) {
			blog(LOG_WARNING, "MP: Cannot open Android document: %s", m->path);
			av_dict_free(&opts);
			return false;
		}
		uint8_t *buffer = av_malloc(32768);
		if (buffer)
			m->android_io = avio_alloc_context(buffer, 32768, 0, m, android_media_read, NULL,
						  android_media_seek);
		if (!m->android_io) {
			av_free(buffer);
			av_dict_free(&opts);
			return false;
		}
		m->fmt->pb = m->android_io;
		m->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
	}
#endif
	if (m->buffering == 0) {
		m->fmt->flags |= AVFMT_FLAG_NOBUFFER;
	}
	if (!m->is_local_file) {
		if (is_rtsp) {
			/* FFmpeg 8 uses timeout for RTSP socket I/O. Respect explicit source options. */
			av_dict_set(&opts, "timeout", "30000000", AV_DICT_DONT_OVERWRITE);
		} else if (!is_rist) {
			av_dict_set(&opts, "rw_timeout", is_srt ? "5000000" : "30000000", AV_DICT_DONT_OVERWRITE);
		}
		m->fmt->interrupt_callback.callback = interrupt_callback;
		m->fmt->interrupt_callback.opaque = m;
	}

	int ret = avformat_open_input(&m->fmt, m->path, format, opts ? &opts : NULL);
	av_dict_free(&opts);

	if (ret < 0) {
		if (!m->reconnecting) {
			if (mp_is_network_or_uri_input(m))
				blog(LOG_WARNING, "MP: Failed to open network input: %s", av_err2str(ret));
			else
				blog(LOG_WARNING, "MP: Failed to open media: '%s': %s", m->path, av_err2str(ret));
		}
		return false;
	}

	ret = avformat_find_stream_info(m->fmt, NULL);
	if (ret < 0) {
		blog(LOG_WARNING, "MP: Failed to find stream info: %s", av_err2str(ret));
		return false;
	}

	m->reconnecting = false;
	m->has_video = mp_decode_init(m, AVMEDIA_TYPE_VIDEO, m->hw);
	m->has_audio = mp_decode_init(m, AVMEDIA_TYPE_AUDIO, m->hw);

	if (!m->has_video && !m->has_audio) {
		blog(LOG_WARNING, "MP: Could not initialize an audio or video decoder");
		return false;
	}

	return true;
}

static void reset_ts(mp_media_t *m)
{
	m->base_ts += mp_media_get_base_pts(m);
	m->play_sys_ts = (int64_t)os_gettime_ns();
	m->start_ts = m->next_pts_ns = mp_media_get_next_min_pts(m);
	m->next_ns = 0;
}

bool mp_media_init2(mp_media_t *m)
{
	if (!init_avformat(m)) {
		return false;
	}
	return true;
}

static inline bool mp_media_thread(mp_media_t *m)
{
	os_set_thread_name("mp_media_thread");

	if (!mp_media_init2(m)) {
		return false;
	}
	if (!mp_media_reset(m)) {
		return false;
	}

	/* Apply a seek that was queued before the worker entered its loop (initial
	 * reopen position or an early caller seek). Doing it after reset and before
	 * waiting on the semaphore keeps a paused startup at the requested position
	 * and emits the seek frame through the normal paused preload path. */
	pthread_mutex_lock(&m->mutex);
	bool initial_seek = m->seek;
	int64_t initial_seek_pos = m->seek_pos;
	m->seek = false;
	pthread_mutex_unlock(&m->mutex);
	if (initial_seek) {
		m->seek_next_ts = true;
		if (m->initial_seek_exact && m->is_local_file)
			seek_to_exact(m, initial_seek_pos);
		else
			seek_to(m, initial_seek_pos);
	}

	for (;;) {
		bool reset, kill, is_active, seek, pause, reset_time, preload_frame;
		int64_t seek_pos;
		bool timeout = false;

		pthread_mutex_lock(&m->mutex);
		is_active = m->active;
		pause = m->pause;
		pthread_mutex_unlock(&m->mutex);

		if (!is_active || pause) {
			if (os_sem_wait(m->sem) < 0)
				return false;
			if (pause)
				reset_ts(m);
		} else {
			timeout = mp_media_sleep(m);
		}

		pthread_mutex_lock(&m->mutex);

		reset = m->reset;
		kill = m->kill;
		m->reset = false;
		m->kill = false;

		preload_frame = m->preload_frame;
		pause = m->pause;
		seek_pos = m->seek_pos;
		seek = m->seek;
		reset_time = m->reset_ts;
		m->preload_frame = false;
		m->seek = false;
		m->reset_ts = false;

		pthread_mutex_unlock(&m->mutex);

		if (kill) {
			break;
		}
		if (reset) {
			mp_media_reset(m);
			continue;
		}

		if (seek) {
			m->seek_next_ts = true;
			seek_to(m, seek_pos);
			continue;
		}

		if (reset_time) {
			reset_ts(m);
			continue;
		}

		if (pause)
			continue;

		/* see note in mp_media_prepare_frames() for context on the
		 * pointer check */
		if (preload_frame && m->obsframe.data[0] && !is_active) {
			m->v_preload_cb(m->opaque, &m->obsframe);
		}

		/* frames are ready */
		if (is_active && !timeout) {
			if (m->has_video)
				mp_media_next_video(m, false);
			if (m->has_audio)
				mp_media_next_audio(m);

			if (!mp_media_prepare_frames(m))
				return false;
			if (mp_media_eof(m))
				continue;

			mp_media_calc_next_ns(m);
		}
	}

	return true;
}

static void *mp_media_thread_start(void *opaque)
{
	mp_media_t *m = opaque;

	if (!mp_media_thread(m)) {
		if (m->stop_cb) {
			m->stop_cb(m->opaque);
		}
	}

	return NULL;
}

static inline bool mp_media_init_internal(mp_media_t *m, const struct mp_media_info *info)
{
	if (pthread_mutex_init(&m->mutex, NULL) != 0) {
		blog(LOG_WARNING, "MP: Failed to init mutex");
		return false;
	}
	if (os_sem_init(&m->sem, 0) != 0) {
		blog(LOG_WARNING, "MP: Failed to init semaphore");
		return false;
	}

	m->path = info->path ? bstrdup(info->path) : NULL;
	m->format_name = info->format ? bstrdup(info->format) : NULL;
	m->hw = info->hardware_decoding;

	if (info->full_decode)
		return true;

	if (pthread_create(&m->thread, NULL, mp_media_thread_start, m) != 0) {
		blog(LOG_WARNING, "MP: Could not create media thread");
		return false;
	}

	m->thread_valid = true;
	return true;
}

bool mp_media_init(mp_media_t *media, const struct mp_media_info *info)
{
	memset(media, 0, sizeof(*media));
#ifdef __ANDROID__
	media->android_fd = -1;
#endif
	pthread_mutex_init_value(&media->mutex);
	media->opaque = info->opaque;
	media->v_cb = info->v_cb;
	media->a_cb = info->a_cb;
	media->stop_cb = info->stop_cb;
#ifdef __ANDROID__
	media->acquire_native_window = info->acquire_native_window;
	media->release_native_window = info->release_native_window;
	media->v_gpu_cb = info->v_gpu_cb;
	media->v_gpu_fail_cb = info->v_gpu_fail_cb;
#endif
	media->ffmpeg_options = info->ffmpeg_options;
	media->v_seek_cb = info->v_seek_cb;
	media->v_preload_cb = info->v_preload_cb;
	media->force_range = info->force_range;
	media->is_linear_alpha = info->is_linear_alpha;
	media->buffering = info->buffering;
	media->speed = info->speed;
	media->request_preload = info->request_preload;
	media->is_local_file = info->is_local_file;
	media->reconnecting = info->reconnecting;
	/* Cached/full_decode and other existing callers keep the legacy EOF reset. */
	media->hold_at_eof = info->hold_at_eof && !info->full_decode;
	/* Apply the optional startup state before the worker thread starts. */
	if (!info->full_decode && info->initial_active) {
		media->active = true;
		media->looping = false;
		media->pause = info->initial_paused;
		if (info->initial_seek) {
			media->seek = true;
			media->seek_pos = info->initial_seek_ms * 1000;
			media->initial_seek_exact = info->initial_seek_exact;
		}
	}
	da_init(media->packet_pool);

	if (!info->is_local_file || media->speed < 1 || media->speed > 200)
		media->speed = 100;

	static bool initialized = false;
	if (!initialized) {
		avdevice_register_all();
		avformat_network_init();
		initialized = true;
	}

	if (!base_sys_ts)
		base_sys_ts = (int64_t)os_gettime_ns();

	if (!mp_media_init_internal(media, info)) {
		mp_media_free(media);
		return false;
	}

	return true;
}

static void mp_kill_thread(mp_media_t *m)
{
	if (m->thread_valid) {
		pthread_mutex_lock(&m->mutex);
		m->kill = true;
		pthread_mutex_unlock(&m->mutex);
		os_sem_post(m->sem);

		pthread_join(m->thread, NULL);
	}
}

void mp_media_free(mp_media_t *media)
{
	if (!media)
		return;

	mp_media_stop(media);
	mp_kill_thread(media);
	mp_decode_free(&media->v);
	mp_decode_free(&media->a);
	for (size_t i = 0; i < media->packet_pool.num; i++)
		av_packet_free(&media->packet_pool.array[i]);
	da_free(media->packet_pool);
	avformat_close_input(&media->fmt);
#ifdef __ANDROID__
	if (media->android_io) {
		av_freep(&media->android_io->buffer);
		avio_context_free(&media->android_io);
	}
	if (media->android_fd >= 0)
		close(media->android_fd);
#endif
	pthread_mutex_destroy(&media->mutex);
	os_sem_destroy(media->sem);
	sws_freeContext(media->swscale);
	av_freep(&media->scale_pic[0]);
	bfree(media->path);
	bfree(media->format_name);
	memset(media, 0, sizeof(*media));
#ifdef __ANDROID__
	media->android_fd = -1;
#endif
	pthread_mutex_init_value(&media->mutex);
}

void mp_media_play(mp_media_t *m, bool loop, bool reconnecting)
{
	pthread_mutex_lock(&m->mutex);

	if (m->active)
		m->reset = true;

	m->looping = loop;
	m->active = true;
	m->pause = false;
	m->reconnecting = reconnecting;

	pthread_mutex_unlock(&m->mutex);

	os_sem_post(m->sem);
}

void mp_media_play_pause(mp_media_t *m, bool pause)
{
	pthread_mutex_lock(&m->mutex);
	if (m->active) {
		m->pause = pause;
		m->reset_ts = !pause;
	}
	pthread_mutex_unlock(&m->mutex);

	os_sem_post(m->sem);
}

void mp_media_preload_frame(mp_media_t *m)
{
	if (m->request_preload && m->thread_valid && m->v_preload_cb) {
		pthread_mutex_lock(&m->mutex);
		m->preload_frame = true;
		pthread_mutex_unlock(&m->mutex);
		os_sem_post(m->sem);
	}
}

void mp_media_stop(mp_media_t *m)
{
	pthread_mutex_lock(&m->mutex);
	if (m->active) {
		m->reset = true;
		m->active = false;
		m->stopping = true;
		m->pause = false;
	}
	pthread_mutex_unlock(&m->mutex);

	os_sem_post(m->sem);
}

int64_t mp_media_get_current_time(mp_media_t *m)
{
	return mp_media_get_base_pts(m) * (int64_t)m->speed / 100000000LL;
}

int64_t mp_media_get_frames(mp_media_t *m)
{
	int64_t frames = 0;

	if (!m->fmt) {
		return 0;
	}

	int video_stream_index = av_find_best_stream(m->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);

	if (video_stream_index < 0) {
		blog(LOG_WARNING, "MP: Getting number of frames failed: No "
				  "video stream in media file!");
		return 0;
	}

	AVStream *stream = m->fmt->streams[video_stream_index];

	if (stream->nb_frames > 0) {
		frames = stream->nb_frames;
	} else {
		blog(LOG_DEBUG, "MP: nb_frames not set, estimating using frame "
				"rate and duration");
		AVRational avg_frame_rate = stream->avg_frame_rate;
		frames = (int64_t)ceil((double)m->fmt->duration / (double)AV_TIME_BASE * (double)avg_frame_rate.num /
				       (double)avg_frame_rate.den);
	}

	return frames;
}

int64_t mp_media_get_duration(mp_media_t *m)
{
	return m->fmt ? m->fmt->duration : 0;
}

void mp_media_seek(mp_media_t *m, int64_t pos)
{
	pthread_mutex_lock(&m->mutex);
	if (m->active) {
		m->seek = true;
		m->seek_pos = pos * 1000;
	}
	pthread_mutex_unlock(&m->mutex);

	os_sem_post(m->sem);
}
