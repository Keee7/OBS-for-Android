/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstdint>
#include <media-io/video-io.h>

struct obs_encoder;
typedef struct obs_encoder obs_encoder_t;

enum class OBSAndroidSoftwareFallbackReason {
	None = 0,
	HdrMain10Unavailable,
	FullRangeHardwareUnavailable,
};

struct OBSAndroidSimpleRecordingPlan {
	bool valid = false;
	bool strict = false;
	bool fallbackProbe = false;
	int rateMode = 1;        /* 0=CQ, 1=VBR, 2=CBR */
	int hardwareQuality = 0; /* 0=Auto, 2=Medium, 3=High */
	int bitrateKbps = 0;
	uint32_t width = 0;
	uint32_t height = 0;
	uint32_t fpsNum = 30;
	uint32_t fpsDen = 1;
};

// Returns false on JNI failure or when no hardware AVC encoder meets all requirements.
bool OBSAndroidAvcAvailable(uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den);
bool OBSAndroidAvcModeSupported(uint32_t width, uint32_t height, uint32_t fps_num, uint32_t fps_den, bool requireCbr);
bool OBSAndroidEncoderModeAvailable(const char *id, int mode);
bool OBSAndroidCbrEncoderAvailable(const char *id);
bool OBSAndroidHevcMain10Available(bool pq, bool cbr);
int OBSAndroidMaxEncoderInstances(const char *mime, bool p010 = false);
bool OBSAndroidEncoderBitrateRange(const char *mime, bool p010, int &minKbps, int &maxKbps);
bool OBSAndroidDecoderAvailable(const char *mime);
bool OBSAndroidEncoderSizeAndRateSupported(const char *mime, uint32_t width, uint32_t height, uint32_t fpsNum,
					   uint32_t fpsDen, bool p010 = false);
OBSAndroidSimpleRecordingPlan OBSAndroidPlanSimpleRecording(const char *encoderId, uint32_t width, uint32_t height,
							    uint32_t fpsNum, uint32_t fpsDen, video_colorspace space,
							    bool ultraHq);
void OBSAndroidConfigureSimpleRecording(obs_encoder_t *encoder, bool ultraHq, uint32_t fallbackCx = 0,
					uint32_t fallbackCy = 0);
bool OBSAndroidHardwareFullRangeSupported(const char *id, video_colorspace space = VIDEO_CS_709, bool cbr = false);
OBSAndroidSoftwareFallbackReason OBSAndroidSoftwareFallbackForVideo(const char *id, video_colorspace space,
								    video_range_type range, bool cbr);
video_colorspace OBSAndroidVideoColorSpace();
video_range_type OBSAndroidVideoColorRange();
video_format OBSAndroidVideoFormat();
const char *OBSAndroidEncoderForVideo(const char *id, bool cbr = false, bool *fellBackToSoftware = nullptr,
				      OBSAndroidSoftwareFallbackReason *reasonOut = nullptr);
void OBSAndroidRegisterCodecQuery();
