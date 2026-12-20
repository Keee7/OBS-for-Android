/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "AndroidCodecCapabilities.hpp"

#include <algorithm>
#include <cmath>
#include <obs.h>
#include <obs.hpp>
#include <obs-android.h>
#include <utility/AndroidJniContext.hpp>
#include <QJniEnvironment>
#include <QJniObject>
#include <QByteArray>
#include <QStringList>

static QByteArray findCodec(const char *mime, uint32_t width, uint32_t height, uint32_t num, uint32_t den,
			   uint32_t index = 0, uint32_t bitrate = 0, int mode = 2, int profile = 0, bool p010 = false,
			   bool allowByteBuffer = false)
{
	if (!width || !height || !num || !den)
		return {};
	QJniEnvironment env;
	if (!env.isValid())
		return {};
	auto type = QJniObject::fromString(QString::fromUtf8(mime));
	const QJniObject list = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsCodecCapabilities", "findEncodersProfile",
		"(Ljava/lang/String;IIDIIIZZ)[Ljava/lang/String;", type.object<jstring>(), jint(width), jint(height),
		jdouble(num) / double(den), jint(bitrate), jint(mode), jint(profile), jboolean(p010),
		jboolean(allowByteBuffer));
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return {};
	}
	if (!list.isValid())
		return {};
	auto array = list.object<jobjectArray>();
	if (index >= uint32_t(env->GetArrayLength(array)))
		return {};
	auto item = static_cast<jstring>(env->GetObjectArrayElement(array, jsize(index)));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return {};
	}
	if (!item)
		return {};
	QJniObject name(item);
	env->DeleteLocalRef(item);
	return name.toString().toUtf8();
}

struct CodecCandidateEntry {
	QByteArray tier;
	QByteArray name;
	QByteArray mismatch;
};

static const char *rateModeLabel(int64_t mode)
{
	switch (mode) {
	case 0:
		return "CQ";
	case 1:
		return "VBR";
	case 2:
		return "CBR";
	default:
		return "unknown";
	}
}

static bool findCodecCandidate(const char *mime, uint32_t width, uint32_t height, uint32_t num, uint32_t den,
			       uint32_t index, uint32_t bitrate, int mode, int profile, bool p010,
			       bool allowByteBuffer, CodecCandidateEntry &entry, int &rejectFlags,
			       QByteArray &diagnostics)
{
	entry = {};
	rejectFlags = 0;
	diagnostics.clear();
	if (!width || !height || !num || !den)
		return false;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	auto type = QJniObject::fromString(QString::fromUtf8(mime));
	const jdouble fps = jdouble(num) / double(den);
	const QJniObject list = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsCodecCapabilities", "findEncoderCandidates",
		"(Ljava/lang/String;IIDIIIZZ)[Ljava/lang/String;", type.object<jstring>(), jint(width), jint(height),
		fps, jint(bitrate), jint(mode), jint(profile), jboolean(p010), jboolean(allowByteBuffer));
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return false;
	}
	rejectFlags = int(QJniObject::callStaticMethod<jint>(
		"com/obsproject/studio/ObsCodecCapabilities", "queryEncoderRejectFlags",
		"(Ljava/lang/String;IIDIIIZZ)I", type.object<jstring>(), jint(width), jint(height), fps,
		jint(bitrate), jint(mode), jint(profile), jboolean(p010), jboolean(allowByteBuffer)));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		rejectFlags = 0;
	}
	if (index == 0) {
		const QJniObject diag = QJniObject::callStaticObjectMethod(
			"com/obsproject/studio/ObsCodecCapabilities", "describeEncoderQuery",
			"(Ljava/lang/String;IIDIIIZZ)Ljava/lang/String;", type.object<jstring>(), jint(width),
			jint(height), fps, jint(bitrate), jint(mode), jint(profile), jboolean(p010),
			jboolean(allowByteBuffer));
		if (env->ExceptionCheck())
			env->ExceptionClear();
		else if (diag.isValid())
			diagnostics = diag.toString().toUtf8();
	}
	if (!list.isValid())
		return false;
	auto array = list.object<jobjectArray>();
	if (index >= uint32_t(env->GetArrayLength(array)))
		return false;
	auto item = static_cast<jstring>(env->GetObjectArrayElement(array, jsize(index)));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	if (!item)
		return false;
	QJniObject raw(item);
	env->DeleteLocalRef(item);
	const QStringList parts = raw.toString().split(QLatin1Char('|'));
	if (parts.size() >= 2) {
		entry.tier = parts[0].toUtf8();
		entry.name = parts[1].toUtf8();
		if (parts.size() >= 3)
			entry.mismatch = parts.mid(2).join(QLatin1Char('|')).toUtf8();
	} else {
		entry.tier = "strict";
		entry.name = raw.toString().toUtf8();
	}
	return !entry.name.isEmpty();
}

