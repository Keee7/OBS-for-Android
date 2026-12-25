/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Minimal Pure-C external OBS for Android plugin sample.
 *
 * Demonstrates:
 *  - OBS_DECLARE_ANDROID_PLUGIN_ABI() (.note.obs.android.abi + ABI export)
 *  - Video filter with GLES-compatible .effect shader loaded via obs_module_file()
 *  - Pure-C obs-frontend-api event callback (no Qt dependency)
 *  - Localized strings via data/locale/en-US.ini and zh-CN.ini
 */

#include <graphics/vec4.h>
#include <obs-android-plugin-abi.h>
#include <obs-frontend-api.h>
#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-sample-tint-filter", "en-US")
OBS_DECLARE_ANDROID_PLUGIN_ABI()

struct tint_filter_data {
	obs_source_t *context;
	gs_effect_t *effect;
	gs_eparam_t *param_tint_color;
	gs_eparam_t *param_strength;
	struct vec4 tint_color;
	float strength;
};

static const char *tint_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("SampleTintFilter");
}

static void tint_update(void *data, obs_data_t *settings)
{
	struct tint_filter_data *f = data;
	const uint32_t color = (uint32_t)obs_data_get_int(settings, "color");
	vec4_from_rgba(&f->tint_color, color);
	f->strength = (float)obs_data_get_double(settings, "strength");
}

static void *tint_create(obs_data_t *settings, obs_source_t *context)
{
	struct tint_filter_data *f = bzalloc(sizeof(*f));
	f->context = context;

	char *effect_path = obs_module_file("tint.effect");
	obs_enter_graphics();
	f->effect = gs_effect_create_from_file(effect_path, NULL);
	if (f->effect) {
		f->param_tint_color = gs_effect_get_param_by_name(f->effect, "tint_color");
		f->param_strength = gs_effect_get_param_by_name(f->effect, "strength");
	}
	obs_leave_graphics();
	bfree(effect_path);

	if (!f->effect) {
		blog(LOG_ERROR, "[android-sample-tint-filter] Failed to load tint.effect");
		bfree(f);
		return NULL;
	}

	tint_update(f, settings);
	return f;
}

static void tint_destroy(void *data)
{
	struct tint_filter_data *f = data;
	if (!f)
		return;
	if (f->effect) {
		obs_enter_graphics();
		gs_effect_destroy(f->effect);
		obs_leave_graphics();
	}
	bfree(f);
}

static void tint_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct tint_filter_data *f = data;

	if (!obs_source_process_filter_begin(f->context, GS_RGBA, OBS_ALLOW_DIRECT_RENDERING))
		return;

	gs_effect_set_vec4(f->param_tint_color, &f->tint_color);
	gs_effect_set_float(f->param_strength, f->strength);

	obs_source_process_filter_end(f->context, f->effect, 0, 0);
}

static obs_properties_t *tint_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_color(props, "color", obs_module_text("TintColor"));
	obs_properties_add_float_slider(props, "strength", obs_module_text("TintStrength"), 0.0, 1.0, 0.05);
	return props;
}

static void tint_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "color", 0xFF3399FF);
	obs_data_set_default_double(settings, "strength", 0.35);
}

static struct obs_source_info g_tint_filter = {
	.id = "android_sample_tint_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = tint_get_name,
	.create = tint_create,
	.destroy = tint_destroy,
	.update = tint_update,
	.get_defaults = tint_defaults,
	.get_properties = tint_properties,
	.video_render = tint_video_render,
};

static void on_frontend_event(enum obs_frontend_event event, void *private_data)
{
	UNUSED_PARAMETER(private_data);
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		blog(LOG_INFO, "[android-sample-tint-filter] OBS finished loading (safe_mode=%d)",
		     obs_frontend_is_safe_mode_enabled() ? 1 : 0);
	}
}

bool obs_module_load(void)
{
	obs_register_source(&g_tint_filter);
	obs_frontend_add_event_callback(on_frontend_event, NULL);
	blog(LOG_INFO, "[android-sample-tint-filter] Loaded external Android plugin (ABI v%u)",
	     obs_android_plugin_abi_version());
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend_event, NULL);
}
