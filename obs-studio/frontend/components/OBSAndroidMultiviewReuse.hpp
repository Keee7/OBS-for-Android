/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

struct obs_source;

/*
 * Stage 1C: Multiview scene-tile main-canvas reuse.
 *
 * Returns true only when the Multiview tile for |src| may be drawn with
 * obs_render_main_texture() instead of obs_source_video_render(src): the
 * runtime switch debug.obs.multiview.reuse_canvas must be "1", and the main
 * output channel must be a steady-state, unfiltered transition whose active
 * source is exactly |src| with identity transform and an SDR main texture.
 * Every rejected call is counted under its fallback reason; counters are
 * flushed every 5 s when debug.obs.display_stats=1 or reuse_canvas=1.
 */
bool obsAndroidMultiviewCanReuseMainCanvas(obs_source *src);