bool OBSAndroidAvcAvailable(uint32_t width, uint32_t height, uint32_t num, uint32_t den)
{
	return !findCodec("video/avc", width, height, num, den).isEmpty();
}

bool OBSAndroidAvcModeSupported(uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool requireCbr)
{
	if (!width || !height || !fps_num || !fps_den)
		return false;
	if (requireCbr)
		return !findCodec("video/avc", width, height, fps_num, fps_den, 0, 0, 2).isEmpty();
	for (const int mode : {0, 1, 2}) {
		if (!findCodec("video/avc", width, height, fps_num, fps_den, 0, 0, mode).isEmpty())
			return true;
	}
	return false;
}

static bool hasHardwareEncoder(const char *mime, jint mode, jint profile = 0, bool p010 = false)
{
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	const auto type = QJniObject::fromString(QString::fromUtf8(mime));
	const jboolean ok = QJniObject::callStaticMethod<jboolean>(
		"com/obsproject/studio/ObsCodecCapabilities", "hasHardwareEncoderProfile", "(Ljava/lang/String;IIZ)Z",
		type.object<jstring>(), mode, profile, jboolean(p010));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	return ok;
}

static bool queryCodecControls(const char *name, const char *mime, int mode, int &cMin, int &cMax, int &qMin, int &qMax)
{
	cMin = cMax = qMin = qMax = -1;
	if (!name || !mime || mode < 0 || mode > 2)
		return false;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	const auto jname = QJniObject::fromString(QString::fromUtf8(name));
	const auto jmime = QJniObject::fromString(QString::fromUtf8(mime));
	const auto result = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsCodecCapabilities", "encoderControls",
		"(Ljava/lang/String;Ljava/lang/String;I)[I", jname.object<jstring>(), jmime.object<jstring>(),
		jint(mode));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	if (!result.isValid())
		return false;
	auto array = result.object<jintArray>();
	if (env->GetArrayLength(array) != 4)
		return false;
	jint values[4];
	env->GetIntArrayRegion(array, 0, 4, values);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	cMin = values[0];
	cMax = values[1];
	qMin = values[2];
	qMax = values[3];
	return true;
}

static bool resolveAndroidMimeProfile(const char *id, video_colorspace space, const char *&mimeOut, jint &profileOut,
				      bool &p010Out)
{
	mimeOut = nullptr;
	profileOut = 0;
	p010Out = false;
	if (!id || strncmp(id, "android_mediacodec_", 19) != 0)
		return false;
	const char *codec = obs_get_encoder_codec(id);
	if (!codec)
		return false;
	if (strcmp(codec, "h264") == 0) {
		mimeOut = "video/avc";
	} else if (strcmp(id, "android_mediacodec_hevc_main10") == 0) {
		mimeOut = "video/hevc";
		p010Out = true;
		profileOut = obs_android_hevc_main10_profile(space == VIDEO_CS_2100_PQ);
	} else if (strcmp(codec, "hevc") == 0) {
		mimeOut = "video/hevc";
		profileOut = 1;
	} else if (strcmp(codec, "av1") == 0) {
		mimeOut = "video/av01";
		profileOut = 1;
	} else if (strcmp(codec, "vp9") == 0) {
		mimeOut = "video/x-vnd.on2.vp9";
		profileOut = 1;
	} else {
		return false;
	}
	return true;
}

bool OBSAndroidHevcMain10Available(bool pq, bool cbr)
{
	return obs_get_encoder_codec("android_mediacodec_hevc_main10") &&
	       hasHardwareEncoder("video/hevc", cbr ? 2 : -1, obs_android_hevc_main10_profile(pq), true);
}

