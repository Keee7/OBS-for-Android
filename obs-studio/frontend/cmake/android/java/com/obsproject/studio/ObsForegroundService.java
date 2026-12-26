/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Foreground keep-alive service that keeps streaming, recording, and capture alive when the app
 * moves to the background.
 *
 * Foreground service type design:
 *   - Uses specialUse (API 34+) as the base type for encoding/streaming/recording, avoiding
 *     dataSync duration limits and avoiding requiring RECORD_AUDIO when recording without audio.
 *   - Adds mediaProjection while ObsProjectionHost.projectionActive() is true. Because
 *     MediaProjectionManager.getMediaProjection() requires an active mediaProjection FGS before
 *     issuing a token, ensureProjectionForeground() promotes the service first and then runs the
 *     token-exchange continuation; retypeIfNeeded() drops the flag after projection ends.
 *   - Dynamically adds camera/microphone types when those capture sources are active and permitted.
 *   - All used types must match cmake/android/AndroidManifest.xml, otherwise startForeground()
 *     throws SecurityException.
 *
 * Threading: start/stop are invoked from native (Qt GUI thread); Service callbacks run on the
 * Android main thread. onStartCommand() calls promoteToForeground() immediately to satisfy the
 * 5-second startForegroundService() contract.
 */
package com.obsproject.studio;

import com.obsproject.studio.R;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.content.res.Configuration;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.util.Log;
import android.view.Window;
import android.view.WindowManager;

import java.util.Locale;

public final class ObsForegroundService extends Service {
    private static final String TAG = "OBS-keepalive";

    private static final String CHANNEL_ID = "obs.keepalive";
    private static final int NOTIF_ID = 0x0B51;
    private static final int ALERT_NOTIF_ID = 0x0B52;
    private static final String WAKELOCK_TAG = "obs:keepalive";

    /** 通知栏文案的"状态"字段，由 native 传进来（streaming/recording/…） */
    private static final String EXTRA_STATE = "obs.state";
    /** 通知栏快捷操作按钮的状态位（由 native 同步） */
    private static final String EXTRA_ACTION_FLAGS = "obs.action_flags";

    public static final int ACTION_FLAG_STREAMING = 1 << 0;
    public static final int ACTION_FLAG_RECORDING = 1 << 1;
    public static final int ACTION_FLAG_RECORDING_PAUSED = 1 << 2;
    public static final int ACTION_FLAG_RECORDING_PAUSEABLE = 1 << 3;
    public static final int ACTION_FLAG_REPLAY_ACTIVE = 1 << 4;
    public static final int ACTION_FLAG_WARN_START_STREAM = 1 << 5;
    public static final int ACTION_FLAG_WARN_STOP_STREAM = 1 << 6;

    public static final int ACTION_START_STREAM = 1;
    public static final int ACTION_STOP_STREAM = 2;
    public static final int ACTION_START_RECORD = 3;
    public static final int ACTION_STOP_RECORD = 4;
    public static final int ACTION_PAUSE_RECORD = 5;
    public static final int ACTION_RESUME_RECORD = 6;
    public static final int ACTION_SAVE_REPLAY = 7;
    public static final int ACTION_TOGGLE_FLOATING = 8;
    public static final int ACTION_TILE_TOGGLE_RECORD = 9;
    public static final int ACTION_TILE_TOGGLE_STREAM = 10;
    public static final int ACTION_TILE_COLD_START_RECORD = 11;
    public static final int ACTION_TILE_COLD_START_STREAM = 12;
    public static final int ACTION_SHORTCUT_RECORD = 13;
    public static final int ACTION_SHORTCUT_STREAM = 14;

    public static final int LIFECYCLE_NOT_STARTED = 0;
    public static final int LIFECYCLE_INITIALIZING = 1;
    public static final int LIFECYCLE_READY = 2;
    public static final int LIFECYCLE_SHUTTING_DOWN = 3;

    private static final long PENDING_QUICK_ACTION_TTL_MS = 15_000L;

    private static final String INTENT_ACTION_START_STREAM = "com.obsproject.studio.action.START_STREAM";
    private static final String INTENT_ACTION_STOP_STREAM = "com.obsproject.studio.action.STOP_STREAM";
    private static final String INTENT_ACTION_START_RECORD = "com.obsproject.studio.action.START_RECORD";
    private static final String INTENT_ACTION_STOP_RECORD = "com.obsproject.studio.action.STOP_RECORD";
    private static final String INTENT_ACTION_PAUSE_RECORD = "com.obsproject.studio.action.PAUSE_RECORD";
    private static final String INTENT_ACTION_RESUME_RECORD = "com.obsproject.studio.action.RESUME_RECORD";
    private static final String INTENT_ACTION_SAVE_REPLAY = "com.obsproject.studio.action.SAVE_REPLAY";

    /** 当前活动实例（onCreate 里赋值，onDestroy 清掉）；静态 describe() 靠它取活状态 */
    private static volatile ObsForegroundService instance;

