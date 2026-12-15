/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <obs.hpp>
#include <utility/models/multitrack-video.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

struct OBSAndroidMultitrackVideoPlan {
	std::string encoderId;
	bool remapped = false;
	bool unsupportedCodec = false;
	std::string reason;
};

struct OBSAndroidCodecCapabilityProfile {
	bool hwH264Encode = false;
	bool hwHevcEncode = false;
	bool hwHevcMain10Encode = false;
	bool hwAv1Encode = false;

	bool hwH264Decode = false;
	bool hwHevcDecode = false;
	bool hwAv1Decode = false;
	bool hwVp9Decode = false;

	int minMaxEncodeInstances = 0;
	int maxEncodeBitrateKbps = 0;
	bool supports1440p60Encode = false;
	bool supports4k30Encode = false;
};

struct OBSAndroidDesktopEquivalent {
	bool valid = false;
	const char *tierId = "none";
	const char *gpuModel = "";
	uint32_t gpuVendorId = 0;
	uint32_t gpuDeviceId = 0;
	uint64_t gpuDedicatedVideoMemory = 0;
	const char *gpuDriverVersion = "";
	const char *cpuModel = "";
	int32_t minCpuPhysicalCores = 4;
	int32_t minCpuLogicalCores = 4;
	uint32_t minCpuSpeedMhz = 2800;
	uint32_t maxCpuSpeedMhz = 5400;
	uint64_t minMemoryBytes = 8ULL * 1024ULL * 1024ULL * 1024ULL;
};

// Queries real Android hardware video encode/decode capabilities via MediaCodecList.
OBSAndroidCodecCapabilityProfile QueryAndroidCodecCapabilityProfile();

// Maps an Android device's real encode/decode capability profile to an equivalent
// desktop GPU/CPU tier for multitrack streaming hardware capability negotiation.
OBSAndroidDesktopEquivalent SelectAndroidDesktopEquivalent(const OBSAndroidCodecCapabilityProfile &profile);

// Normalizes OBS client version strings (e.g., fallback "0.0.1" when built without
// an embedded obs-studio/.git) to a valid semantic version matching LIBOBS_API_VER.
std::string NormalizeAndroidObsClientVersion(const std::string &rawVersion, uint32_t libobsApiVersion);

// EXPERIMENTAL (OPT-IN): Maps outgoing GoLiveApi PostData capabilities and client
// metadata from real Android hardware telemetry to a capability-equivalent desktop
// profile (Stream1/MultitrackVideoDesktopEquivalence, disabled by default).
// DISCLAIMER: Provided strictly as an experimental compatibility option at the user's
// own risk. The authors and project assume no responsibility or liability for service
// whitelist decisions, stream rejections, or any account-related consequences.
void ApplyAndroidDesktopEquivalence(GoLiveApi::PostData &postData);
void ApplyAndroidDesktopEquivalence(GoLiveApi::PostData &postData, const OBSAndroidCodecCapabilityProfile &profile,
				    uint32_t libobsApiVersion);

// Populates GoLiveApi client.supported_codecs using the exact same hardware MediaCodec
// availability criteria enforced by ResolveAndroidMultitrackVideoEncoder().
void PopulateAndroidMultitrackSupportedCodecs(std::unordered_set<std::string> &supportedCodecs);

// Resolves a GoLiveApi / Custom Config video encoder type to a concrete Android encoder ID.
// Uses an explicit codec-family whitelist so desktop hardware encoder IDs (NVENC/QSV/AMF/
// VideoToolbox/VAAPI) and x264 map cleanly to Android MediaCodec hardware encoders.
// Never automatically falls back to software encoding when hardware is unavailable.
OBSAndroidMultitrackVideoPlan
ResolveAndroidMultitrackVideoEncoder(const GoLiveApi::VideoEncoderConfiguration &config);

// Translates desktop GoLiveApi encoder settings (e.g. rate_control="CBR", keyint_sec, bitrate)
// into settings understood by Android MediaCodec encoders (rate_mode, bitrate, keyint_sec).
void TranslateAndroidMultitrackEncoderSettings(const std::string &resolvedEncoderId,
					       const GoLiveApi::VideoEncoderConfiguration &config,
					       obs_data_t *settings);

// Computes a safe maximum number of concurrent video tracks for GoLiveApi requests by
// combining hardware MediaCodec max supported instances, active recording load, and
// canvas pixel throughput with any user-specified maximum_video_tracks preference.
std::optional<uint32_t> ComputeAndroidMultitrackMaxVideoTracks(const std::optional<uint32_t> &userMaxTracks,
							       const std::vector<OBSCanvasAutoRelease> &canvases,
							       bool recordingActive);