bool OBSAndroidEncoderModeAvailable(const char *id, int mode)
{
	if (!id || strncmp(id, "android_mediacodec_", 19) != 0)
		return false;
	const char *codec = obs_get_encoder_codec(id);
	if (!codec)
		return false;
	if (strcmp(codec, "h264") == 0)
		return hasHardwareEncoder("video/avc", mode);
	if (strcmp(id, "android_mediacodec_hevc_main10") == 0)
		return hasHardwareEncoder("video/hevc", mode, obs_android_hevc_main10_profile(false), true) ||
		       hasHardwareEncoder("video/hevc", mode, obs_android_hevc_main10_profile(true), true);
	if (strcmp(codec, "hevc") == 0)
		return hasHardwareEncoder("video/hevc", mode);
	if (strcmp(codec, "av1") == 0)
		return hasHardwareEncoder("video/av01", mode);
	if (strcmp(codec, "vp9") == 0)
		return hasHardwareEncoder("video/x-vnd.on2.vp9", mode);
	return false;
}

bool OBSAndroidCbrEncoderAvailable(const char *id)
{
	return OBSAndroidEncoderModeAvailable(id, 2);
}

static bool hasCandidateForMode(const char *mime, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den,
				uint32_t bitrateBps, int mode, jint profile, bool p010, bool strictOnly)
{
	if (!width || !height || !fps_num || !fps_den)
		return !strictOnly && hasHardwareEncoder(mime, mode, profile, p010);
	const uint32_t queryBitrate = (mode == 0) ? 0u : bitrateBps;
	for (const bool allowByteBuffer : {false, true}) {
		for (uint32_t idx = 0; idx < 32; ++idx) {
			CodecCandidateEntry entry;
			int rejectFlags = 0;
			QByteArray diagnostics;
			if (!findCodecCandidate(mime, width, height, fps_num, fps_den, idx, queryBitrate, mode, profile,
						p010, allowByteBuffer, entry, rejectFlags, diagnostics))
				break;
			if (strictOnly ? (entry.tier == "strict") : (entry.tier != "relaxed_mode"))
				return true;
		}
	}
	return false;
}

static bool probeCqForPass(const char *mime, uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den,
			   jint profile, bool p010, bool strictOnly, bool &adjustableOut, bool &fixedOut)
{
	adjustableOut = false;
	fixedOut = false;
	if (!width || !height || !fps_num || !fps_den)
		return false;
	for (const bool allowByteBuffer : {false, true}) {
		for (uint32_t idx = 0; idx < 32; ++idx) {
			CodecCandidateEntry entry;
			int rejectFlags = 0;
			QByteArray diagnostics;
			if (!findCodecCandidate(mime, width, height, fps_num, fps_den, idx, 0, 0, profile, p010,
						allowByteBuffer, entry, rejectFlags, diagnostics))
				break;
			if (strictOnly ? (entry.tier != "strict") : (entry.tier == "relaxed_mode"))
				continue;
			int cMin = -1, cMax = -1, qMin = -1, qMax = -1;
			if (!queryCodecControls(entry.name.constData(), mime, 0, cMin, cMax, qMin, qMax))
				continue;
			if (qMin >= 0 && qMax > qMin) {
				adjustableOut = true;
				return true;
			}
			if (qMin >= 0 && qMax == qMin)
				fixedOut = true;
		}
	}
	return fixedOut;
}

static int calcSimpleRecordingBitrateKbps(const char *encoderId, uint32_t cx, uint32_t cy, uint32_t fps_num,
					  uint32_t fps_den, bool ultraHq)
{
	const double width = cx ? double(cx) : 1920.0;
	const double height = cy ? double(cy) : 1080.0;
	const double fps = (fps_num && fps_den) ? (double(fps_num) / double(fps_den)) : 30.0;
	/* Reference: 1080p30 H.264 -> Small 12 Mbps, HQ 20 Mbps; scale by area^0.85 * fps^0.55. */
	const double areaScale = std::pow((width * height) / (1920.0 * 1080.0), 0.85);
	const double fpsScale = std::pow(std::clamp(fps, 10.0, 240.0) / 30.0, 0.55);
	double kbps = (ultraHq ? 20000.0 : 12000.0) * areaScale * fpsScale;
	if (encoderId && strcmp(encoderId, "android_mediacodec_hevc_main10") == 0)
		kbps *= 0.85;
	else if (encoderId && strcmp(encoderId, "android_mediacodec_h264") != 0)
		kbps *= 0.75;
	const int rounded = int(std::llround(kbps / 500.0) * 500LL);
	return std::clamp(rounded, 2500, 80000);
}

