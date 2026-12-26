/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * OBS for Android third-party native plugin ABI contract.
 *
 * Because Android-specific fields exist in public libobs structs (for example
 * obs_source_frame and encoder_texture), LIBOBS_API_VER alone is not sufficient
 * to guarantee binary layout compatibility. Every third-party Android plugin
 * built against the OBS for Android Plugin SDK MUST include this header and
 * invoke OBS_DECLARE_ANDROID_PLUGIN_ABI() once in its module translation unit.
 *
 * Any breaking change to public struct layouts, exported liblibobs.so /
 * libobs-frontend-api.so symbols, or the host NDK/STL ABI MUST increment
 * OBS_ANDROID_PLUGIN_ABI_VERSION and update scripts/android-plugin-abi.json.
 */

#pragma once

#include <obs-config.h>
#include <obs-defs.h>
#include <util/c99defs.h>

#include <stdint.h>

#ifdef __cplusplus
#define OBS_ANDROID_PLUGIN_EXTERN_C extern "C"
extern "C" {
#else
#define OBS_ANDROID_PLUGIN_EXTERN_C
#endif

#define OBS_ANDROID_PLUGIN_SDK_VERSION "2.0.0"
#define OBS_ANDROID_PLUGIN_ABI_VERSION 1u
#define OBS_ANDROID_PLUGIN_NDK_MAJOR 30u
#define OBS_ANDROID_PLUGIN_MIN_SDK 29u

#define OBS_ANDROID_PLUGIN_TIER_PURE_C 1u
#define OBS_ANDROID_PLUGIN_TIER_QT_UI 2u

#define OBS_ANDROID_PLUGIN_ENCODE_QT_VERSION(major, minor, patch) \
	((((uint32_t)(major)) << 16) | (((uint32_t)(minor)) << 8) | ((uint32_t)(patch)))

#define OBS_ANDROID_PLUGIN_ABI_NOTE_SECTION ".note.obs.android.abi"
#define OBS_ANDROID_PLUGIN_ABI_NOTE_NAME "OBS_ANDROID_ABI"
#define OBS_ANDROID_PLUGIN_ABI_NOTE_NAMESZ 16u
#define OBS_ANDROID_PLUGIN_ABI_NOTE_TYPE 0x4F425331u /* 'OBS1' */
#define OBS_ANDROID_PLUGIN_ABI_NOTE_MAGIC 0x41424F53u /* 'SOBA' */
#define OBS_ANDROID_PLUGIN_ABI_NOTE_STRUCT_VERSION 1u

struct obs_android_plugin_abi_note_desc {
	uint32_t magic;
	uint32_t struct_version;
	uint32_t abi_version;
	uint32_t tier;
	uint32_t ndk_major;
	uint32_t min_sdk;
	uint32_t libobs_api_ver;
	/* Encoded Qt version ((major << 16) | (minor << 8) | patch) for tier=qt-ui;
	 * always 0 for tier=pure-c (backward compatible with v1 Pure-C packages). */
	uint32_t qt_version;
};

struct obs_android_plugin_abi_elf_note {
	uint32_t namesz;
	uint32_t descsz;
	uint32_t type;
	char name[16];
	struct obs_android_plugin_abi_note_desc desc;
};

/** Returns the host APK's supported third-party native plugin ABI version. */
EXPORT uint32_t obs_android_host_plugin_abi_version(void);

#define OBS_DECLARE_ANDROID_PLUGIN_ABI_V2(plugin_tier, plugin_qt_version)                                          \
	__attribute__((used, aligned(4), section(OBS_ANDROID_PLUGIN_ABI_NOTE_SECTION)))                            \
	static const struct obs_android_plugin_abi_elf_note obs_android_plugin_abi_note_record_ = {                \
		OBS_ANDROID_PLUGIN_ABI_NOTE_NAMESZ,                                                                \
		(uint32_t)sizeof(struct obs_android_plugin_abi_note_desc),                                         \
		OBS_ANDROID_PLUGIN_ABI_NOTE_TYPE,                                                                  \
		OBS_ANDROID_PLUGIN_ABI_NOTE_NAME,                                                                  \
		{                                                                                                  \
			OBS_ANDROID_PLUGIN_ABI_NOTE_MAGIC,                                                         \
			OBS_ANDROID_PLUGIN_ABI_NOTE_STRUCT_VERSION,                                                \
			OBS_ANDROID_PLUGIN_ABI_VERSION,                                                            \
			(uint32_t)(plugin_tier),                                                                   \
			OBS_ANDROID_PLUGIN_NDK_MAJOR,                                                              \
			OBS_ANDROID_PLUGIN_MIN_SDK,                                                                \
			(uint32_t)LIBOBS_API_VER,                                                                  \
			(uint32_t)(plugin_qt_version),                                                             \
		},                                                                                                 \
	};                                                                                                         \
	OBS_ANDROID_PLUGIN_EXTERN_C EXPORT uint32_t obs_android_plugin_abi_version(void);                          \
	OBS_ANDROID_PLUGIN_EXTERN_C uint32_t obs_android_plugin_abi_version(void)                                  \
	{                                                                                                          \
		return obs_android_plugin_abi_note_record_.desc.abi_version;                                       \
	}

#define OBS_DECLARE_ANDROID_PLUGIN_ABI_EX(plugin_tier) OBS_DECLARE_ANDROID_PLUGIN_ABI_V2((plugin_tier), 0u)
#define OBS_DECLARE_ANDROID_PLUGIN_ABI() OBS_DECLARE_ANDROID_PLUGIN_ABI_V2(OBS_ANDROID_PLUGIN_TIER_PURE_C, 0u)

#ifdef QT_VERSION
#define OBS_DECLARE_ANDROID_QT_PLUGIN_ABI() \
	OBS_DECLARE_ANDROID_PLUGIN_ABI_V2(OBS_ANDROID_PLUGIN_TIER_QT_UI, (uint32_t)QT_VERSION)
#endif

#ifdef __cplusplus
}
#endif
