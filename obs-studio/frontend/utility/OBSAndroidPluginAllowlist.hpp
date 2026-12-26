/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <array>
#include <string_view>

namespace OBSAndroidPluginContract {

/* v1 pure-C native plugin allowed DT_NEEDED entries.
 * Arbitrary plugin-private .so files and Qt6 libraries are rejected for pure-c. */
inline constexpr std::array<std::string_view, 18> kAllowedDtNeeded = {
	"liblibobs.so",
	"libobs-frontend-api.so",
	"libc++_shared.so",
	"libc.so",
	"libm.so",
	"libdl.so",
	"liblog.so",
	"libz.so",
	"libGLESv2.so",
	"libGLESv3.so",
	"libEGL.so",
	"libandroid.so",
	"libmediandk.so",
	"libaaudio.so",
	"libcamera2ndk.so",
	"libjnigraphics.so",
	"libnativewindow.so",
	"libOpenSLES.so",
};

/* Additional host Qt6 libraries permitted for v2 qt-ui plugins (exact Qt version match required). */
inline constexpr std::array<std::string_view, 6> kAllowedQtUiDtNeeded = {
	"libQt6Core_arm64-v8a.so",
	"libQt6Gui_arm64-v8a.so",
	"libQt6Widgets_arm64-v8a.so",
	"libQt6Network_arm64-v8a.so",
	"libQt6Svg_arm64-v8a.so",
	"libQt6Xml_arm64-v8a.so",
};

/* Host libraries covered by the build-time static host symbol manifest. */
inline constexpr std::array<std::string_view, 8> kHostManifestLibraries = {
	"liblibobs.so",
	"libobs-frontend-api.so",
	"libQt6Core_arm64-v8a.so",
	"libQt6Gui_arm64-v8a.so",
	"libQt6Widgets_arm64-v8a.so",
	"libQt6Network_arm64-v8a.so",
	"libQt6Svg_arm64-v8a.so",
	"libQt6Xml_arm64-v8a.so",
};

/* Explicitly blocked Qt private symbol fragments (never block QtPrivate:: or QPrivateSignal,
 * which are emitted by public Qt6 signal/slot and metatype headers under version Qt_6). */
inline constexpr std::array<std::string_view, 8> kForbiddenQtPrivateSymbols = {
	"QtAndroidPrivate",
	"QObjectPrivate",
	"QWidgetPrivate",
	"QWindowPrivate",
	"QGuiApplicationPrivate",
	"QApplicationPrivate",
	"QPlatformNativeInterface",
	"QPlatformIntegration",
};

/* Audited pure-C non-UI obs-frontend-api symbols permitted in v1.
 * Any undefined symbol starting with "obs_frontend_" not listed here is
 * rejected at install time (blocks Qt/QWidget/QDockWidget/QAction/Tray/
 * Projector/UI-translation/open-dialog/deprecated global-config symbols).
 * VirtualCam start/stop/active/output are safe pure-C no-op/query entry points
 * on Android and are required by popular upstream plugins (e.g. Move, Source Record). */
inline constexpr std::array<std::string_view, 84> kAllowedFrontendApiSymbols = {
	"obs_frontend_add_canvas",
	"obs_frontend_add_event_callback",
	"obs_frontend_add_preload_callback",
	"obs_frontend_add_save_callback",
	"obs_frontend_add_scene_collection",
	"obs_frontend_add_tools_menu_item",
	"obs_frontend_add_undo_redo_action",
	"obs_frontend_can_paste_sceneitem",
	"obs_frontend_copy_sceneitem",
	"obs_frontend_create_profile",
	"obs_frontend_defer_save_begin",
	"obs_frontend_defer_save_end",
	"obs_frontend_delete_profile",
	"obs_frontend_duplicate_profile",
	"obs_frontend_get_app_config",
	"obs_frontend_get_canvases",
	"obs_frontend_get_current_preview_scene",
	"obs_frontend_get_current_profile",
	"obs_frontend_get_current_profile_path",
	"obs_frontend_get_current_record_output_path",
	"obs_frontend_get_current_scene",
	"obs_frontend_get_current_scene_collection",
	"obs_frontend_get_current_transition",
	"obs_frontend_get_last_recording",
	"obs_frontend_get_last_replay",
	"obs_frontend_get_last_screenshot",
	"obs_frontend_get_locale_string",
	"obs_frontend_get_profile_config",
	"obs_frontend_get_profiles",
	"obs_frontend_get_recording_output",
	"obs_frontend_get_replay_buffer_output",
	"obs_frontend_get_scene_collections",
	"obs_frontend_get_scene_names",
	"obs_frontend_get_scenes",
	"obs_frontend_get_streaming_output",
	"obs_frontend_get_streaming_service",
	"obs_frontend_get_tbar_position",
	"obs_frontend_get_transition_duration",
	"obs_frontend_get_transitions",
	"obs_frontend_get_user_config",
	"obs_frontend_get_virtualcam_output",
	"obs_frontend_is_safe_mode_enabled",
	"obs_frontend_is_theme_dark",
	"obs_frontend_paste_sceneitem",
	"obs_frontend_preview_enabled",
	"obs_frontend_preview_program_mode_active",
	"obs_frontend_preview_program_trigger_transition",
	"obs_frontend_recording_active",
	"obs_frontend_recording_add_chapter",
	"obs_frontend_recording_pause",
	"obs_frontend_recording_paused",
	"obs_frontend_recording_split_file",
	"obs_frontend_recording_start",
	"obs_frontend_recording_stop",
	"obs_frontend_release_tbar",
	"obs_frontend_remove_canvas",
	"obs_frontend_remove_event_callback",
	"obs_frontend_remove_preload_callback",
	"obs_frontend_remove_save_callback",
	"obs_frontend_replay_buffer_active",
	"obs_frontend_replay_buffer_save",
	"obs_frontend_replay_buffer_start",
	"obs_frontend_replay_buffer_stop",
	"obs_frontend_reset_video",
	"obs_frontend_save",
	"obs_frontend_save_streaming_service",
	"obs_frontend_set_current_preview_scene",
	"obs_frontend_set_current_profile",
	"obs_frontend_set_current_scene",
	"obs_frontend_set_current_scene_collection",
	"obs_frontend_set_current_transition",
	"obs_frontend_set_preview_enabled",
	"obs_frontend_set_preview_program_mode",
	"obs_frontend_set_streaming_service",
	"obs_frontend_set_tbar_position",
	"obs_frontend_set_transition_duration",
	"obs_frontend_start_virtualcam",
	"obs_frontend_stop_virtualcam",
	"obs_frontend_streaming_active",
	"obs_frontend_streaming_start",
	"obs_frontend_streaming_stop",
	"obs_frontend_take_screenshot",
	"obs_frontend_take_source_screenshot",
	"obs_frontend_virtualcam_active",
};

/* Additional audited UI obs-frontend-api symbols permitted for v2 qt-ui plugins.
 * obs_frontend_add_custom_qdock, system tray, native window handle, projector,
 * and deprecated global-config remain blocked in v2.0. */
inline constexpr std::array<std::string_view, 10> kAllowedQtUiFrontendApiSymbols = {
	"obs_frontend_add_dock_by_id",
	"obs_frontend_add_tools_menu_qaction",
	"obs_frontend_get_main_window",
	"obs_frontend_open_sceneitem_edit_transform",
	"obs_frontend_open_source_filters",
	"obs_frontend_open_source_interaction",
	"obs_frontend_open_source_properties",
	"obs_frontend_pop_ui_translation",
	"obs_frontend_push_ui_translation",
	"obs_frontend_remove_dock",
};

inline bool isAllowedDtNeeded(std::string_view lib)
{
	for (std::string_view allowed : kAllowedDtNeeded) {
		if (lib == allowed)
			return true;
	}
	return false;
}

inline bool isAllowedQtUiDtNeeded(std::string_view lib)
{
	if (isAllowedDtNeeded(lib))
		return true;
	for (std::string_view allowed : kAllowedQtUiDtNeeded) {
		if (lib == allowed)
			return true;
	}
	return false;
}

inline bool isHostManifestLibrary(std::string_view lib)
{
	for (std::string_view entry : kHostManifestLibraries) {
		if (lib == entry)
			return true;
	}
	return false;
}

inline bool isAllowedFrontendApiSymbol(std::string_view sym)
{
	for (std::string_view allowed : kAllowedFrontendApiSymbols) {
		if (sym == allowed)
			return true;
	}
	return false;
}

inline bool isAllowedQtUiFrontendApiSymbol(std::string_view sym)
{
	if (isAllowedFrontendApiSymbol(sym))
		return true;
	for (std::string_view allowed : kAllowedQtUiFrontendApiSymbols) {
		if (sym == allowed)
			return true;
	}
	return false;
}

inline bool isForbiddenQtPrivateSymbol(std::string_view sym)
{
	for (std::string_view forbidden : kForbiddenQtPrivateSymbols) {
		if (sym.find(forbidden) != std::string_view::npos)
			return true;
	}
	return false;
}

} // namespace OBSAndroidPluginContract