OBSAndroidSimpleRecordingPlan OBSAndroidPlanSimpleRecording(const char *encoderId, uint32_t width, uint32_t height,
							    uint32_t fpsNum, uint32_t fpsDen, video_colorspace space,
							    bool ultraHq)
{
	OBSAndroidSimpleRecordingPlan plan;
	plan.width = width;
	plan.height = height;
	plan.fpsNum = fpsNum ? fpsNum : 30;
	plan.fpsDen = fpsDen ? fpsDen : 1;
	plan.bitrateKbps = calcSimpleRecordingBitrateKbps(encoderId, width, height, plan.fpsNum, plan.fpsDen, ultraHq);

	const char *mime = nullptr;
	jint profile = 0;
	bool p010 = false;
	if (!resolveAndroidMimeProfile(encoderId, space, mime, profile, p010))
		return plan;

	const uint32_t bitrateBps = uint32_t(plan.bitrateKbps) * 1000u;

	/* Mirror upstream OBS Simple Output quality-based recording (CRF/ICQ/CQP) in two passes:
	 * Pass 1 (strict candidates only, including bitrate range): Adjustable CQ -> VBR -> CBR -> Fixed CQ
	 * Pass 2 (relaxed candidates allowed, excluding relaxed_mode): Adjustable CQ -> VBR -> CBR -> Fixed CQ
	 * This ensures a strict candidate at the active resolution/FPS/bitrate is never beaten
	 * by a relaxed candidate that mismatched capability ranges. */
	for (const bool strictOnly : {true, false}) {
		bool adjCq = false;
		bool fixedCq = false;
		probeCqForPass(mime, width, height, plan.fpsNum, plan.fpsDen, profile, p010, strictOnly, adjCq,
			       fixedCq);
		if (adjCq) {
			plan.valid = true;
			plan.strict = strictOnly;
			plan.rateMode = 0;
			plan.hardwareQuality = ultraHq ? 3 : 2;
			return plan;
		}
		if (hasCandidateForMode(mime, width, height, plan.fpsNum, plan.fpsDen, bitrateBps, 1, profile, p010,
					strictOnly)) {
			plan.valid = true;
			plan.strict = strictOnly;
			plan.rateMode = 1;
			plan.hardwareQuality = 0;
			return plan;
		}
		if (hasCandidateForMode(mime, width, height, plan.fpsNum, plan.fpsDen, bitrateBps, 2, profile, p010,
					strictOnly)) {
			plan.valid = true;
			plan.strict = strictOnly;
			plan.rateMode = 2;
			plan.hardwareQuality = 0;
			return plan;
		}
		if (fixedCq) {
			plan.valid = true;
			plan.strict = strictOnly;
			plan.rateMode = 0;
			plan.hardwareQuality = 0;
			return plan;
		}
	}

	/* No candidate matched the active resolution/FPS/bitrate; mark as fallback probe only. */
	if (hasHardwareEncoder(mime, 1, profile, p010)) {
		plan.fallbackProbe = true;
		plan.rateMode = 1;
		plan.hardwareQuality = 0;
	} else if (hasHardwareEncoder(mime, 2, profile, p010)) {
		plan.fallbackProbe = true;
		plan.rateMode = 2;
		plan.hardwareQuality = 0;
	}
	return plan;
}

void OBSAndroidConfigureSimpleRecording(obs_encoder_t *encoder, bool ultraHq, uint32_t fallbackCx, uint32_t fallbackCy)
{
	if (!encoder)
		return;
	obs_video_info ovi = {};
	obs_get_video_info(&ovi);
	const uint32_t cx = ovi.output_width ? ovi.output_width : fallbackCx;
	const uint32_t cy = ovi.output_height ? ovi.output_height : fallbackCy;
	const uint32_t fpsNum = ovi.fps_num ? ovi.fps_num : 30;
	const uint32_t fpsDen = ovi.fps_den ? ovi.fps_den : 1;
	const char *encoderId = obs_encoder_get_id(encoder);

	const OBSAndroidSimpleRecordingPlan plan =
		OBSAndroidPlanSimpleRecording(encoderId, cx, cy, fpsNum, fpsDen, ovi.colorspace, ultraHq);

	OBSDataAutoRelease settings = obs_data_create();
	obs_data_set_string(settings, "rate_control", plan.rateMode == 0 ? "CQP" : (plan.rateMode == 1 ? "VBR" : "CBR"));
	obs_data_set_int(settings, "rate_mode", plan.rateMode);
	obs_data_set_int(settings, "hardware_quality", plan.hardwareQuality);
	obs_data_set_int(settings, "bitrate", plan.bitrateKbps);
	obs_encoder_update(encoder, settings);

	const char *tier = plan.valid ? (plan.strict ? "strict" : "relaxed")
				      : (plan.fallbackProbe ? "fallback_probe" : "unsupported");
	blog(plan.valid ? LOG_INFO : LOG_WARNING,
	     "SimpleOutput MediaCodec recording (%s, quality=%s, match=%s): rate_mode=%d(%s) hardware_quality=%d bitrate=%d kbps (%ux%u @ %u/%u fps)",
	     encoderId ? encoderId : "unknown", ultraHq ? "HQ" : "Small", tier, plan.rateMode,
	     rateModeLabel(plan.rateMode), plan.hardwareQuality, plan.bitrateKbps, cx, cy, fpsNum, fpsDen);
}

