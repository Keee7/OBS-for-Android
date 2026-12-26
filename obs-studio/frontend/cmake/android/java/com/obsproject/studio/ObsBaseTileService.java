/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Base Quick Settings TileService for OBS for Android (Issue #60).
 *
 * Security & lifecycle invariants:
 *   - Protected by android.permission.BIND_QUICK_SETTINGS_TILE (SystemUI only).
 *   - Cold-start / initializing actions are queued strictly in-process inside
 *     ObsForegroundService (with TTL) instead of external Intent extras on QtActivity.
 *   - On lock screen, defers action behind unlockAndRun() so pocket taps cannot
 *     start streaming or recording.
 *   - Uses startActivityAndCollapse(PendingIntent) on API 34+ (compileSdk 36)
 *     and falls back to startActivityAndCollapse(Intent) on API 24-33.
 */
package com.obsproject.studio;

import android.annotation.TargetApi;
import android.app.PendingIntent;
import android.app.StatusBarManager;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.drawable.Icon;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.service.quicksettings.Tile;
import android.service.quicksettings.TileService;
import android.util.Log;

import com.obsproject.studio.R;

import java.util.Collections;
import java.util.Locale;
import java.util.Set;
import java.util.WeakHashMap;
import java.util.concurrent.Executor;

@TargetApi(Build.VERSION_CODES.N)
public abstract class ObsBaseTileService extends TileService {
    private static final String TAG = "OBS-tile";

    public static final int TILE_RECORD = 1;
    public static final int TILE_STREAM = 2;
    public static final int TILE_REPLAY = 3;
    public static final int TILE_FLOATING = 4;

    private static final Class<?>[] ALL_TILE_CLASSES = new Class<?>[] {
        ObsRecordTileService.class,
        ObsStreamTileService.class,
        ObsReplayTileService.class,
        ObsFloatingTileService.class,
    };

    private static final Handler MAIN_HANDLER = new Handler(Looper.getMainLooper());
    private static final Set<ObsBaseTileService> LIVE_TILES =
            Collections.newSetFromMap(new WeakHashMap<ObsBaseTileService, Boolean>());

    private static volatile int lastRefreshedLifecycle = -1;
    private static volatile int lastRefreshedFlags = -1;
    private static volatile boolean lastRefreshedFloating = false;
    private static volatile String lastRefreshedLocale = "";
    private static volatile boolean hasRefreshedOnce = false;

    @Override
    public void onStartListening() {
        super.onStartListening();
        synchronized (LIVE_TILES) {
            LIVE_TILES.add(this);
        }
        updateTileNow();
    }

    @Override
    public void onStopListening() {
        synchronized (LIVE_TILES) {
            LIVE_TILES.remove(this);
        }
        super.onStopListening();
    }

    @Override
    public void onDestroy() {
        synchronized (LIVE_TILES) {
            LIVE_TILES.remove(this);
        }
        super.onDestroy();
    }

    @Override
    public void onTileAdded() {
        super.onTileAdded();
        updateTileNow();
    }

    @Override
    public void onClick() {
        super.onClick();
        final Runnable action = new Runnable() {
            @Override
            public void run() {
                handleUnlockedClick();
                // Do not immediately re-push stale flags during READY async dispatch;
                // native state transition will push the real updated tile via LIVE_TILES.
                if (ObsForegroundService.getLifecycleState() != ObsForegroundService.LIFECYCLE_READY) {
                    updateTileNow();
                }
            }
        };
        if (isLocked()) {
            unlockAndRun(action);
        } else {
            action.run();
        }
    }

    protected final void updateTileNow() {
        final Tile tile = getQsTile();
        if (tile == null)
            return;
        final int lifecycle = ObsForegroundService.getLifecycleState();
        final int flags = ObsForegroundService.getLastActionFlags();
        final boolean floating = ObsFloatingControlsHost.isDesiredEnabled();
        configureTile(tile, getLocalizedContext(), lifecycle, flags, floating);
        try {
            tile.updateTile();
        } catch (Throwable t) {
            Log.w(TAG, "updateTile 失败: " + t);
        }
    }

    protected abstract void configureTile(Tile tile, Context locCtx, int lifecycle, int flags, boolean floating);

    protected abstract void handleUnlockedClick();

    protected final Context getLocalizedContext() {
        final String tag = ObsForegroundService.getAppLocale();
        if (tag == null || tag.isEmpty())
            return this;
        try {
            final Locale locale = Locale.forLanguageTag(tag);
            final Configuration cfg = new Configuration(getResources().getConfiguration());
            cfg.setLocale(locale);
            return createConfigurationContext(cfg);
        } catch (Throwable t) {
            return this;
        }
    }

    protected final void setSubtitleCompat(Tile tile, CharSequence subtitle) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            tile.setSubtitle(subtitle);
        }
    }

    /**
     * Launch an Activity from a Quick Settings tile using TileService.startActivityAndCollapse()
     * so Android 10-15+ Background Activity Launch (BAL) restrictions allow the launch even when
     * OBS is idle in the background without SYSTEM_ALERT_WINDOW.
     */
    @SuppressWarnings("deprecation")
    protected final void startActivityAndCollapseCompat(Intent intent, int requestCode) {
        if (intent == null)
            return;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                final int pf = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE;
                final PendingIntent pi = PendingIntent.getActivity(this, requestCode, intent, pf);
                startActivityAndCollapse(pi);
            } else {
                startActivityAndCollapse(intent);
            }
        } catch (Throwable t) {
            Log.w(TAG, "startActivityAndCollapse 失败，回退 startActivity: " + t);
            try {
                startActivity(intent);
            } catch (Throwable fallbackErr) {
                Log.w(TAG, "回退 startActivity 失败: " + fallbackErr);
            }
        }
    }

    /** Bring an already-running OBS QtActivity to the foreground via TileService BAL-exempt path. */
    protected final void bringObsToFrontFromTile() {
        startActivityAndCollapseCompat(ObsForegroundService.buildBringToFrontIntent(this),
                210 + getTileRequestOffset());
    }

    /**
     * Launch QtActivity safely from a Quick Settings tile without CLEAR_TASK,
     * optionally queueing an in-process trusted pending action.
     */
    protected final void launchObsFromTile(int pendingActionCode, boolean trusted) {
        if (pendingActionCode != 0) {
            ObsForegroundService.queuePendingQuickAction(pendingActionCode, trusted);
        }
        bringObsToFrontFromTile();
    }

    protected int getTileRequestOffset() {
        return 0;
    }

    /** Request SystemUI to refresh all OBS tiles only when observable state actually changed. */
    public static void requestAllTilesRefresh(Context ctx, boolean force) {
        if (ctx == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.N)
            return;
        final int lifecycle = ObsForegroundService.getLifecycleState();
        final int flags = ObsForegroundService.getLastActionFlags();
        final boolean floating = ObsFloatingControlsHost.isDesiredEnabled();
        final String loc = ObsForegroundService.getAppLocale();
        if (!force && hasRefreshedOnce
                && lastRefreshedLifecycle == lifecycle
                && lastRefreshedFlags == flags
                && lastRefreshedFloating == floating
                && loc.equals(lastRefreshedLocale)) {
            return;
        }
        hasRefreshedOnce = true;
        lastRefreshedLifecycle = lifecycle;
        lastRefreshedFlags = flags;
        lastRefreshedFloating = floating;
        lastRefreshedLocale = loc;

        final Context app = ctx.getApplicationContext();
        // 1) Push immediate in-process updates to all tiles currently listening in the open shade.
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                final ObsBaseTileService[] snapshot;
                synchronized (LIVE_TILES) {
                    snapshot = LIVE_TILES.toArray(new ObsBaseTileService[0]);
                }
                for (ObsBaseTileService tileSvc : snapshot) {
                    if (tileSvc != null)
                        tileSvc.updateTileNow();
                }
            }
        });
        // 2) Also nudge SystemUI for any tile not currently listening.
        for (Class<?> cls : ALL_TILE_CLASSES) {
            try {
                TileService.requestListeningState(app, new ComponentName(app, cls));
            } catch (Throwable t) {
                Log.w(TAG, "requestListeningState(" + cls.getSimpleName() + ") 失败: " + t);
            }
        }
    }

    /** Android 13+ (API 33): whether StatusBarManager.requestAddTileService is supported. */
    public static boolean supportsAddTileRequest() {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU;
    }

    /** Android 13+ (API 33): request SystemUI to add one specific OBS tile. */
    public static boolean requestAddTile(Context ctx, int tileId) {
        if (ctx == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU)
            return false;
        final Context app = ctx.getApplicationContext();
        final Class<?> cls;
        final int labelRes;
        final int iconRes;
        switch (tileId) {
        case TILE_RECORD:
            cls = ObsRecordTileService.class;
            labelRes = R.string.obs_tile_record_label;
            iconRes = R.drawable.ic_qs_obs_record;
            break;
        case TILE_STREAM:
            cls = ObsStreamTileService.class;
            labelRes = R.string.obs_tile_stream_label;
            iconRes = R.drawable.ic_qs_obs_stream;
            break;
        case TILE_REPLAY:
            cls = ObsReplayTileService.class;
            labelRes = R.string.obs_tile_replay_label;
            iconRes = R.drawable.ic_qs_obs_replay;
            break;
        case TILE_FLOATING:
            cls = ObsFloatingTileService.class;
            labelRes = R.string.obs_tile_floating_label;
            iconRes = R.drawable.ic_qs_obs_floating;
            break;
        default:
            return false;
        }

        try {
            final StatusBarManager sbm = app.getSystemService(StatusBarManager.class);
            if (sbm == null)
                return false;
            final Context locCtx = buildLocalizedAppContext(app);
            final ComponentName cn = new ComponentName(app, cls);
            final CharSequence label = locCtx.getString(labelRes);
            final Icon icon = Icon.createWithResource(app, iconRes);
            final Executor mainExec = app.getMainExecutor();
            sbm.requestAddTileService(cn, label, icon, mainExec, new java.util.function.Consumer<Integer>() {
                @Override
                public void accept(Integer resultCode) {
                    Log.i(TAG, "requestAddTileService(" + cls.getSimpleName() + ") result=" + resultCode);
                }
            });
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "requestAddTileService 失败: " + t);
            return false;
        }
    }

    private static Context buildLocalizedAppContext(Context app) {
        final String tag = ObsForegroundService.getAppLocale();
        if (tag == null || tag.isEmpty())
            return app;
        try {
            final Configuration cfg = new Configuration(app.getResources().getConfiguration());
            cfg.setLocale(Locale.forLanguageTag(tag));
            return app.createConfigurationContext(cfg);
        } catch (Throwable t) {
            return app;
        }
    }
}
