/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.TargetApi;
import android.content.Context;
import android.content.Intent;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.service.quicksettings.Tile;

import com.obsproject.studio.R;

@TargetApi(Build.VERSION_CODES.N)
public final class ObsFloatingTileService extends ObsBaseTileService {
    @Override
    protected int getTileRequestOffset() {
        return TILE_FLOATING;
    }

    @Override
    protected void configureTile(Tile tile, Context locCtx, int lifecycle, int flags, boolean floating) {
        tile.setLabel(locCtx.getString(R.string.obs_tile_floating_label));
        tile.setIcon(Icon.createWithResource(this, R.drawable.ic_qs_obs_floating));

        if (lifecycle == ObsForegroundService.LIFECYCLE_READY) {
            tile.setState(floating ? Tile.STATE_ACTIVE : Tile.STATE_INACTIVE);
            setSubtitleCompat(tile, locCtx.getString(
                    floating ? R.string.obs_tile_state_on : R.string.obs_tile_state_off));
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
            final boolean enabling = !ObsFloatingControlsHost.isDesiredEnabled();
            if (enabling && !ObsFloatingControlsHost.canDrawOverlays(this)) {
                final Intent permIntent = ObsFloatingControlsHost.buildOverlayPermissionIntent(this);
                if (permIntent != null)
                    startActivityAndCollapseCompat(permIntent, 220 + getTileRequestOffset());
            }
            ObsForegroundService.dispatchQuickAction(ObsForegroundService.ACTION_TOGGLE_FLOATING);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_INITIALIZING) {
            ObsForegroundService.queuePendingQuickAction(ObsForegroundService.ACTION_TOGGLE_FLOATING, true);
        } else if (lifecycle == ObsForegroundService.LIFECYCLE_NOT_STARTED) {
            launchObsFromTile(0, true);
        }
    }
}