video_colorspace OBSAndroidVideoColorSpace()
{
	obs_video_info video;
	return obs_get_video_info(&video) ? video.colorspace : VIDEO_CS_DEFAULT;
}

video_range_type OBSAndroidVideoColorRange()
{
	obs_video_info video;
	return obs_get_video_info(&video) ? video.range : VIDEO_RANGE_PARTIAL;
}

video_format OBSAndroidVideoFormat()
{
	obs_video_info video;
	return obs_get_video_info(&video) ? video.output_format : VIDEO_FORMAT_NV12;
}

static const char *softwareFallbackEncoderForId(const char *id)
{
	if (!id)
		return nullptr;
	if (strcmp(id, "android_mediacodec_h264") == 0)
		return obs_get_encoder_codec("obs_x264") ? "obs_x264" : nullptr;
	if (strcmp(id, "android_mediacodec_hevc") == 0 || strcmp(id, "android_mediacodec_hevc_main10") == 0)
		return obs_get_encoder_codec("ffmpeg_x265") ? "ffmpeg_x265" : nullptr;
	if (strcmp(id, "android_mediacodec_av1") == 0)
		return obs_get_encoder_codec("ffmpeg_aom_av1") ? "ffmpeg_aom_av1" : nullptr;
	return nullptr;
}

static void androidColorSpaceParams(video_colorspace space, jint &colorStandard, jint &colorTransfer)
{
	switch (space) {
	case VIDEO_CS_2100_PQ:
		colorStandard = 6; // COLOR_STANDARD_BT2020
		colorTransfer = 6; // COLOR_TRANSFER_ST2084
		break;
	case VIDEO_CS_2100_HLG:
		colorStandard = 6; // COLOR_STANDARD_BT2020
		colorTransfer = 7; // COLOR_TRANSFER_HLG
		break;
	case VIDEO_CS_601:
		colorStandard = 4; // COLOR_STANDARD_BT601_NTSC
		colorTransfer = 3; // COLOR_TRANSFER_SDR_VIDEO
		break;
	default:
		colorStandard = 1; // COLOR_STANDARD_BT709
		colorTransfer = 3; // COLOR_TRANSFER_SDR_VIDEO
		break;
	}
}

bool OBSAndroidHardwareFullRangeSupported(const char *id, video_colorspace space, bool cbr)
{
	if (!id || strncmp(id, "android_mediacodec_", 19) != 0)
		return true;
	const char *mime = nullptr;
	jint profile = 0;
	bool p010 = false;
	if (!resolveAndroidMimeProfile(id, space, mime, profile, p010))
		return false;
	jint colorStandard = 1;
	jint colorTransfer = 3;
	androidColorSpaceParams(space, colorStandard, colorTransfer);
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	const auto jmime = QJniObject::fromString(QString::fromUtf8(mime));
	const jboolean ok = QJniObject::callStaticMethod<jboolean>(
		"com/obsproject/studio/ObsCodecCapabilities", "hasHardwareFullRangeSupport",
		"(Ljava/lang/String;IZIIZ)Z", jmime.object<jstring>(), profile, jboolean(p010), colorStandard,
		colorTransfer, jboolean(cbr));
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	return ok;
}

