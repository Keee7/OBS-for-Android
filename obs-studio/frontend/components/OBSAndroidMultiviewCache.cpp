/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidMultiviewCache.hpp"

#include <obs.hpp>
#include <graphics/vec4.h>
#include <util/base.h>
#include <util/platform.h>

#include <sys/system_properties.h>

#include <stdlib.h>
#include <string.h>

namespace {

constexpr uint64_t STATS_WINDOW_NS = UINT64_C(5000000000);
constexpr uint32_t PROPERTY_REFRESH_GATE = 63;
constexpr int OPT_MASK_DEFAULT = 5;
constexpr int OPT_MASK_VALID = 5;

int property_opt_mask()
{
	char value[PROP_VALUE_MAX] = {0};
	if (__system_property_get("debug.obs.multiview.opt", value) <= 0)
		return OPT_MASK_DEFAULT;
	char *end = nullptr;
	const long parsed = strtol(value, &end, 10);
	if (end == value || parsed < 0)
		return OPT_MASK_DEFAULT;
	return (int)parsed & OPT_MASK_VALID;
}

bool property_flag(const char *key)
{
	char value[PROP_VALUE_MAX] = {0};
	return __system_property_get(key, value) > 0 && strcmp(value, "1") == 0;
}

} // namespace

OBSAndroidMultiviewCache::OBSAndroidMultiviewCache() = default;

OBSAndroidMultiviewCache::~OBSAndroidMultiviewCache()
{
	/* GL resources must be destroyed explicitly through DestroyGfx() on
	 * the graphics thread. */
}

int OBSAndroidMultiviewCache::BeginFrame()
{
	if (gateCountdown > 0) {
		gateCountdown--;
	} else {
		gateCountdown = PROPERTY_REFRESH_GATE;
		mask = property_opt_mask();
		logStats = property_flag("debug.obs.display_stats");
	}

	frames++;

	if (!logStats) {
		windowStartNs = 0;
		return mask;
	}

	const uint64_t now_ns = os_gettime_ns();
	if (!windowStartNs) {
		windowStartNs = now_ns;
		return mask;
	}
	if (now_ns <= windowStartNs || (now_ns - windowStartNs) < STATS_WINDOW_NS)
		return mask;

	const uint64_t elapsed_ms = (now_ns - windowStartNs) / UINT64_C(1000000);
	blog(LOG_INFO, "Android multiview opt (win=%llums): mask=%d frames=%llu ppi_blits=%llu",
	     (unsigned long long)elapsed_ms, mask, (unsigned long long)frames, (unsigned long long)ppiBlits);

	windowStartNs = now_ns;
	frames = 0;
	ppiBlits = 0;
	return mask;
}

bool OBSAndroidMultiviewCache::BeginSharedMain(uint32_t w, uint32_t h)
{
	if (mainInProgress || !w || !h)
		return false;
	if (!mainRender)
		mainRender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
	if (!mainRender)
		return false;

	gs_texrender_reset(mainRender);
	if (!gs_texrender_begin(mainRender, w, h))
		return false;

	/* The cached tile replaces the black backgroundColor fill + main
	 * canvas draw; clearing to opaque black makes the baked texture
	 * self-contained. */
	struct vec4 black;
	vec4_set(&black, 0.0f, 0.0f, 0.0f, 1.0f);
	gs_clear(GS_CLEAR_COLOR, &black, 0.0f, 0);

	mainW = w;
	mainH = h;
	mainInProgress = true;
	return true;
}

void OBSAndroidMultiviewCache::EndSharedMain()
{
	if (!mainInProgress)
		return;
	gs_texrender_end(mainRender);
	mainInProgress = false;
	ppiBlits++;
}

gs_texture_t *OBSAndroidMultiviewCache::SharedMainTexture() const
{
	if (!mainRender || mainInProgress)
		return nullptr;
	return gs_texrender_get_texture(mainRender);
}

void OBSAndroidMultiviewCache::DrawSharedMain(float logicalW, float logicalH)
{
	gs_texture_t *tex = SharedMainTexture();
	if (!tex)
		return;
	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (!effect)
		return;
	gs_eparam_t *image = gs_effect_get_param_by_name(effect, "image");
	if (!image)
		return;

	/* obs_render_main_texture() wrote sRGB-encoded bytes into the RGBA
	 * texrender while framebuffer sRGB was enabled. Sample those bytes
	 * raw and write them raw (no decode, no extra encode), exactly like
	 * the direct path's final swapchain values. */
	const bool previousSrgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);
	gs_effect_set_texture(image, tex);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_quadf(tex, 0, logicalW, logicalH);
	gs_blend_state_pop();

	gs_enable_framebuffer_srgb(previousSrgb);
}

bool OBSAndroidMultiviewCache::BakeSharedMain(OBSAndroidMultiviewCache &cache, uint32_t w, uint32_t h, float fw,
					      float fh)
{
	if (!cache.BeginSharedMain(w, h))
		return false;

	/* The shared texture replaces the direct main-canvas draw in a tile
	 * that covers the same logical rect; ortho 0..fw x 0..fh maps the
	 * canvas texel-for-texel into the w x h texrender. */
	gs_ortho(0.0f, fw, 0.0f, fh, -100.0f, 100.0f);
	obs_render_main_texture();

	cache.EndSharedMain();
	return cache.SharedMainTexture() != nullptr;
}

void OBSAndroidMultiviewCache::DrawBorder(float tx, float ty, float w, float h, float t, uint32_t color)
{
	if (w <= 0.0f || h <= 0.0f || t <= 0.0f)
		return;

	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	if (!solid)
		return;
	gs_eparam_t *colorParam = gs_effect_get_param_by_name(solid, "color");
	if (!colorParam)
		return;

	auto drawBox = [&](float bx, float by, float cx, float cy) {
		gs_matrix_push();
		gs_matrix_translate3f(bx, by, 0.0f);
		gs_effect_set_color(colorParam, color);
		while (gs_effect_loop(solid, "Solid"))
			gs_draw_sprite(nullptr, 0, (uint32_t)cx, (uint32_t)cy);
		gs_matrix_pop();
	};

	drawBox(tx, ty, w, t);
	drawBox(tx, ty + h - t, w, t);
	const float innerH = h - t * 2.0f;
	if (innerH > 0.0f) {
		drawBox(tx, ty + t, t, innerH);
		drawBox(tx + w - t, ty + t, t, innerH);
	}
}

void OBSAndroidMultiviewCache::DestroyGfx()
{
	if (mainRender) {
		gs_texrender_destroy(mainRender);
		mainRender = nullptr;
	}
	mainW = mainH = 0;
	mainInProgress = false;
}