    /** native 侧要看的计数器：全部 volatile，只用于诊断，不做同步协议 */
    private static volatile int startRequests = 0;
    private static volatile int stopRequests = 0;
    private static volatile int createdCount = 0;
    private static volatile int destroyedCount = 0;
    private static volatile String lastState = "<idle>";
    private static volatile int lastActionFlags = 0;
    private static volatile boolean nativeActionReady = false;
    private static volatile int lifecycleState = LIFECYCLE_NOT_STARTED;
    private static final Object PENDING_ACTION_LOCK = new Object();
    private static int pendingQuickAction = 0;
    private static long pendingQuickActionAtMs = 0L;
    private static volatile Context savedAppContext = null;
    private static volatile boolean quickActionsEnabled = true;
    private static volatile boolean appInForeground = true;
    private static volatile boolean startPending = false;
    private static volatile boolean lastPromoteFailed = false;
    private static volatile String lastError = "<none>";
    private static volatile boolean wakeLockHeld = false;
    /** 最近一次真的传给 startForeground() 的类型串；API 33 及以下不按类型推，所以留 <none> */
    private static volatile String lastPromoteType = "<none>";
    /** 等"服务已带投影档"这一步的续体（只有一条活动投影 ⇒ 一个格子够） */
    private static volatile Runnable pendingAfterPromote = null;
    private static int pendingAfterPromoteGen = 0;
    /** OBS requested the service for output or camera/microphone capture. */
    private static boolean nativeRequested = false;
    /** OBS 前端选定的语言（BCP-47，如 "en-US" / "zh-CN"），空串表示跟随系统 */
    private static volatile String appLocale = "";

    private static final Handler MAIN_HANDLER = new Handler(Looper.getMainLooper());
    private static volatile boolean desiredKeepScreenOn = false;
    private static volatile boolean screenKeepOnActive = false;
    private static int lastKeepScreenOnActivityHash = 0;
    private static boolean lastKeepScreenOnRequested = false;

    private static volatile boolean cameraSourceActive;
    private static volatile boolean microphoneSourceActive;

    /** Called by the output watchdog when active source membership changes. */
    public static synchronized boolean setCaptureSources(Context context, boolean camera, boolean microphone) {
        boolean changed = cameraSourceActive != camera || microphoneSourceActive != microphone;
        cameraSourceActive = camera;
        microphoneSourceActive = microphone;
        // Retry a deferred upgrade once the app returns to the foreground.
        ObsForegroundService svc = instance;
        if (changed || (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && svc != null && appIsForeground() &&
                ((camera && !svc.promotedCamera && svc.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) ||
                 (microphone && !svc.promotedMicrophone && svc.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED))))
            retypeIfNeeded();
        return (camera && context.checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) ||
                (microphone && context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED);
    }

    private static boolean appIsForeground() {
        ActivityManager.RunningAppProcessInfo info = new ActivityManager.RunningAppProcessInfo();
        ActivityManager.getMyMemoryState(info);
        return info.importance <= ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND;
    }

    private boolean promotedCamera;
    private boolean promotedMicrophone;
    private PowerManager.WakeLock wakeLock;
    private NotificationManager nm;

    /* ===================== native 调进来的静态入口 ===================== */

    /** 通知栏与悬浮面板共用的状态位解析结果与幂等动作映射 */
    static final class QuickActionState {
        final boolean streaming;
        final boolean recording;
        final boolean recPaused;
        final boolean recPauseable;
        final boolean replayActive;
        final int streamAction;
        final int recordAction;
        final int pauseAction;
        final boolean canPause;
        final boolean canSaveReplay;

        QuickActionState(int flags) {
            this.streaming = (flags & ACTION_FLAG_STREAMING) != 0;
            this.recording = (flags & ACTION_FLAG_RECORDING) != 0;
            this.recPaused = (flags & ACTION_FLAG_RECORDING_PAUSED) != 0;
            this.recPauseable = (flags & ACTION_FLAG_RECORDING_PAUSEABLE) != 0;
            this.replayActive = (flags & ACTION_FLAG_REPLAY_ACTIVE) != 0;
            this.streamAction = this.streaming ? ACTION_STOP_STREAM : ACTION_START_STREAM;
            this.recordAction = this.recording ? ACTION_STOP_RECORD : ACTION_START_RECORD;
            this.pauseAction = this.recPaused ? ACTION_RESUME_RECORD : ACTION_PAUSE_RECORD;
            this.canPause = this.recording && this.recPauseable;
            this.canSaveReplay = this.replayActive;
        }
    }

    static QuickActionState resolveQuickActionState(int flags) {
        return new QuickActionState(flags);
    }

    private static native void nativeOnNotificationAction(int action);

    public static void setNativeActionReady(boolean ready) {
        if (nativeActionReady == ready)
            return;
        nativeActionReady = ready;
        ObsFloatingControlsHost.onNativeActionReadyChanged();
    }

    static boolean isNativeActionReady() {
        return nativeActionReady;
    }

    public static int getLifecycleState() {
        return lifecycleState;
    }

    public static int getLastActionFlags() {
        return lastActionFlags;
    }

    public static String getAppLocale() {
        return appLocale;
    }

