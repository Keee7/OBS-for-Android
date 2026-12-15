/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "OBSAndroidMultitrack.hpp"
#include "AndroidCodecCapabilities.hpp"

#include <util/base.h>
#include <util/dstr.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string_view>

namespace {

enum class CodecFamily {
	Unknown = 0,
	AndroidExplicit,
	H264,
	HEVC,
	HEVCMain10,
	AV1,
};

struct EncoderFamilyMapping {
	std::string_view id;
	CodecFamily family;
};

// Explicit whitelist covering desktop video encoders registered in OBS Studio 33.
constexpr EncoderFamilyMapping kDesktopEncoderWhitelist[] = {
	// H.264 desktop software & hardware encoders
	{"obs_x264", CodecFamily::H264},
	{"ffmpeg_openh264", CodecFamily::H264},
	{"ffmpeg_nvenc", CodecFamily::H264},
	{"jim_nvenc", CodecFamily::H264},
	{"obs_nvenc_h264_cuda", CodecFamily::H264},
	{"obs_nvenc_h264_tex", CodecFamily::H264},
	{"obs_nvenc_h264_soft", CodecFamily::H264},
	{"obs_qsv11", CodecFamily::H264},
	{"obs_qsv11_soft", CodecFamily::H264},
	{"obs_qsv11_v2", CodecFamily::H264},
	{"obs_qsv11_soft_v2", CodecFamily::H264},
	{"amd_amf_h264", CodecFamily::H264},
	{"h264_texture_amf", CodecFamily::H264},
	{"h264_fallback_amf", CodecFamily::H264},
	{"ffmpeg_vaapi", CodecFamily::H264},
	{"ffmpeg_vaapi_tex", CodecFamily::H264},
	{"com.apple.videotoolbox.videoencoder.ave.avc", CodecFamily::H264},
	{"com.apple.videotoolbox.videoencoder.h264.gva", CodecFamily::H264},

	// HEVC desktop software & hardware encoders
	{"ffmpeg_x265", CodecFamily::HEVC},
	{"ffmpeg_hevc_nvenc", CodecFamily::HEVC},
	{"jim_hevc_nvenc", CodecFamily::HEVC},
	{"obs_nvenc_hevc_cuda", CodecFamily::HEVC},
	{"obs_nvenc_hevc_tex", CodecFamily::HEVC},
	{"obs_nvenc_hevc_soft", CodecFamily::HEVC},
	{"obs_qsv11_hevc", CodecFamily::HEVC},
	{"obs_qsv11_hevc_soft", CodecFamily::HEVC},
	{"h265_texture_amf", CodecFamily::HEVC},
	{"h265_fallback_amf", CodecFamily::HEVC},
	{"ffmpeg_hevc_vaapi", CodecFamily::HEVC},
	{"hevc_ffmpeg_vaapi", CodecFamily::HEVC},
	{"hevc_ffmpeg_vaapi_tex", CodecFamily::HEVC},
	{"com.apple.videotoolbox.videoencoder.ave.hevc", CodecFamily::HEVC},
	{"com.apple.videotoolbox.videoencoder.hevc.gva", CodecFamily::HEVC},

	// AV1 desktop software & hardware encoders
	{"ffmpeg_av1_nvenc", CodecFamily::AV1},
	{"jim_av1_nvenc", CodecFamily::AV1},
	{"obs_nvenc_av1_cuda", CodecFamily::AV1},
	{"obs_nvenc_av1_tex", CodecFamily::AV1},
	{"obs_nvenc_av1_soft", CodecFamily::AV1},
	{"obs_qsv11_av1", CodecFamily::AV1},
	{"obs_qsv11_av1_soft", CodecFamily::AV1},
	{"av1_texture_amf", CodecFamily::AV1},
	{"av1_fallback_amf", CodecFamily::AV1},
	{"ffmpeg_av1_vaapi", CodecFamily::AV1},
	{"av1_ffmpeg_vaapi", CodecFamily::AV1},
	{"av1_ffmpeg_vaapi_tex", CodecFamily::AV1},
	{"ffmpeg_svt_av1", CodecFamily::AV1},
	{"ffmpeg_aom_av1", CodecFamily::AV1},
};

bool isEncoderRegistered(const char *type)
{
	if (!type || !*type)
		return false;

	const char *id = nullptr;
	for (size_t idx = 0; obs_enum_encoder_types(idx, &id); idx++) {
		if (strcmp(id, type) == 0)
			return true;
	}
	return false;
}

std::string toLowerAscii(std::string_view sv)
{
	std::string out;
	out.reserve(sv.size());
	for (unsigned char c : sv)
		out.push_back(static_cast<char>(std::tolower(c)));
	return out;
}

bool wantsHevcMain10(const GoLiveApi::VideoEncoderConfiguration &config)
{
	if (config.format.has_value() &&
	    (*config.format == VIDEO_FORMAT_P010 || *config.format == VIDEO_FORMAT_I010)) {
		return true;
	}
	if (config.colorspace.has_value() &&
	    (*config.colorspace == VIDEO_CS_2100_PQ || *config.colorspace == VIDEO_CS_2100_HLG)) {
		return true;
	}
	if (config.settings.is_object() && config.settings.contains("profile") &&
	    config.settings["profile"].is_string()) {
		const std::string prof = toLowerAscii(config.settings["profile"].get<std::string>());
		if (prof.find("10") != std::string::npos)
			return true;
	}
	return false;
}

CodecFamily classifyEncoderType(const GoLiveApi::VideoEncoderConfiguration &config)
{
	const std::string_view type{config.type};
	if (type.rfind("android_mediacodec_", 0) == 0)
		return CodecFamily::AndroidExplicit;

	for (const auto &entry : kDesktopEncoderWhitelist) {
		if (entry.id == type) {
			if (entry.family == CodecFamily::HEVC && wantsHevcMain10(config))
				return CodecFamily::HEVCMain10;
			return entry.family;
		}
	}
	return CodecFamily::Unknown;
}

bool isAndroidMediaCodecId(std::string_view id)
{
	return id.rfind("android_mediacodec_", 0) == 0;
}

const char *mimeForAndroidEncoderId(std::string_view id, bool &p010Out)
{
	p010Out = false;
	if (id == "android_mediacodec_h264")
		return "video/avc";
	if (id == "android_mediacodec_hevc")
		return "video/hevc";
	if (id == "android_mediacodec_hevc_main10") {
		p010Out = true;
		return "video/hevc";
	}
	if (id == "android_mediacodec_av1")
		return "video/av01";
	if (id == "android_mediacodec_vp9")
		return "video/x-vnd.on2.vp9";
	return nullptr;
}

int parseRateControlToMediaCodecMode(const GoLiveApi::VideoEncoderConfiguration &config, obs_data_t *settings)
{
	// Respect explicit Android rate_mode if already provided in settings.
	if (obs_data_has_user_value(settings, "rate_mode")) {
		const int64_t existing = obs_data_get_int(settings, "rate_mode");
		if (existing >= 0 && existing <= 2)
			return static_cast<int>(existing);
	}

	std::string rc;
	if (config.settings.is_object() && config.settings.contains("rate_control") &&
	    config.settings["rate_control"].is_string()) {
		rc = toLowerAscii(config.settings["rate_control"].get<std::string>());
	} else if (obs_data_has_user_value(settings, "rate_control")) {
		rc = toLowerAscii(obs_data_get_string(settings, "rate_control"));
	}

	if (rc == "vbr")
		return 1;
	if (rc == "cbr" || rc.empty())
		return 2;

	// Desktop QP-based modes (CQP/CRF) have different semantics from Android MediaCodec CQ
	// and disable multitrack DBR; keep CBR (2) for live multitrack streaming.
	blog(LOG_INFO,
	     "Android MultitrackVideo: unsupported desktop rate_control '%s' for live multitrack; using CBR (rate_mode=2)",
	     rc.c_str());
	return 2;
}

int fallbackBitrateKbpsForResolution(uint32_t width, uint32_t height)
{
	const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
	if (pixels >= 1920ULL * 1080ULL)
		return 4500;
	if (pixels >= 1280ULL * 720ULL)
		return 2500;
	if (pixels >= 854ULL * 480ULL)
		return 1200;
	return 600;
}

bool isHardwareH264Available()
{
	return isEncoderRegistered("android_mediacodec_h264") &&
	       OBSAndroidEncoderModeAvailable("android_mediacodec_h264", -1);
}

bool isHardwareHevcAvailable()
{
	return isEncoderRegistered("android_mediacodec_hevc") &&
	       OBSAndroidEncoderModeAvailable("android_mediacodec_hevc", -1);
}

bool isHardwareHevcMain10Available(bool pq)
{
	return isEncoderRegistered("android_mediacodec_hevc_main10") &&
	       OBSAndroidHevcMain10Available(pq, false);
}

bool isHardwareAv1Available()
{
	return isEncoderRegistered("android_mediacodec_av1") &&
	       OBSAndroidEncoderModeAvailable("android_mediacodec_av1", -1);
}

} // namespace

