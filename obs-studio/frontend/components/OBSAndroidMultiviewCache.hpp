/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <graphics/graphics.h>

#include <cstdint>

/*
 * Multiview GPU optimizations, selected by the Android system property
 * debug.obs.multiview.opt (bitmask, default 5 = bit 0 + bit 2 enabled;
 * 0 restores the original Multiview::Render() path untouched):
 *
 *   bit 0 (1) — zero-overdraw thin borders (no full-frame / full-cell fill)
 *   bit 2 (4) — shared downscaled main-canvas texrender for Preview/Program
 *
 * The property is read through __system_property_get at most once every
 * 64 frames. All GL objects are created/destroyed on the graphics thread.
 */
class OBSAndroidMultiviewCache {
public:
	OBSAndroidMultiviewCache();
	~OBSAndroidMultiviewCache();

	/* Call once at the top of every Multiview::Render(); refreshes the
	 * property every 64 frames and flushes 5 s stats when
	 * debug.obs.display_stats=1. Returns the current opt bitmask (0, 1, 4 or 5). */
	int BeginFrame();

	/* Bit 2: shared downscaled main-canvas texture. BeginSharedMain()
	 * creates/clears a GS_RGBA texrender sized (w, h) and leaves its
	 * viewport/projection stack pushed for the caller to draw the main
	 * canvas; EndSharedMain() finishes the texrender. DrawSharedMain()
	 * composites the cached texture under the caller's current tile
	 * matrix/region. */
	bool BeginSharedMain(uint32_t w, uint32_t h);
	void EndSharedMain();
	gs_texture_t *SharedMainTexture() const;
	void DrawSharedMain(float logicalW, float logicalH);

	/* Bit 2: bake the main canvas downscaled into the shared texrender
	 * (w x h pixels) under an ortho covering the logical main canvas
	 * (fw x fh). Returns true when the cached texture is ready. */
	static bool BakeSharedMain(OBSAndroidMultiviewCache &cache, uint32_t w, uint32_t h, float fw, float fh);

	/* Bit 0: draw a zero-overdraw rectangular border of thickness t around
	 * (tx, ty, w, h) using OBS_EFFECT_SOLID under the current matrix. */
	static void DrawBorder(float tx, float ty, float w, float h, float t, uint32_t color);

	/* Must be called inside obs_enter_graphics() before destruction. */
	void DestroyGfx();

private:
	int mask = 5;
	bool logStats = false;
	uint32_t gateCountdown = 0;
	uint64_t windowStartNs = 0;
	uint64_t frames = 0;
	uint64_t ppiBlits = 0;

	gs_texrender_t *mainRender = nullptr;
	uint32_t mainW = 0;
	uint32_t mainH = 0;
	bool mainInProgress = false;
};