    /**
     * Transition the 4-state quick-action lifecycle (NOT_STARTED -> INITIALIZING -> READY -> SHUTTING_DOWN).
     * When entering READY, drains at most one non-expired in-process pending action.
     * When entering SHUTTING_DOWN, clears any pending action immediately.
     */
    public static void setLifecycleState(Context ctx, int state) {
        if (ctx != null)
            savedAppContext = ctx.getApplicationContext();
        final int clamped = (state < LIFECYCLE_NOT_STARTED || state > LIFECYCLE_SHUTTING_DOWN)
                ? LIFECYCLE_NOT_STARTED
                : state;
        int toDispatch = 0;
        synchronized (PENDING_ACTION_LOCK) {
            lifecycleState = clamped;
            if (clamped == LIFECYCLE_SHUTTING_DOWN || clamped == LIFECYCLE_NOT_STARTED) {
                pendingQuickAction = 0;
                pendingQuickActionAtMs = 0L;
            } else if (clamped == LIFECYCLE_READY && pendingQuickAction != 0) {
                final long age = android.os.SystemClock.elapsedRealtime() - pendingQuickActionAtMs;
                if (age >= 0L && age <= PENDING_QUICK_ACTION_TTL_MS) {
                    toDispatch = pendingQuickAction;
                }
                pendingQuickAction = 0;
                pendingQuickActionAtMs = 0L;
            }
        }
        if (savedAppContext != null)
            ObsBaseTileService.requestAllTilesRefresh(savedAppContext, false);
        if (toDispatch != 0) {
            final int action = toDispatch;
            MAIN_HANDLER.post(new Runnable() {
                @Override
                public void run() {
                    if (lifecycleState == LIFECYCLE_READY)
                        dispatchQuickAction(action);
                }
            });
        }
    }

    /**
     * Queue a single in-process pending quick action while OBS is NOT_STARTED or INITIALIZING.
     * Overwrites any older queued action to prevent double-triggers from rapid taps.
     */
    public static void queuePendingQuickAction(int actionCode, boolean trusted) {
        if (actionCode == 0)
            return;
        synchronized (PENDING_ACTION_LOCK) {
            if (lifecycleState == LIFECYCLE_SHUTTING_DOWN) {
                pendingQuickAction = 0;
                pendingQuickActionAtMs = 0L;
                return;
            }
            pendingQuickAction = actionCode;
            pendingQuickActionAtMs = android.os.SystemClock.elapsedRealtime();
            Log.i(TAG, "暂存待执行快捷动作 code=" + actionCode + " trusted=" + trusted
                    + " lifecycle=" + lifecycleState);
        }
    }

    /** Sync output action flags even when the foreground service is idle so Quick Settings tiles stay accurate. */
    public static void syncQuickTileState(Context ctx, int actionFlags) {
        if (ctx != null)
            savedAppContext = ctx.getApplicationContext();
        lastActionFlags = actionFlags;
        if (savedAppContext != null)
            ObsBaseTileService.requestAllTilesRefresh(savedAppContext, false);
    }

    /** 供 C++ 看门狗核查上次 startForeground 是否实际失败或服务已异常退出，避免跳过重试。 */
    public static boolean needsRetry() {
        return lastPromoteFailed || (!startPending && instance == null);
    }

    public static void setQuickActionsEnabled(boolean enabled) {
        if (quickActionsEnabled == enabled)
            return;
        quickActionsEnabled = enabled;
        final ObsForegroundService svc = instance;
        if (svc != null && svc.nm != null) {
            MAIN_HANDLER.post(new Runnable() {
                @Override
                public void run() {
                    final ObsForegroundService cur = instance;
                    if (cur != null && cur.nm != null) {
                        cur.nm.notify(NOTIF_ID, cur.buildNotification());
                    }
                }
            });
        }
    }

    static boolean dispatchQuickAction(int actionCode) {
        if (!nativeActionReady || lifecycleState != LIFECYCLE_READY) {
            Log.w(TAG, "忽略快捷操作 code=" + actionCode + "：nativeActionReady=" + nativeActionReady
                    + " lifecycle=" + lifecycleState);
            return false;
        }
        try {
            nativeOnNotificationAction(actionCode);
            return true;
        } catch (UnsatisfiedLinkError e) {
            Log.w(TAG, "nativeOnNotificationAction 尚未注册: " + e);
            return false;
        } catch (Throwable t) {
            Log.e(TAG, "分发快捷操作失败: " + t, t);
            return false;
        }
    }

    public static void setAppForeground(boolean active) {
        appInForeground = active;
    }

    static boolean isAppInForeground() {
        return appInForeground;
    }

    static Intent buildBringToFrontIntent(Context ctx) {
        final Context app = ctx.getApplicationContext();
        final Intent open = new Intent(Intent.ACTION_MAIN);
        open.addCategory(Intent.CATEGORY_LAUNCHER);
        open.setComponent(new ComponentName(app.getPackageName(),
                                            "org.qtproject.qt.android.bindings.QtActivity"));
        open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        return open;
    }

    public static void bringAppToFront(Context ctx) {
        if (ctx == null || appInForeground)
            return;
        bringAppToFrontForce(ctx);
    }