void PopulateAndroidMultitrackSupportedCodecs(std::unordered_set<std::string> &supportedCodecs)
{
	supportedCodecs.clear();
	if (isHardwareH264Available())
		supportedCodecs.emplace("h264");
#ifdef ENABLE_HEVC
	const video_colorspace activeSpace = OBSAndroidVideoColorSpace();
	const bool activeHdr = (activeSpace == VIDEO_CS_2100_PQ || activeSpace == VIDEO_CS_2100_HLG);
	const bool activePq = (activeSpace == VIDEO_CS_2100_PQ);
	if (isHardwareHevcAvailable() || (activeHdr && isHardwareHevcMain10Available(activePq)))
		supportedCodecs.emplace("h265");
#endif
	if (isHardwareAv1Available())
		supportedCodecs.emplace("av1");
}

OBSAndroidMultitrackVideoPlan
ResolveAndroidMultitrackVideoEncoder(const GoLiveApi::VideoEncoderConfiguration &config)
{
	OBSAndroidMultitrackVideoPlan plan;
	const CodecFamily family = classifyEncoderType(config);

	switch (family) {
	case CodecFamily::AndroidExplicit:
		plan.encoderId = config.type;
		plan.remapped = false;
		if (!isEncoderRegistered(plan.encoderId.c_str())) {
			plan.unsupportedCodec = true;
			plan.reason = "Explicit Android encoder '" + config.type + "' is not available on this device";
		}
		return plan;

	case CodecFamily::H264:
		if (isHardwareH264Available()) {
			plan.encoderId = "android_mediacodec_h264";
			plan.remapped = (config.type != plan.encoderId);
			plan.reason = "Mapped '" + config.type + "' -> 'android_mediacodec_h264'";
			return plan;
		}
		plan.encoderId = "android_mediacodec_h264";
		plan.unsupportedCodec = true;
		plan.reason = "Hardware H.264 encoder unavailable for '" + config.type + "'";
		return plan;

	case CodecFamily::HEVC:
		if (isHardwareHevcAvailable()) {
			plan.encoderId = "android_mediacodec_hevc";
			plan.remapped = true;
			plan.reason = "Mapped '" + config.type + "' -> 'android_mediacodec_hevc'";
			return plan;
		}
		plan.encoderId = "android_mediacodec_hevc";
		plan.unsupportedCodec = true;
		plan.reason = "Hardware HEVC encoder unavailable for '" + config.type + "'";
		return plan;

	case CodecFamily::HEVCMain10: {
		const bool pq = !config.colorspace.has_value() || *config.colorspace != VIDEO_CS_2100_HLG;
		if (isHardwareHevcMain10Available(pq)) {
			plan.encoderId = "android_mediacodec_hevc_main10";
			plan.remapped = true;
			plan.reason = "Mapped '" + config.type + "' (10-bit) -> 'android_mediacodec_hevc_main10'";
			return plan;
		}
		plan.encoderId = "android_mediacodec_hevc_main10";
		plan.unsupportedCodec = true;
		plan.reason = "Hardware HEVC Main10 encoder unavailable for '" + config.type + "'";
		return plan;
	}

	case CodecFamily::AV1:
		if (isHardwareAv1Available()) {
			plan.encoderId = "android_mediacodec_av1";
			plan.remapped = true;
			plan.reason = "Mapped '" + config.type + "' -> 'android_mediacodec_av1'";
			return plan;
		}
		plan.encoderId = "android_mediacodec_av1";
		plan.unsupportedCodec = true;
		plan.reason = "Hardware AV1 encoder unavailable for '" + config.type + "'";
		return plan;

	case CodecFamily::Unknown:
	default:
		plan.encoderId = config.type;
		plan.remapped = false;
		return plan;
	}
}

