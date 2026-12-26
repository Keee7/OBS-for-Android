/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.TargetApi;
import android.content.Context;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.service.quicksettings.Tile;

import com.obsproject.studio.R;

@TargetApi(Build.VERSION_CODES.N)
public final class ObsStreamTileService extends ObsBaseTileService {
    @Override
    protected int getTileRequestOffset() {
        return TILE_STREAM;
    }

    @Override
    protected void configureTile(Tile tile, Context locCtx, int lifecycle, int flags, boolean floating) {
        tile.setLabel(locCtx.getString(R.string.obs_tile_stream_label));
        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_obs_stream));

        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            final ObsForegroundService.QuickActionState qa = ObsForegroundService.resolveQuickActionState(flags);
            if (qa.streaming) {
                tile.setState(Tile.STATE_ACTIVE);
                setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_live));
            } else {
                tile.setState(Tile.STATE_INACTIVE);
                setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_ready));
            }
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_INITIALIZING) {
            tile.setState(Tile.STATE_INACTIVE);
            setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_starting));
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_SHUTTING_DOWN) {
            tile.setState(Tile.STATE_UNAVAILABLE);
            setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_stopping));
        } else {
            tile.setState(Tile.STATE_INACTIVE);
            setSubtitleCompat(tile, locCtx.getString(R.string.obs_tile_state_tap_to_open));
        }
    }

    @Override
    protected void handleUnlockedClick() {
        final int lifecycle = ObsForegroundService.getLifecycleState();
        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            final int flags = ObsForegroundService.getLastActionFlags();
            final ObsForegroundService.QuickActionState qa = ObsForegroundService.resolveQuickActionState(flags);
            final boolean needsConfirm = qa.streaming
                    ? ((flags & ObsForegroundService.ACTION_FLAG_WARN_STOP_STREAM) != 0)
                    : ((flags & ObsForegroundService.ACTION_FLAG_WARN_START_STREAM) != 0);
            if (needsConfirm && !ObsForegroundService.isAppInForeground()) {
                bringObsToFrontFromTile();
            }
            ObsForegroundService.dispatchQuickAction(ObsForegroundService.ACTION_TILE_TOGGLE_STREAM);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_INITIALIZING) {
            ObsForegroundService.queuePendingQuickAction(ObsForegroundService.ACTION_TILE_COLD_START_STREAM, true);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_NOT_STARTED) {
            launchObsFromTile(ObsForegroundService.ACTION_TILE_COLD_START_STREAM, true);
        }
    }
}
