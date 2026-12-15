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
