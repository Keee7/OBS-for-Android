/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "OBSAndroidMultitrack.hpp"
#include "AndroidCodecCapabilities.hpp"

#include <obs.h>
#include <util/base.h>
#include <util/dstr.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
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

struct HardwareCodecMime {
	const char *encoderId;
	const char *mime;
};

constexpr std::array<HardwareCodecMime, 3> kHardwareCodecMimes = {{
	{"android_mediacodec_h264", "video/avc"},
	{"android_mediacodec_hevc", "video/hevc"},
	{"android_mediacodec_av1", "video/av01"},
}};

int queryConservativeMaxInstances()
{
	int minDeclared = 0;
	for (const auto &c : kHardwareCodecMimes) {
		if (!isEncoderRegistered(c.encoderId))
			continue;
		const int inst = OBSAndroidMaxEncoderInstances(c.mime, false);
		if (inst > 0 && (minDeclared == 0 || inst < minDeclared))
			minDeclared = inst;
	}
	return minDeclared;
}

constexpr uint64_t kGiB = 1024ULL * 1024ULL * 1024ULL;

constexpr OBSAndroidDesktopEquivalent kDesktopAdaRtx4060 = {
	true,
	"nvidia_ada_rtx4060",
	"NVIDIA GeForce RTX 4060",
	0x10DE,
	0x2882,
	8ULL * kGiB,
	"32.0.15.6636",
	"AMD Ryzen 7 7700X 8-Core Processor",
	6,
	12,
	3800,
	5400,
	16ULL * kGiB,
};

constexpr OBSAndroidDesktopEquivalent kDesktopAmpereRtx3060 = {
	true,
	"nvidia_ampere_rtx3060",
	"NVIDIA GeForce RTX 3060",
	0x10DE,
	0x2504,
	12ULL * kGiB,
	"32.0.15.6636",
	"AMD Ryzen 5 5600X 6-Core Processor",
	6,
	12,
	3500,
	4800,
	8ULL * kGiB,
};

constexpr OBSAndroidDesktopEquivalent kDesktopTuringRtx2060 = {
	true,
	"nvidia_turing_rtx2060",
	"NVIDIA GeForce RTX 2060",
	0x10DE,
	0x1F08,
	6ULL * kGiB,
	"32.0.15.6636",
	"Intel(R) Core(TM) i5-10400F CPU @ 2.90GHz",
	6,
	12,
	2900,
	4300,
	8ULL * kGiB,
};

constexpr OBSAndroidDesktopEquivalent kDesktopPascalGtx1060 = {
	true,
	"nvidia_pascal_gtx1060",
	"NVIDIA GeForce GTX 1060 6GB",
	0x10DE,
	0x1C03,
	6ULL * kGiB,
	"32.0.15.6636",
	"Intel(R) Core(TM) i5-8400 CPU @ 2.80GHz",
	4,
	6,
	2800,
	4000,
	8ULL * kGiB,
};