void TranslateAndroidMultitrackEncoderSettings(const std::string &resolvedEncoderId,
					       const GoLiveApi::VideoEncoderConfiguration &config,
					       obs_data_t *settings)
{
	if (!settings || !isAndroidMediaCodecId(resolvedEncoderId))
		return;

	const int rateMode = parseRateControlToMediaCodecMode(config, settings);
	obs_data_set_int(settings, "rate_mode", rateMode);

	int64_t bitrate = obs_data_get_int(settings, "bitrate");
	if (bitrate <= 0) {
		bitrate = fallbackBitrateKbpsForResolution(config.width, config.height);
		obs_data_set_int(settings, "bitrate", bitrate);
	}

	// Clamp bitrate against the device hardware encoder's advertised bitrate range.
	bool p010 = false;
	if (const char *mime = mimeForAndroidEncoderId(resolvedEncoderId, p010)) {
		int minKbps = 0, maxKbps = 0;
		if (OBSAndroidEncoderBitrateRange(mime, p010, minKbps, maxKbps)) {
			const int64_t clamped = std::clamp<int64_t>(bitrate, minKbps, maxKbps);
			if (clamped != bitrate) {
				blog(LOG_INFO,
				     "Android MultitrackVideo: clamped bitrate for '%s' from %lld to %lld kbps (device range %d..%d kbps)",
				     resolvedEncoderId.c_str(), static_cast<long long>(bitrate),
				     static_cast<long long>(clamped), minKbps, maxKbps);
				bitrate = clamped;
				obs_data_set_int(settings, "bitrate", bitrate);
			}
		}
	}

	int64_t keyint = obs_data_get_int(settings, "keyint_sec");
	if (keyint <= 0) {
		keyint = 2;
		obs_data_set_int(settings, "keyint_sec", keyint);
	}

	blog(LOG_INFO,
	     "Android MultitrackVideo: translated settings for '%s' (src='%s'): "
	     "%ux%u bitrate=%lld kbps keyint_sec=%lld rate_mode=%d",
	     resolvedEncoderId.c_str(), config.type.c_str(), config.width, config.height,
	     static_cast<long long>(bitrate), static_cast<long long>(keyint), rateMode);
}