static const char *resolveAndroidEncoder(const char *id, video_colorspace space, video_range_type range,
					 video_format fmt, bool cbr, OBSAndroidSoftwareFallbackReason *reasonOut)
{
	if (reasonOut)
		*reasonOut = OBSAndroidSoftwareFallbackReason::None;
	if (!id || strncmp(id, "android_mediacodec_", 19) != 0)
		return id;

	const char *resolved = id;
	constexpr auto hevcMain = "android_mediacodec_hevc";
	constexpr auto hevcMain10 = "android_mediacodec_hevc_main10";
	const bool pq = space == VIDEO_CS_2100_PQ;
	const bool hlg = space == VIDEO_CS_2100_HLG;
	const bool fmtIs10Bit = (fmt == VIDEO_FORMAT_P010 || fmt == VIDEO_FORMAT_I010);
	if (strcmp(id, hevcMain) == 0 || strcmp(id, hevcMain10) == 0) {
		if (pq || hlg) {
			if (OBSAndroidHevcMain10Available(pq, cbr)) {
				resolved = hevcMain10;
			} else if (obs_get_encoder_codec("ffmpeg_x265")) {
				if (reasonOut)
					*reasonOut = OBSAndroidSoftwareFallbackReason::HdrMain10Unavailable;
				return "ffmpeg_x265";
			}
		} else if (strcmp(id, hevcMain10) == 0 && fmt != VIDEO_FORMAT_NONE && !fmtIs10Bit &&
			   obs_get_encoder_codec(hevcMain)) {
			resolved = hevcMain;
		}
	}

	if (range == VIDEO_RANGE_FULL && !OBSAndroidHardwareFullRangeSupported(resolved, space, cbr)) {
		const char *sw = softwareFallbackEncoderForId(resolved);
		if (sw) {
			if (reasonOut)
				*reasonOut = OBSAndroidSoftwareFallbackReason::FullRangeHardwareUnavailable;
			return sw;
		}
	}
	return resolved;
}

OBSAndroidSoftwareFallbackReason OBSAndroidSoftwareFallbackForVideo(const char *id, video_colorspace space,
								    video_range_type range, bool cbr)
{
	OBSAndroidSoftwareFallbackReason reason = OBSAndroidSoftwareFallbackReason::None;
	resolveAndroidEncoder(id, space, range, OBSAndroidVideoFormat(), cbr, &reason);
	return reason;
}

const char *OBSAndroidEncoderForVideo(const char *id, bool cbr, bool *fellBackToSoftware,
				      OBSAndroidSoftwareFallbackReason *reasonOut)
{
	OBSAndroidSoftwareFallbackReason reason = OBSAndroidSoftwareFallbackReason::None;
	const auto space = OBSAndroidVideoColorSpace();
	const auto range = OBSAndroidVideoColorRange();
	const auto fmt = OBSAndroidVideoFormat();
	const char *resolved = resolveAndroidEncoder(id, space, range, fmt, cbr, &reason);
	if (reason == OBSAndroidSoftwareFallbackReason::HdrMain10Unavailable) {
		blog(LOG_WARNING,
		     "MediaCodec HEVC Main10 unavailable for the active HDR color space. Using %s.", resolved);
	} else if (reason == OBSAndroidSoftwareFallbackReason::FullRangeHardwareUnavailable) {
		blog(LOG_WARNING,
		     "MediaCodec hardware encoder %s does not support Full color range; falling back to %s.",
		     id ? id : "(null)", resolved);
	} else if (id && resolved && strcmp(id, "android_mediacodec_hevc_main10") == 0 &&
		   strcmp(resolved, "android_mediacodec_hevc") == 0) {
		blog(LOG_INFO,
		     "MediaCodec HEVC Main10 requires P010/I010; using %s for active 8-bit SDR video format.", resolved);
	}
	if (fellBackToSoftware)
		*fellBackToSoftware = reason != OBSAndroidSoftwareFallbackReason::None;
	if (reasonOut)
		*reasonOut = reason;
	return resolved;
}

static void queryEncoderAvailability(void *, calldata_t *cd)
{
	calldata_set_bool(cd, "supported", hasHardwareEncoder(calldata_string(cd, "mime"), -1,
							     jint(calldata_int(cd, "profile")), calldata_bool(cd, "p010")));
}