bool parseMajorVersion(const std::string &version, int &majorOut)
{
	majorOut = 0;
	if (version.empty() || !std::isdigit(static_cast<unsigned char>(version[0])))
		return false;
	size_t idx = 0;
	int val = 0;
	while (idx < version.size() && std::isdigit(static_cast<unsigned char>(version[idx]))) {
		val = val * 10 + (version[idx] - '0');
		if (val > 1000)
			return false;
		++idx;
	}
	majorOut = val;
	return true;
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
	const int minDeclared = queryConservativeMaxInstances();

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

OBSAndroidCodecCapabilityProfile QueryAndroidCodecCapabilityProfile()
{
	OBSAndroidCodecCapabilityProfile profile{};
	profile.hwH264Encode = isHardwareH264Available();
#ifdef ENABLE_HEVC
	const video_colorspace activeSpace = OBSAndroidVideoColorSpace();
	const bool activeHdr = (activeSpace == VIDEO_CS_2100_PQ || activeSpace == VIDEO_CS_2100_HLG);
	const bool activePq = (activeSpace == VIDEO_CS_2100_PQ);
	profile.hwHevcMain10Encode = isHardwareHevcMain10Available(true) || isHardwareHevcMain10Available(false);
	profile.hwHevcEncode = isHardwareHevcAvailable() || (activeHdr && isHardwareHevcMain10Available(activePq));
#endif
	profile.hwAv1Encode = isHardwareAv1Available();

	profile.hwH264Decode = OBSAndroidDecoderAvailable("video/avc");
	profile.hwHevcDecode = OBSAndroidDecoderAvailable("video/hevc");
	profile.hwAv1Decode = OBSAndroidDecoderAvailable("video/av01");
	profile.hwVp9Decode = OBSAndroidDecoderAvailable("video/x-vnd.on2.vp9");

	profile.minMaxEncodeInstances = queryConservativeMaxInstances();

	const std::array<std::pair<bool, const char *>, 3> activeEncoders = {{
		{profile.hwH264Encode, "video/avc"},
		{profile.hwHevcEncode, "video/hevc"},
		{profile.hwAv1Encode, "video/av01"},
	}};
	for (const auto &[enabled, mime] : activeEncoders) {
		if (!enabled)
			continue;
		int minKbps = 0, maxKbps = 0;
		if (OBSAndroidEncoderBitrateRange(mime, false, minKbps, maxKbps))
			profile.maxEncodeBitrateKbps = std::max(profile.maxEncodeBitrateKbps, maxKbps);
		if (OBSAndroidEncoderSizeAndRateSupported(mime, 2560, 1440, 60, 1, false))
			profile.supports1440p60Encode = true;
		if (OBSAndroidEncoderSizeAndRateSupported(mime, 3840, 2160, 30, 1, false))
			profile.supports4k30Encode = true;
	}

	return profile;
}

OBSAndroidDesktopEquivalent SelectAndroidDesktopEquivalent(const OBSAndroidCodecCapabilityProfile &profile)
{
	if (!profile.hwH264Encode && !profile.hwHevcEncode && !profile.hwAv1Encode)
		return OBSAndroidDesktopEquivalent{};

	if (profile.hwAv1Encode)
		return kDesktopAdaRtx4060;

	const bool highThroughputOrAv1Decode = profile.hwAv1Decode || profile.hwHevcMain10Encode ||
					       profile.supports1440p60Encode || profile.supports4k30Encode ||
					       profile.minMaxEncodeInstances >= 4;

	if (profile.hwHevcEncode)
		return highThroughputOrAv1Decode ? kDesktopAmpereRtx3060 : kDesktopTuringRtx2060;

	if (profile.supports1440p60Encode || profile.supports4k30Encode || profile.minMaxEncodeInstances >= 4)
		return kDesktopTuringRtx2060;

	return kDesktopPascalGtx1060;
}

std::string NormalizeAndroidObsClientVersion(const std::string &rawVersion, uint32_t libobsApiVersion)
{
	int rawMajor = 0;
	if (parseMajorVersion(rawVersion, rawMajor) && rawMajor >= 30)
		return rawVersion;

	const uint32_t major = (libobsApiVersion >> 24) & 0xffu;
	const uint32_t minor = (libobsApiVersion >> 16) & 0xffu;
	const uint32_t patch = libobsApiVersion & 0xffffu;
	if (major >= 30) {
		char buf[32];
		std::snprintf(buf, sizeof(buf), "%u.%u.%u", major, minor, patch);
		return std::string(buf);
	}
	return "33.0.3";
}

/*
 * EXPERIMENTAL (OPT-IN) DESKTOP EQUIVALENCE MAPPING:
 * Only executed when Stream1/MultitrackVideoDesktopEquivalence is explicitly enabled.
 * Maps the Android device's real MediaCodec encode/decode capabilities to an equivalent
 * desktop hardware profile for multitrack streaming capability negotiation.
 * DISCLAIMER: Enabled at the user's own risk. The authors and project take no
 * responsibility for third-party service policy checks, stream rejections, or account impact.
 */
void ApplyAndroidDesktopEquivalence(GoLiveApi::PostData &postData, const OBSAndroidCodecCapabilityProfile &profile,
				    uint32_t libobsApiVersion)
{
	const std::string origClientVer = postData.client.version;
	postData.client.version = NormalizeAndroidObsClientVersion(origClientVer, libobsApiVersion);

	const std::string origSysName = postData.capabilities.system.name;
	const std::string origSysRelease = postData.capabilities.system.release;
	const int origSysBuild = postData.capabilities.system.build;
	const std::string origGpuModel = (postData.capabilities.gpu && !postData.capabilities.gpu->empty())
						 ? postData.capabilities.gpu->front().model
						 : std::string("none");
	const uint32_t origGpuVendor = (postData.capabilities.gpu && !postData.capabilities.gpu->empty())
						 ? postData.capabilities.gpu->front().vendor_id
						 : 0;
	const uint32_t origGpuDevice = (postData.capabilities.gpu && !postData.capabilities.gpu->empty())
						 ? postData.capabilities.gpu->front().device_id
						 : 0;

	const OBSAndroidDesktopEquivalent eq = SelectAndroidDesktopEquivalent(profile);
	if (!eq.valid) {
		blog(LOG_WARNING,
		     "Android MultitrackVideo: no hardware video encoder detected (client_ver '%s' -> '%s'); "
		     "retaining real device capabilities (os=%s %s, gpu=%s 0x%x:0x%x)",
		     origClientVer.c_str(), postData.client.version.c_str(), origSysName.c_str(),
		     origSysRelease.c_str(), origGpuModel.c_str(), origGpuVendor, origGpuDevice);
		return;
	}

	auto &sys = postData.capabilities.system;
	sys.name = "Windows";
	sys.version = "10.0";
	sys.build = 26100;
	sys.release = "24H2";
	sys.revision = "1";
	sys.bits = 64;
	sys.arm = false;
	sys.armEmulation = false;

	GoLiveApi::GamingFeatures gf{};
	gf.game_bar_enabled = false;
	gf.game_dvr_allowed = false;
	gf.game_dvr_enabled = false;
	gf.game_dvr_bg_recording = false;
	gf.game_mode_enabled = true;
	gf.hags_enabled = true;
	postData.capabilities.gaming_features = gf;

	const uint64_t realTotalMem = postData.capabilities.memory.total;
	const uint64_t realFreeMem = postData.capabilities.memory.free;
	const uint64_t equivTotalMem = std::max<uint64_t>(realTotalMem, eq.minMemoryBytes);
	const uint64_t minFreeFloor = std::min<uint64_t>(2ULL * kGiB, equivTotalMem / 4);
	const uint64_t equivFreeMem = std::clamp<uint64_t>(realFreeMem, minFreeFloor, equivTotalMem);
	postData.capabilities.memory.total = equivTotalMem;
	postData.capabilities.memory.free = equivFreeMem;

	auto &cpu = postData.capabilities.cpu;
	const int32_t realPhys = cpu.physical_cores;
	const int32_t realLog = cpu.logical_cores;
	const uint32_t realSpeed = cpu.speed.value_or(0);
	cpu.physical_cores = std::clamp<int32_t>(realPhys, eq.minCpuPhysicalCores, 32);
	cpu.logical_cores = std::clamp<int32_t>(std::max<int32_t>(realLog, cpu.physical_cores * 2),
						eq.minCpuLogicalCores, 64);
	cpu.speed = std::clamp<uint32_t>(realSpeed, eq.minCpuSpeedMhz, eq.maxCpuSpeedMhz);
	if (std::strcmp(eq.tierId, "nvidia_ampere_rtx3060") == 0 && cpu.physical_cores >= 8)
		cpu.name = "AMD Ryzen 7 5700X 8-Core Processor";
	else if (std::strcmp(eq.tierId, "nvidia_ada_rtx4060") == 0 && cpu.physical_cores < 8)
		cpu.name = "AMD Ryzen 5 7600X 6-Core Processor";
	else
		cpu.name = eq.cpuModel;

	GoLiveApi::Gpu gpu{};
	gpu.model = eq.gpuModel;
	gpu.vendor_id = eq.gpuVendorId;
	gpu.device_id = eq.gpuDeviceId;
	gpu.dedicated_video_memory = eq.gpuDedicatedVideoMemory;
	gpu.shared_system_memory = equivTotalMem / 2;
	gpu.driver_version = eq.gpuDriverVersion;
	postData.capabilities.gpu = std::vector<GoLiveApi::Gpu>{std::move(gpu)};
	postData.preferences.composition_gpu_index = 0;

	blog(LOG_INFO,
	     "Android MultitrackVideo: mapped device capabilities to desktop equivalent tier='%s' "
	     "[real: os=%s %s(sdk=%d), gpu=%s(0x%x:0x%x), enc=(h264=%d,hevc=%d,hevc10=%d,av1=%d,inst=%d,max_kbps=%d,1440p60=%d,4k30=%d), "
	     "dec=(h264=%d,hevc=%d,av1=%d,vp9=%d)] -> "
	     "[equiv: client=%s, os=Windows %d(%s), gpu=%s(0x%04x:0x%04x, vram=%lluGB, drv=%s), cpu=%s(%dC/%dT@%uMHz), ram=%lluGB]",
	     eq.tierId, origSysName.c_str(), origSysRelease.c_str(), origSysBuild, origGpuModel.c_str(), origGpuVendor,
	     origGpuDevice, profile.hwH264Encode ? 1 : 0, profile.hwHevcEncode ? 1 : 0,
	     profile.hwHevcMain10Encode ? 1 : 0, profile.hwAv1Encode ? 1 : 0, profile.minMaxEncodeInstances,
	     profile.maxEncodeBitrateKbps, profile.supports1440p60Encode ? 1 : 0, profile.supports4k30Encode ? 1 : 0,
	     profile.hwH264Decode ? 1 : 0, profile.hwHevcDecode ? 1 : 0, profile.hwAv1Decode ? 1 : 0,
	     profile.hwVp9Decode ? 1 : 0, postData.client.version.c_str(), sys.build, sys.release.c_str(),
	     eq.gpuModel, eq.gpuVendorId, eq.gpuDeviceId, static_cast<unsigned long long>(eq.gpuDedicatedVideoMemory / kGiB),
	     eq.gpuDriverVersion, cpu.name->c_str(), cpu.physical_cores, cpu.logical_cores, *cpu.speed,
	     static_cast<unsigned long long>(equivTotalMem / kGiB));
}

void ApplyAndroidDesktopEquivalence(GoLiveApi::PostData &postData)
{
	ApplyAndroidDesktopEquivalence(postData, QueryAndroidCodecCapabilityProfile(), obs_get_version());
}