std::optional<uint32_t> ComputeAndroidMultitrackMaxVideoTracks(const std::optional<uint32_t> &userMaxTracks,
							       const std::vector<OBSCanvasAutoRelease> &canvases,
							       bool recordingActive)
{
	// Conservative default when device hardware instance limits cannot be queried.
	constexpr uint32_t kConservativeDefaultTracks = 3;
	uint32_t hwMax = kConservativeDefaultTracks;

	// Query conservative instance limits across registered hardware codecs (AVC / HEVC / AV1).
	struct CodecQuery {
		const char *encoderId;
		const char *mime;
	};
	constexpr std::array<CodecQuery, 3> kCodecs = {{
		{"android_mediacodec_h264", "video/avc"},
		{"android_mediacodec_hevc", "video/hevc"},
		{"android_mediacodec_av1", "video/av01"},
	}};

	int minDeclared = 0;
	for (const auto &c : kCodecs) {
		if (!isEncoderRegistered(c.encoderId))
			continue;
		const int inst = OBSAndroidMaxEncoderInstances(c.mime, false);
		if (inst > 0 && (minDeclared == 0 || inst < minDeclared))
			minDeclared = inst;
	}

	if (minDeclared > 0) {
		uint32_t usable = std::min<uint32_t>(static_cast<uint32_t>(minDeclared),
						     static_cast<uint32_t>(MAX_OUTPUT_VIDEO_ENCODERS));
		if (recordingActive && usable > 1)
			usable -= 1;
		hwMax = usable;
	} else if (recordingActive && hwMax > 1) {
		hwMax -= 1;
	}

	// Apply a conservative pixel-throughput cap for high-FPS 1080p+ canvases (> 100 MP/s).
	double maxCanvasPixelsPerSec = 0.0;
	for (const auto &canvas : canvases) {
		obs_video_info ovi = {};
		if (obs_canvas_get_video_info(canvas, &ovi) && ovi.fps_den > 0) {
			const double fps = static_cast<double>(ovi.fps_num) / static_cast<double>(ovi.fps_den);
			const double pps = static_cast<double>(ovi.output_width) *
					   static_cast<double>(ovi.output_height) * fps;
			maxCanvasPixelsPerSec = std::max(maxCanvasPixelsPerSec, pps);
		}
	}
	if (maxCanvasPixelsPerSec > 100e6) {
		hwMax = std::min<uint32_t>(hwMax, 3);
	}

	hwMax = std::max<uint32_t>(1, hwMax);

	uint32_t result = hwMax;
	if (userMaxTracks.has_value())
		result = std::min(result, std::max<uint32_t>(1, *userMaxTracks));

	blog(LOG_INFO,
	     "Android MultitrackVideo: max video tracks=%u (min_declared_instances=%d, recording=%d, user=%s)",
	     result, minDeclared, recordingActive ? 1 : 0,
	     userMaxTracks.has_value() ? std::to_string(*userMaxTracks).c_str() : "auto");
	return result;
}