static void queryCodecInternal(calldata_t *cd, bool allowByteBuffer)
{
	const auto width = calldata_int(cd, "width");
	const auto height = calldata_int(cd, "height");
	const auto num = calldata_int(cd, "fps_num");
	const auto den = calldata_int(cd, "fps_den");
	const auto index = calldata_int(cd, "index");
	const auto bitrate = calldata_int(cd, "bitrate");
	const auto mode = calldata_int(cd, "mode");
	const auto profile = calldata_int(cd, "profile");
	const bool p010 = calldata_bool(cd, "p010");
	const char *mime = calldata_string(cd, "mime");
	CodecCandidateEntry entry;
	int rejectFlags = 0;
	QByteArray diagnostics;
	if (width > 0 && height > 0 && num > 0 && den > 0 &&
	    width <= INT32_MAX && height <= INT32_MAX && num <= INT32_MAX && den <= INT32_MAX &&
	    index >= 0 && index <= INT32_MAX && bitrate >= 0 && bitrate <= INT32_MAX &&
	    profile >= 0 && profile <= INT32_MAX && mode >= 0 && mode <= 2 && mime)
		findCodecCandidate(mime, uint32_t(width), uint32_t(height), uint32_t(num), uint32_t(den),
				   uint32_t(index), uint32_t(bitrate), int(mode), int(profile), p010, allowByteBuffer,
				   entry, rejectFlags, diagnostics);
	const bool relaxed = !entry.tier.isEmpty() && entry.tier != "strict";
	const bool relaxedMode = entry.tier == "relaxed_mode";
	calldata_set_string(cd, "name", entry.name.constData());
	calldata_set_bool(cd, "relaxed", relaxed);
	calldata_set_bool(cd, "relaxed_mode", relaxedMode);
	calldata_set_string(cd, "mismatch", entry.mismatch.constData());
	calldata_set_int(cd, "reject_flags", rejectFlags);
	if (entry.name.isEmpty()) {
		blog(LOG_INFO,
		     "MediaCodec %s %lldx%lld %lld/%lld bitrate=%lld mode=%lld(%s) profile=%lld p010=%d index=%lld raw=%d: end of compatible hardware candidates (reject_flags=0x%x)",
		     mime ? mime : "unknown", width, height, num, den, bitrate, mode, rateModeLabel(mode), profile,
		     p010 ? 1 : 0, index, allowByteBuffer ? 1 : 0, rejectFlags);
	} else if (relaxed) {
		blog(LOG_WARNING,
		     "MediaCodec %s %lldx%lld %lld/%lld bitrate=%lld mode=%lld(%s) profile=%lld p010=%d index=%lld raw=%d: %s (tier=%s mismatch=%s)",
		     mime ? mime : "unknown", width, height, num, den, bitrate, mode, rateModeLabel(mode), profile,
		     p010 ? 1 : 0, index, allowByteBuffer ? 1 : 0, entry.name.constData(), entry.tier.constData(),
		     entry.mismatch.isEmpty() ? "none" : entry.mismatch.constData());
	} else {
		blog(LOG_INFO,
		     "MediaCodec %s %lldx%lld %lld/%lld bitrate=%lld mode=%lld(%s) profile=%lld p010=%d index=%lld raw=%d: %s (tier=strict)",
		     mime ? mime : "unknown", width, height, num, den, bitrate, mode, rateModeLabel(mode), profile,
		     p010 ? 1 : 0, index, allowByteBuffer ? 1 : 0, entry.name.constData());
	}
	if (index == 0 && !diagnostics.isEmpty() && (entry.name.isEmpty() || relaxed)) {
		blog(LOG_WARNING, "MediaCodec capabilities (%s %lldx%lld %lld/%lld mode=%s raw=%d): %s",
		     mime ? mime : "unknown", width, height, num, den, rateModeLabel(mode), allowByteBuffer ? 1 : 0,
		     diagnostics.constData());
	}
}

static void queryCodec(void *, calldata_t *cd)
{
	queryCodecInternal(cd, false);
}

static void queryRawCodec(void *, calldata_t *cd)
{
	queryCodecInternal(cd, true);
}

static void queryControls(void *, calldata_t *cd)
{
	const char *name = calldata_string(cd, "name");
	const char *mime = calldata_string(cd, "mime");
	const auto mode = calldata_int(cd, "mode");
	calldata_set_bool(cd, "supported", false);
	if (!name || !mime || mode < 0 || mode > 2)
		return;
	int cMin = -1, cMax = -1, qMin = -1, qMax = -1;
	if (!queryCodecControls(name, mime, int(mode), cMin, cMax, qMin, qMax))
		return;
	calldata_set_bool(cd, "supported", true);
	calldata_set_int(cd, "complexity_min", cMin);
	calldata_set_int(cd, "complexity_max", cMax);
	calldata_set_int(cd, "quality_min", qMin);
	calldata_set_int(cd, "quality_max", qMax);
}

