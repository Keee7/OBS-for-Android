/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.TargetApi;
import android.content.Context;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.service.quicksettings.Tile;

import com.obsproject.studio.R;

@TargetApi(Build.VERSION_CODES.N)
public final class ObsRecordTileService extends ObsBaseTileService {
    @Override
    protected int getTileRequestOffset() {
        return TILE_RECORD;
    }

    @Override
    protected void configureTile(Tile tile, Context locCtx, int lifecycle, int flags, boolean floating) {
        tile.setLabel(locCtx.getString(R.string.obs_tile_record_label));
        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_obs_record));

        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            final ObsForegroundService.QuickActionState qa = ObsForegroundService.resolveQuickActionState(flags);
            if (qa.recording) {
                tile.setState(Tile.STATE_ACTIVE);
                setSubtitleCompat(tile, locCtx.getString(
                        qa.recPaused ? R.string.obs_tile_state_paused : R.string.obs_tile_state_recording));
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
            ObsForegroundService.dispatchQuickAction(ObsForegroundService.ACTION_TILE_TOGGLE_RECORD);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_INITIALIZING) {
            ObsForegroundService.queuePendingQuickAction(ObsForegroundService.ACTION_TILE_COLD_START_RECORD, true);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_NOT_STARTED) {
            launchObsFromTile(ObsForegroundService.ACTION_TILE_COLD_START_RECORD, true);
        }
    }
}