    public static void bringAppToFrontForce(Context ctx) {
        if (ctx == null)
            return;
        final Context app = ctx.getApplicationContext();
        final Intent open = buildBringToFrontIntent(app);
        try {
            app.startActivity(open);
        } catch (Throwable t) {
            try {
                int pf = PendingIntent.FLAG_UPDATE_CURRENT;
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                    pf |= PendingIntent.FLAG_IMMUTABLE;
                PendingIntent.getActivity(app, 199, open, pf).send();
            } catch (Throwable t2) {
                Log.w(TAG, "拉起 OBS 主界面失败: " + t + " / " + t2);
            }
        }
    }

    /** 后台快捷操作失败时发送非阻塞通知反馈，避免在后台弹出模态 Qt 对话框引发 ANR。 */
    public static void postBackgroundAlert(final Context ctx, final String title, final String text) {
        if (ctx == null)
            return;
        final Context app = ctx.getApplicationContext();
        final String safeTitle = (title == null || title.trim().isEmpty()) ? "OBS Studio" : title.trim();
        final String safeText = text == null ? "" : text.trim();
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                try {
                    NotificationManager mgr =
                            (NotificationManager) app.getSystemService(Context.NOTIFICATION_SERVICE);
                    if (mgr == null)
                        return;
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                        NotificationChannel ch = new NotificationChannel(
                                CHANNEL_ID, app.getString(R.string.obs_keepalive_channel_name),
                                NotificationManager.IMPORTANCE_LOW);
                        ch.setShowBadge(false);
                        mgr.createNotificationChannel(ch);
                    }
                    Intent open = new Intent(Intent.ACTION_MAIN);
                    open.addCategory(Intent.CATEGORY_LAUNCHER);
                    open.setComponent(new ComponentName(app.getPackageName(),
                                                        "org.qtproject.qt.android.bindings.QtActivity"));
                    open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                            | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                            | Intent.FLAG_ACTIVITY_SINGLE_TOP);
                    int pf = PendingIntent.FLAG_UPDATE_CURRENT;
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                        pf |= PendingIntent.FLAG_IMMUTABLE;
                    PendingIntent pi = PendingIntent.getActivity(app, 198, open, pf);

