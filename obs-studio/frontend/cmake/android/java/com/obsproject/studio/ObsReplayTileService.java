/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.TargetApi;
import android.content.Context;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.service.quicksettings.Tile;

import com.obsproject.studio.R;

@TargetApi(Build.VERSION_CODES.N)
public final class ObsReplayTileService extends ObsBaseTileService {
    @Override
    protected int getTileRequestOffset() {
        return TILE_REPLAY;
    }

    @Override
    protected void configureTile(Tile tile, Context locCtx, int lifecycle, int flags, boolean floating) {
        tile.setLabel(locCtx.getString(R.string.obs_tile_replay_label));
        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_obs_replay));

        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            final ObsForegroundService.QuickActionState qa = ObsForegroundService.resolveQuickActionState(flags);
            if (qa.canSaveReplay) {
                tile.setState(Tile.STATE_ACTIVE);
                setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_replay_ready));
            } else {
                tile.setState(Tile.STATE_UNAVAILABLE);
                setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_replay_off));
            }
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_INITIALIZING) {
            tile.setState(Tile.STATE_UNAVAILABLE);
            setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_starting));
        } else {
            tile.setState(Tile.STATE_UNAVAILABLE);
            setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_replay_off));
        }
    }

    @Override
    protected void handleUnlockedClick() {
        if (ObsForegroundService.getLifecycleState() != ObsForegroundService.LIFECYCLE_READY)
            return;
        final ObsForegroundService.QuickActionState qa =
                ObsForegroundService.resolveQuickActionState(ObsForegroundService.getLastActionFlags());
        if (qa.canSaveReplay) {
            ObsForegroundService.dispatchQuickAction(ObsForegroundService.ACTION_SAVE_REPLAY);
        }
    }
}