int OBSAndroidMaxEncoderInstances(const char *mime, bool p010)
{
	if (!mime || !*mime)
		return 0;
	QJniEnvironment env;
	if (!env.isValid())
		return 0;
	auto type = QJniObject::fromString(QString::fromUtf8(mime));
	const jint maxInst = QJniObject::callStaticMethod<jint>(
		"com/obsproject/studio/ObsCodecCapabilities", "maxSupportedInstances",
		"(Ljava/lang/String;Z)I", type.object<jstring>(), jboolean(p010));
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return 0;
	}
	return maxInst > 0 ? int(maxInst) : 0;
}

bool OBSAndroidEncoderBitrateRange(const char *mime, bool p010, int &minKbps, int &maxKbps)
{
	minKbps = 0;
	maxKbps = 0;
	if (!mime || !*mime)
		return false;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	auto type = QJniObject::fromString(QString::fromUtf8(mime));
	const QJniObject arrObj = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsCodecCapabilities", "bitrateRangeKbps",
		"(Ljava/lang/String;Z)[I", type.object<jstring>(), jboolean(p010));
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return false;
	}
	if (!arrObj.isValid())
		return false;
	auto arr = arrObj.object<jintArray>();
	if (env->GetArrayLength(arr) < 2)
		return false;
	jint vals[2] = {0, 0};
	env->GetIntArrayRegion(arr, 0, 2, vals);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return false;
	}
	if (vals[0] <= 0 || vals[1] < vals[0])
		return false;
	minKbps = int(vals[0]);
	maxKbps = int(vals[1]);
	return true;
}

bool OBSAndroidDecoderAvailable(const char *mime)
{
	if (!mime || !*mime)
		return false;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	const auto jmime = QJniObject::fromString(QString::fromUtf8(mime));
	const jboolean ok = QJniObject::callStaticMethod<jboolean>(
		"com/obsproject/studio/ObsCodecCapabilities", "hasHardwareDecoder",
		"(Ljava/lang/String;)Z", jmime.object<jstring>());
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return false;
	}
	return ok;
}

bool OBSAndroidEncoderSizeAndRateSupported(const char *mime, uint32_t width, uint32_t height, uint32_t fpsNum,
					   uint32_t fpsDen, bool p010)
{
	if (!mime || !*mime || !width || !height || !fpsNum || !fpsDen)
		return false;
	QJniEnvironment env;
	if (!env.isValid())
		return false;
	const auto jmime = QJniObject::fromString(QString::fromUtf8(mime));
	const jboolean ok = QJniObject::callStaticMethod<jboolean>(
		"com/obsproject/studio/ObsCodecCapabilities", "supportsHardwareEncoderSizeAndRate",
		"(Ljava/lang/String;IIDZ)Z", jmime.object<jstring>(), jint(width), jint(height),
		jdouble(fpsNum) / double(fpsDen), jboolean(p010));
	if (env->ExceptionCheck()) {
		env->ExceptionDescribe();
		env->ExceptionClear();
		return false;
	}
	return ok;
}

void OBSAndroidRegisterCodecQuery()
{
	obsAndroidRegisterLibobsJniContext();

	proc_handler_add(obs_get_proc_handler(), "void android_mediacodec_encoder_available(string mime, int profile, bool p010, out bool supported)",
		queryEncoderAvailability, nullptr);

	proc_handler_add(obs_get_proc_handler(),
		"void android_mediacodec_query_controls(string name, string mime, int mode, out bool supported, out int complexity_min, out int complexity_max, out int quality_min, out int quality_max)",
		queryControls, nullptr);
	proc_handler_add(obs_get_proc_handler(),
		"void android_mediacodec_query_component(string mime, int width, int height, int fps_num, int fps_den, int bitrate, int mode, int index, int profile, bool p010, out string name, out bool relaxed, out bool relaxed_mode, out string mismatch, out int reject_flags)",
		queryCodec, nullptr);
	proc_handler_add(obs_get_proc_handler(),
		"void android_mediacodec_query_raw_component(string mime, int width, int height, int fps_num, int fps_den, int bitrate, int mode, int index, int profile, bool p010, out string name, out bool relaxed, out bool relaxed_mode, out string mismatch, out int reject_flags)",
		queryRawCodec, nullptr);
}