                    Notification.Builder b = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
                            ? new Notification.Builder(app, CHANNEL_ID)
                            : new Notification.Builder(app);
                    b.setSmallIcon(R.drawable.obs_keepalive)
                     .setContentTitle(safeTitle)
                     .setContentText(safeText)
                     .setStyle(new Notification.BigTextStyle().bigText(safeText))
                     .setAutoCancel(true)
                     .setContentIntent(pi);
                    mgr.notify(ALERT_NOTIF_ID, b.build());
                } catch (Throwable t) {
                    Log.w(TAG, "发送后台错误通知失败: " + t);
                }
            }
        });
    }

    public static void setAppLocale(String bcp47Locale) {
        appLocale = bcp47Locale == null ? "" : bcp47Locale.trim();
        ObsFloatingControlsHost.setAppLocale(appLocale);
        if (savedAppContext != null)
            ObsBaseTileService.requestAllTilesRefresh(savedAppContext, false);
        final ObsForegroundService svc = instance;
        if (svc != null && svc.nm != null) {
            new Handler(Looper.getMainLooper()).post(new Runnable() {
                @Override
                public void run() {
                    final ObsForegroundService cur = instance;
                    if (cur != null && cur.nm != null) {
                        cur.createChannel();
                        cur.nm.notify(NOTIF_ID, cur.buildNotification());
                    }
                }
            });
        }
    }

    /**
     * 起前台服务。ctx 用 applicationContext，不把 Activity 引用留在静态字段里（会漏）。
     * 返回 false 时 lastError 里有原文：Android 12+ 后台启动受限会抛
     * ForegroundServiceStartNotAllowedException —— OBS 只在用户点"开始推流/录制"时调，
     * 那一刻应用在前景，正常不会走到；真走到了就是要改触发点位的信号。
     */
    public static synchronized boolean start(Context ctx, String state) {
        return start(ctx, state, lastActionFlags);
    }

    public static synchronized boolean start(Context ctx, String state, int actionFlags) {
        if (!startService(ctx, state, actionFlags)) return false;
        nativeRequested = true;
        return true;
    }

    private static boolean startService(Context ctx, String state) {
        return startService(ctx, state, nativeRequested ? lastActionFlags : 0);
    }

    private static boolean startService(Context ctx, String state, int actionFlags) {
        if (ctx == null) {
            lastError = "start(null context)";
            Log.e(TAG, lastError);
            return false;
        }
        final Context app = ctx.getApplicationContext();
        if (!appIsForeground() && instance == null && actionFlags == 0 && "capturing".equals(state)
                && (cameraSourceActive || microphoneSourceActive)) {
            lastError = "Capture foreground service start deferred until app is foreground";
            return false;
        }
        final Intent it = new Intent(app, ObsForegroundService.class);
        it.putExtra(EXTRA_STATE, state == null ? "running" : state);
        it.putExtra(EXTRA_ACTION_FLAGS, actionFlags);
        startRequests++;
        lastState = state;
        lastActionFlags = actionFlags;
        startPending = true;
        lastPromoteFailed = false;
        try {
            app.startForegroundService(it);
            Log.i(TAG, "startForegroundService #" + startRequests + " state=" + lastState + " flags=0x"
                    + Integer.toHexString(lastActionFlags));
            return true;
        } catch (Throwable t) {
            startPending = false;
            lastPromoteFailed = true;
            lastError = "startForegroundService 抛异常: " + t;
            Log.e(TAG, lastError, t);
            return false;
        }
    }

    public static synchronized boolean stop(Context ctx) {
        if (ObsProjectionHost.projectionActive()) {
            nativeRequested = false;
            lastState = "screen-capture";
            lastActionFlags = 0;
            retypeIfNeeded();
            return true;
        }
        if (!stopService(ctx)) return false;
        nativeRequested = false;
        lastActionFlags = 0;
        return true;
    }

    private static boolean stopService(Context ctx) {
        stopRequests++;
        if (ctx == null) {
            lastError = "stop(null context)";
            return false;
        }
        try {
            ctx.getApplicationContext().stopService(new Intent(ctx.getApplicationContext(),
                                                               ObsForegroundService.class));
            Log.i(TAG, "stopService #" + stopRequests);
            return true;
        } catch (Throwable t) {
            lastError = "stopService 抛异常: " + t;
            Log.e(TAG, lastError, t);
            return false;
        }
    }

    /** 一行状态快照，给 native 的 blog 与冒烟日志用。 */
    public static synchronized String describe() {
        return "start=" + startRequests + " stop=" + stopRequests + " created=" + createdCount
               + " destroyed=" + destroyedCount + " running=" + (instance != null)
               + " state=" + lastState + " 类型=" + lastPromoteType + " wakelock=" + wakeLockHeld
               + " screenOn=" + screenKeepOnActive
               + " err=" + lastError;
    }

    public static synchronized boolean isRunning() {
        return instance != null;
    }

    public static synchronized void setKeepScreenOn(final Activity activity, final boolean keepOn) {
        desiredKeepScreenOn = keepOn;
        if (activity == null) {
            return;
        }
        final int actHash = System.identityHashCode(activity);
        if (keepOn == lastKeepScreenOnRequested && actHash == lastKeepScreenOnActivityHash &&
                screenKeepOnActive == keepOn) {
            return;
        }
        lastKeepScreenOnRequested = keepOn;
        lastKeepScreenOnActivityHash = actHash;
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                if (activity.isFinishing() || activity.isDestroyed()) {
                    return;
                }
                final Window window = activity.getWindow();
                if (window == null) {
                    return;
                }
                final boolean want = desiredKeepScreenOn;
                final boolean hasFlag =
                        (window.getAttributes().flags & WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON) != 0;
                if (want && !hasFlag) {
                    window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    Log.i(TAG, "已开启屏幕常亮 (FLAG_KEEP_SCREEN_ON)");
                } else if (!want && hasFlag) {
                    window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    Log.i(TAG, "已恢复系统自动息屏 (清除 FLAG_KEEP_SCREEN_ON)");
                }
                screenKeepOnActive = want;
            }
        });
    }

    /**
     * Re-evaluates the foreground service type when projection or capture source state changes.
     *
     * Does nothing if the service is not currently running (the next start() computes the type).
     * Posts to the main looper because callers may run on a non-main thread.
     */
    public static void retypeIfNeeded() {
        final ObsForegroundService svc = instance;
        if (svc == null) {
            Log.i(TAG, "跳过更新前台服务类型：保活服务未运行");
            return;
        }
        new Handler(Looper.getMainLooper()).post(new Runnable() {
            @Override
            public void run() {
                if (instance != svc) {
                    Log.i(TAG, "跳过更新前台服务类型：服务实例已变更");
                    return;
                }
                Log.i(TAG, "屏幕采集状态变化，重新评估前台服务类型 " + describe());
                svc.promoteToForeground();
            }
        });
    }

    /* ===================== Service 生命周期 ===================== */

    @Override
    public void onCreate() {
        super.onCreate();
        instance = this;
        createdCount++;
        nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        createChannel();
        acquireWakeLock();
        Log.i(TAG, "onCreate #" + createdCount + " " + describe());
    }

    @Override
    public int onStartCommand(Intent it, int flags, int startId) {
        final String action = (it != null) ? it.getAction() : null;
        final int quickAction = mapQuickAction(action);
        if (quickAction == 0 && it != null) {
            final String state = it.getStringExtra(EXTRA_STATE);
            if (state != null)
                lastState = state;
            if (it.hasExtra(EXTRA_ACTION_FLAGS))
                lastActionFlags = it.getIntExtra(EXTRA_ACTION_FLAGS, lastActionFlags);
        }
        /* 必须是本方法的第一件事：startForegroundService 之后 5 秒内不见 startForeground，
         * 系统直接 ANR/崩（API 26 引入的硬约束）。 */
        final boolean promoted = promoteToForeground();
        startPending = false;
        lastPromoteFailed = !promoted;
        if (!promoted) {
            stopSelf(startId);
            if (quickAction != 0) {
                Log.w(TAG, "前台服务启动失败，忽略通知栏快捷操作 action=" + action + " code=" + quickAction);
                return START_NOT_STICKY;
            }
        }
        if (quickAction != 0) {
            Log.i(TAG, "收到通知栏快捷操作 action=" + action + " code=" + quickAction);
            dispatchQuickAction(quickAction);
            synchronized (ObsForegroundService.class) {
                if (!nativeRequested && !ObsProjectionHost.projectionActive()) {
                    stopSelf(startId);
                    return START_NOT_STICKY;
                }
            }
            return START_STICKY;
        }
        /* 续体只在"档真的落定"之后跑：ensureProjectionForeground 走的就是这一发。
         * 先摘格子再跑 —— START_STICKY 重启会把 onStartCommand 再送一次（intent 可能为 null），
         * 同一发放两次续体就是去 getMediaProjection 两次，第二次必抛 IllegalStateException。 */
        final Runnable pending;
        final int pendingGen;
        synchronized (ObsForegroundService.class) {
            pending = pendingAfterPromote;
            pendingGen = pendingAfterPromoteGen;
            pendingAfterPromote = null;
            pendingAfterPromoteGen = 0;
            if (!nativeRequested && !ObsProjectionHost.projectionActive()) {
                stopSelf(startId);
                return START_NOT_STICKY;
            }
        }
        if (pending != null && promoted) {
            Log.i(TAG, "前台服务已切换为 MEDIA_PROJECTION 类型，继续获取授权");
            pending.run();
        } else if (pending != null) {
            Log.e(TAG, "切换为 MEDIA_PROJECTION 前台服务类型失败，授权流程中止");
            releaseProjectionForeground(getApplicationContext(), pendingGen);
        }
        if (!promoted) {
            return START_NOT_STICKY;
        }
        return START_STICKY;
    }

    @Override
    public void onDestroy() {
        destroyedCount++;
        startPending = false;
        releaseWakeLock();
        if (nm != null)
            nm.cancel(NOTIF_ID);
        instance = null;
        Log.i(TAG, "onDestroy #" + destroyedCount + " " + describe());
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent it) {
        return null; // 只走 startService 路径，不绑定
    }

    /* ===================== 内部 ===================== */

    /**
     * API 34+ 必须带类型，且类型要与清单里 foregroundServiceType 声明的一致，否则 SecurityException。
     *
     * 类型跟着"手上有没有投影令牌"走，而不是固定一种：Android 14+ 要求**投影在进行期间**必须由
     * 一个 mediaProjection 类型的前台服务持有，而 OBS 只有这一个保活服务（开两个就是两条常驻
     * 通知）。所以：没有投影时只报 specialUse（推流/录制的原状），有令牌时把这一位或上去。
     * 清单还声明 camera|microphone；这些类型仅在对应采集源活跃且获权时加入。
     * 清单里那条 foregroundServiceType 必须声明所有使用的类型，
     * 只改这里不改清单 = 一到录屏就 SecurityException。
     */
    private boolean promoteToForeground() {
        /* Query projectionActive() (intent or token) rather than hasProjection() because the
         * mediaProjection foreground type must be active before getMediaProjection() is called. */
        final boolean projecting = ObsProjectionHost.projectionActive();
        /* Keep the notification state label in sync with projection start/stop so the displayed
         * status matches the active foreground service type without overwriting streaming/recording
         * states. */
        if (projecting) {
            if ("running".equals(lastState) || "<idle>".equals(lastState))
                lastState = "screen-capture";
        } else if ("screen-capture".equals(lastState)) {
            lastState = "running";
        }
        final Notification n = buildNotification();
        int type = ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE;
        if (projecting)
            type |= ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION;
        String typeName = projecting ? "specialUse|mediaProjection" : "specialUse";
        boolean camera = cameraSourceActive && checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED
                && (promotedCamera || appIsForeground());
        boolean microphone = microphoneSourceActive && checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED
                && (promotedMicrophone || appIsForeground());
        if (camera) {
            type |= ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA;
            typeName += "|camera";
        }
        if (microphone) {
            type |= ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE;
            typeName += "|microphone";
        }
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                startForeground(NOTIF_ID, n, type);
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                // specialUse was introduced in API 34; camera and microphone in API 30.
                int legacyType = type & ~ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE;
                if (legacyType != 0) startForeground(NOTIF_ID, n, legacyType);
                else startForeground(NOTIF_ID, n);
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q && projecting) {
                startForeground(NOTIF_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION);
            } else {
                startForeground(NOTIF_ID, n);
            }
            lastPromoteType = Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE ? typeName :
                    Build.VERSION.SDK_INT >= Build.VERSION_CODES.R ? typeName.replace("specialUse|", "").replace("specialUse", "<default>") :
                    projecting && Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q ? "mediaProjection" : "<default>";
            promotedCamera = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && camera;
            promotedMicrophone = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && microphone;
            lastError = "<none>";
            Log.i(TAG, "startForeground 类型=" + typeName);
            return true;
        } catch (Throwable t) {
            lastError = "startForeground 抛异常: " + t;
            Log.e(TAG, lastError, t);
            return false;
        }
    }

    /* --------- Projection foreground promotion before token exchange --------- */

    /**
     * Ensures the foreground service is active with FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION
     * before running {@code after} (which calls getMediaProjection()).
     *
     * If the service is already running, promotes it on the main looper and then runs {@code after}.
     * Otherwise starts the service and stores {@code after} in {@code pendingAfterPromote} to run
     * once onStartCommand() completes foreground promotion.
     */
    public static void ensureProjectionForeground(Context ctx, int generation, Runnable after) {
        final ObsForegroundService svc;
        boolean startFailed = false;
        synchronized (ObsForegroundService.class) {
            svc = instance;
            if (svc == null) {
                pendingAfterPromote = after;
                pendingAfterPromoteGen = generation;
                if (!startService(ctx, "screen-capture")) {
                    pendingAfterPromote = null;
                    pendingAfterPromoteGen = 0;
                    Log.e(TAG, "启动投影前台服务失败，中止获取投影：" + lastError);
                    startFailed = true;
                }
            }
        }
        if (svc != null) {
            MAIN_HANDLER.post(new Runnable() {
                @Override
                public void run() {
                    if (svc.promoteToForeground())
                        after.run();
                    else {
                        Log.e(TAG, "切换为 MEDIA_PROJECTION 类型失败，中止获取投影：" + lastError);
                        releaseProjectionForeground(svc.getApplicationContext(), generation);
                    }
                }
            });
            return;
        }
        if (startFailed) {
            releaseProjectionForeground(ctx, generation);
        }
    }

    /** Discard the continuation once the projection token is established. */
    public static synchronized void projectionEstablished() {
        pendingAfterPromote = null;
        pendingAfterPromoteGen = 0;
    }

    public static void releaseProjectionForeground(Context ctx, int generation) {
        /* 先在锁外通知投影宿主更新状态，避免 ObsForegroundService.class 与 ObsProjectionHost.class 反向互等。 */
        ObsProjectionHost.projectionForegroundFailed(generation);
        synchronized (ObsForegroundService.class) {
            if (generation == 0 || pendingAfterPromoteGen == generation) {
                pendingAfterPromote = null;
                pendingAfterPromoteGen = 0;
            }
            syncAfterProjection(ctx);
        }
    }

    public static void releaseProjectionForeground(Context ctx) {
        releaseProjectionForeground(ctx, 0);
    }

    public static synchronized void projectionEnded() {
        syncAfterProjection(instance);
    }

    private static void syncAfterProjection(Context ctx) {
        if (ObsProjectionHost.projectionActive()) return;
        if (nativeRequested) retypeIfNeeded();
        else if (ctx != null) stopService(ctx);
    }

    private Context localizedContext() {
        final String tag = appLocale;
        if (tag == null || tag.isEmpty())
            return this;
        try {
            final Locale loc = Locale.forLanguageTag(tag);
            if (loc.getLanguage().isEmpty())
                return this;
            final Configuration cfg = new Configuration(getResources().getConfiguration());
            cfg.setLocale(loc);
            return createConfigurationContext(cfg);
        } catch (Throwable ignored) {
            return this;
        }
    }

    private static int mapQuickAction(String action) {
        if (INTENT_ACTION_START_STREAM.equals(action))
            return ACTION_START_STREAM;
        if (INTENT_ACTION_STOP_STREAM.equals(action))
            return ACTION_STOP_STREAM;
        if (INTENT_ACTION_START_RECORD.equals(action))
            return ACTION_START_RECORD;
        if (INTENT_ACTION_STOP_RECORD.equals(action))
            return ACTION_STOP_RECORD;
        if (INTENT_ACTION_PAUSE_RECORD.equals(action))
            return ACTION_PAUSE_RECORD;
        if (INTENT_ACTION_RESUME_RECORD.equals(action))
            return ACTION_RESUME_RECORD;
        if (INTENT_ACTION_SAVE_REPLAY.equals(action))
            return ACTION_SAVE_REPLAY;
        return 0;
    }

    private PendingIntent buildActionPendingIntent(String action, int requestCode) {
        final Intent intent = new Intent(this, ObsForegroundService.class);
        intent.setAction(action);
        int pf = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
            pf |= PendingIntent.FLAG_IMMUTABLE;
        return PendingIntent.getService(this, requestCode, intent, pf);
    }

    private String formatState(Context lctx, String state) {
        if ("streaming+recording-paused".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_streaming_recording_paused);
        if ("streaming+recording".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_streaming_recording);
        if ("streaming".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_streaming);
        if ("recording-paused".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_recording_paused);
        if ("recording".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_recording);
        if ("replay-buffer".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_replay_buffer);
        if ("capturing".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_capturing);
        if ("screen-capture".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_screen_capture);
        if ("running".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_running);
        if ("idle".equals(state) || "<idle>".equals(state))
            return lctx.getString(R.string.obs_keepalive_state_idle);
        return state == null ? "" : state;
    }

    private void createChannel() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O)
            return;
        try {
            final Context lctx = localizedContext();
            NotificationChannel ch = new NotificationChannel(
                    CHANNEL_ID, lctx.getString(R.string.obs_keepalive_channel_name),
                    NotificationManager.IMPORTANCE_LOW);
            ch.setDescription(lctx.getString(R.string.obs_keepalive_channel_description));
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        } catch (Throwable t) {
            lastError = "建通知渠道失败: " + t;
            Log.e(TAG, lastError, t);
        }
    }

    private Notification buildNotification() {
        /* 点通知回到 Qt 主界面。QtActivity 类名写死在 Qt 的 bindings 包里，
         * 换启动 Activity 只需改清单，这里按 component 名解析就跟着变。 */
        PendingIntent pi = null;
        try {
            Intent open = new Intent(Intent.ACTION_MAIN);
            open.addCategory(Intent.CATEGORY_LAUNCHER);
            open.setComponent(new ComponentName(getPackageName(),
                                                "org.qtproject.qt.android.bindings.QtActivity"));
            open.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK
                    | Intent.FLAG_ACTIVITY_REORDER_TO_FRONT
                    | Intent.FLAG_ACTIVITY_SINGLE_TOP);
            int pf = PendingIntent.FLAG_UPDATE_CURRENT;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S)
                pf |= PendingIntent.FLAG_IMMUTABLE; // API 31+ requires an explicit mutability flag for PendingIntent.
            pi = PendingIntent.getActivity(this, 0, open, pf);
        } catch (Throwable t) {
            Log.w(TAG, "创建通知点击 PendingIntent 失败（不影响通知展示）: " + t);
        }

        final Context lctx = localizedContext();
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            b = new Notification.Builder(this, CHANNEL_ID);
        } else {
            b = new Notification.Builder(this);
        }
        b.setSmallIcon(R.drawable.obs_keepalive)
         .setContentTitle(lctx.getString(R.string.obs_keepalive_notification_title))
         .setContentText(lctx.getString(R.string.obs_keepalive_notification_text, formatState(lctx, lastState)))
         .setOngoing(true)
         .setOnlyAlertOnce(true)
         .setShowWhen(false)
         .setCategory(Notification.CATEGORY_SERVICE);
        if (pi != null)
            b.setContentIntent(pi);

        /* 通知栏快捷操作（最多 3 个按钮，兼容各 OEM 通知栏折叠展示）：
         *   1) 开始/停止直播
         *   2) 开始/停止录制
         *   3) 回放缓存开启时显示“保存回放”；否则若当前录制支持暂停则显示“暂停/恢复录制” */
        if (nativeActionReady && quickActionsEnabled) {
            final QuickActionState qa = resolveQuickActionState(lastActionFlags);

            final String streamLabel = lctx.getString(qa.streaming
                    ? R.string.obs_keepalive_action_stop_stream
                    : R.string.obs_keepalive_action_start_stream);
            b.addAction(new Notification.Action.Builder(
                    null, streamLabel,
                    buildActionPendingIntent(
                            qa.streamAction == ACTION_STOP_STREAM
                                    ? INTENT_ACTION_STOP_STREAM : INTENT_ACTION_START_STREAM,
                            qa.streamAction == ACTION_STOP_STREAM ? 111 : 101)).build());

            final String recordLabel = lctx.getString(qa.recording
                    ? R.string.obs_keepalive_action_stop_record
                    : R.string.obs_keepalive_action_start_record);
            b.addAction(new Notification.Action.Builder(
                    null, recordLabel,
                    buildActionPendingIntent(
                            qa.recordAction == ACTION_STOP_RECORD
                                    ? INTENT_ACTION_STOP_RECORD : INTENT_ACTION_START_RECORD,
                            qa.recordAction == ACTION_STOP_RECORD ? 112 : 102)).build());

            if (qa.canSaveReplay) {
                final String replayLabel = lctx.getString(R.string.obs_keepalive_action_save_replay);
                b.addAction(new Notification.Action.Builder(
                        null, replayLabel, buildActionPendingIntent(INTENT_ACTION_SAVE_REPLAY, 104)).build());
            } else if (qa.canPause) {
                final String pauseLabel = lctx.getString(qa.recPaused
                        ? R.string.obs_keepalive_action_resume_record
                        : R.string.obs_keepalive_action_pause_record);
                b.addAction(new Notification.Action.Builder(
                        null, pauseLabel,
                        buildActionPendingIntent(
                                qa.pauseAction == ACTION_RESUME_RECORD
                                        ? INTENT_ACTION_RESUME_RECORD : INTENT_ACTION_PAUSE_RECORD,
                                qa.pauseAction == ACTION_RESUME_RECORD ? 113 : 103)).build());
            }
        }
        return b.build();
    }

    private void acquireWakeLock() {
        try {
            PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
            wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, WAKELOCK_TAG);
            wakeLock.setReferenceCounted(false);
            wakeLock.acquire();
            wakeLockHeld = true;
            Log.i(TAG, "已获取 PARTIAL_WAKE_LOCK");
        } catch (Throwable t) {
            lastError = "获取 WakeLock 失败: " + t;
            Log.e(TAG, lastError, t);
        }
    }

    private void releaseWakeLock() {
        wakeLockHeld = false;
        if (wakeLock == null)
            return;
        try {
            if (wakeLock.isHeld())
                wakeLock.release();
        } catch (Throwable t) {
            Log.w(TAG, "释放 WakeLock 失败: " + t);
        }
        wakeLock = null;
    }
}
