/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Screen capture consent and MediaProjection host.
 *
 * MediaProjection is a one-time token delivered via onActivityResult rather than a queryable
 * runtime permission. ObsProjectionConsentActivity receives the system consent result and hands
 * it to this host, which manages the token, VirtualDisplay session, and diagnostics for native
 * code and ObsForegroundService.
 *
 * Lifecycle invariants:
 *   1) Issuing a second MediaProjection token revokes the previous token and triggers its onStop()
 *      callback shortly after. requestConsent() returns 0 when a token is already held to avoid
 *      re-prompting, and onStop() checks token identity so a stale callback cannot clear a newer
 *      token.
 *   2) On Android 14+, a foreground service with FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION must be
 *      active before MediaProjectionManager.getMediaProjection() is called, otherwise it throws
 *      SecurityException. The sequence is therefore: consent -> promote FGS -> getMediaProjection().
 *      Stopping from the system notification clears state via onStop().
 *
 * Threading: Activity callbacks run on the main thread; static entry points called from native
 * (Qt GUI thread) are synchronized, and requestConsent() returns immediately without blocking.
 */
package com.obsproject.studio;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;
import android.view.Surface;

public final class ObsProjectionHost {
    static final String TAG = "OBS-screen";
    static final String EXTRA_CONSENT_GENERATION = "consent_generation";

    /** 唯一的那份投影令牌。只在主线程写，别的线程读 —— volatile 够，因为没人拿它做复合判断。 */
    private static volatile MediaProjection projection;

    /**
     * Pending-projection intent flag. Combined with {@code projection}, it tells the keep-alive
     * service when to include {@code FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION}. The requirement is
     * enforced by {@code getMediaProjection()} itself rather than {@code createVirtualDisplay()},
     * so this flag bridges the interval between consent and token creation. Set on consent approval
     * and cleared when projection stops or token exchange fails.
     */
    private static volatile boolean wantProjection;
    private static volatile boolean consentRequestPending;

    /** 同意框是系统那个 Activity，结果只给一次；令牌交换要在服务改档之后跑，所以管理器存静态。 */
    private static volatile MediaProjectionManager sMpm;

    /** 只给诊断用，形状与 ObsPermissionHost/ObsForegroundService 里那几个计数器一致 */
    private static volatile int consentRequests = 0;
    private static volatile int consentResults = 0;
    private static volatile int lastResultCode = -1;
    private static volatile String lastAction = "<none>";
    private static volatile String lastError = "<none>";

    /** Identifies the outstanding system prompt across Activity recreation. Guarded by the class monitor. */
    private static int consentGen = 0;
    private static long pendingActivityLaunchMs;

    private ObsProjectionHost() {}

    private static native void nativeOnProjectionChanged();

    private static void notifyProjectionChanged() {
        try {
            nativeOnProjectionChanged();
        } catch (UnsatisfiedLinkError ignored) {
            // A native host without the callback continues to check projection state.
        }
    }

    /* ===================== 给 native / 别的组件用的静态口 ===================== */

    /**
     * 起一次系统同意框。返回 0=令牌本来就有，1=已发起（结果异步，调用方之后再现读 hasProjection()），
     * -1=失败（拿不到 Context 或 startActivity 抛异常）。
     *
     * 这一格返回三态而不是布尔：libobs 那条总线的 obs_android_screen_request_consent() 就是三态，
     * 形状抄 ObsPermissionHost.requestCamera() —— 调用方（采集源的属性页）要能把"已经在路上"
     * 与"这机器上根本起不来"说成两句话。
     *
     * ctx 用 applicationContext 也够（不像 requestCamera 非要 Activity，因为这里不是
     * requestPermissions），所以补了 NEW_TASK。
     */
    public static synchronized int requestConsent(Context ctx) {
        if (projection != null) {
            lastAction = "已持有 MediaProjection 授权，无需重复请求";
            Log.i(TAG, lastAction);
            return 0;
        }
        long now = SystemClock.elapsedRealtime();
        // Android may drop a background Activity launch. Only expire requests
        // whose proxy never opened. A visible system prompt can wait indefinitely.
        if (consentRequestPending &&
            (pendingActivityLaunchMs == 0 || now - pendingActivityLaunchMs < 3000))
            return 1;
        if (ctx == null) {
            lastError = "requestConsent(null context)";
            Log.e(TAG, lastError);
            return -1;
        }
        consentRequestPending = true;
        pendingActivityLaunchMs = now;
        consentRequests++;
        try {
            Intent it = new Intent(ctx.getApplicationContext(), ObsProjectionConsentActivity.class);
            it.putExtra(EXTRA_CONSENT_GENERATION, ++consentGen);
            it.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            ctx.getApplicationContext().startActivity(it);
            lastAction = "已启动授权代理 Activity，等待系统确认";
            Log.i(TAG, lastAction);
            return 1;
        } catch (Throwable t) {
            consentRequestPending = false;
            lastError = "startActivity(ObsProjectionConsentActivity) 抛异常: " + t;
            Log.e(TAG, lastError, t);
            return -1;
        }
    }

    /** 有没有可用的令牌 —— 这是"能不能建 VirtualDisplay"的唯一判据。 */
    public static synchronized boolean hasProjection() {
        return projection != null;
    }

    /** Returns the active MediaProjection token for VirtualDisplay and playback audio capture; this host retains stop ownership. */
    public static synchronized MediaProjection getProjection() {
        return projection;
    }

    static void recordAction(String action) {
        lastAction = action;
    }

    static void recordError(String error) {
        lastError = error;
    }

    /* ===================== Projection surface lifecycle ===================== */

    /**
     * The capture surface shares the token lifecycle to avoid leaving an active VirtualDisplay
     * after the token is released. The Surface is created on the native side via
     * ANativeWindow_toSurface from an AImageReader window and retained here while the
     * VirtualDisplay is active.
     */
    private static volatile ObsProjectionSession<Surface> session;
    private static volatile Surface captureSurface;
    private static volatile int captureFps = 0;

    private static void applySurfaceFrameRate(Surface s, int fps) {
        if (s == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.R)
            return;
        try {
            final float rate = fps > 0 ? (float) fps : 0.0f;
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                s.setFrameRate(rate, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT,
                        Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
            } else {
                s.setFrameRate(rate, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT);
            }
        } catch (Throwable t) {
            Log.w(TAG, "Surface.setFrameRate(" + fps + ") ignored: " + t.getMessage());
        }
    }

    public static synchronized void setCaptureFrameRate(int fps) {
        captureFps = Math.max(0, fps);
        if (captureSurface != null)
            applySurfaceFrameRate(captureSurface, captureFps);
    }

    public static float getDisplayRefreshRate(Context context) {
        if (context == null)
            return 0f;
        try {
            android.hardware.display.DisplayManager dm =
                    (android.hardware.display.DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
            android.view.Display d = (dm == null) ? null : dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
            if (d != null) {
                float rate = d.getRefreshRate();
                if (rate >= 1.0f && Float.isFinite(rate))
                    return rate;
            }
        } catch (Throwable t) {
            Log.w(TAG, "getDisplayRefreshRate failed: " + t.getMessage());
        }
        return 0f;
    }

    /* ===================== 触摸光标显示（系统 show_touches） ===================== */

    private static final String SETTING_SHOW_TOUCHES = "show_touches";
    private static boolean touchCursorOwned = false;
    private static boolean touchCursorWriteBlocked = false;
    private static int touchCursorSavedValue = 0;
    private static Context touchCursorAppCtx;

    public static synchronized boolean canControlTouchCursor(Context ctx) {
        if (ctx == null || touchCursorWriteBlocked)
            return false;
        return ctx.getApplicationContext().checkSelfPermission(android.Manifest.permission.WRITE_SECURE_SETTINGS)
                == PackageManager.PERMISSION_GRANTED;
    }

    public static synchronized int getTouchCursorState(Context ctx) {
        if (ctx == null)
            return -1;
        try {
            return Settings.System.getInt(ctx.getApplicationContext().getContentResolver(), SETTING_SHOW_TOUCHES, 0);
        } catch (Throwable t) {
            Log.w(TAG, "getTouchCursorState 失败: " + t.getMessage());
            return -1;
        }
    }

    public static synchronized boolean setTouchCursorEnabled(Context ctx, boolean enable) {
        if (ctx == null)
            return false;
        final Context app = ctx.getApplicationContext();
        touchCursorAppCtx = app;
        if (!enable) {
            restoreTouchCursor(app);
            return true;
        }
        if (getTouchCursorState(app) == 1 && !touchCursorOwned) {
            Log.i(TAG, "触摸光标：系统点按反馈已处于开启状态，保持用户设置");
            return true;
        }
        if (!canControlTouchCursor(app)) {
            Log.i(TAG, "触摸光标：无法自动控制 show_touches（缺少权限或被系统版本限制），请在开发者选项中手动开启“显示点按操作反馈”");
            return false;
        }
        try {
            if (!touchCursorOwned) {
                touchCursorSavedValue = Settings.System.getInt(app.getContentResolver(), SETTING_SHOW_TOUCHES, 0);
            }
            Settings.System.putInt(app.getContentResolver(), SETTING_SHOW_TOUCHES, 1);
            touchCursorOwned = true;
            Log.i(TAG, "触摸光标：已自动开启系统点按反馈（原值=" + touchCursorSavedValue + "）");
            return true;
        } catch (SecurityException se) {
            touchCursorWriteBlocked = true;
            Log.w(TAG, "触摸光标：系统拒绝写入 show_touches=1（Android 16+ 限制非系统应用修改此项），请前往开发者选项手动开启: " + se.getMessage());
            return false;
        } catch (Throwable t) {
            Log.w(TAG, "触摸光标：写入 show_touches=1 失败: " + t.getMessage());
            return false;
        }
    }

    private static synchronized void restoreTouchCursor(Context ctx) {
        if (!touchCursorOwned)
            return;
        final Context app = (ctx != null) ? ctx.getApplicationContext() : touchCursorAppCtx;
        touchCursorOwned = false;
        if (app == null || !canControlTouchCursor(app))
            return;
        try {
            Settings.System.putInt(app.getContentResolver(), SETTING_SHOW_TOUCHES, touchCursorSavedValue);
            Log.i(TAG, "触摸光标：已还原系统点按反馈为 " + touchCursorSavedValue);
        } catch (Throwable t) {
            Log.w(TAG, "触摸光标：还原 show_touches 失败: " + t.getMessage());
        }
    }

    public static synchronized boolean openDeveloperOptions(Context ctx) {
        if (ctx == null)
            return false;
        final Context app = ctx.getApplicationContext();
        try {
            Intent it = new Intent(Settings.ACTION_APPLICATION_DEVELOPMENT_SETTINGS);
            android.os.Bundle args = new android.os.Bundle();
            args.putString(":settings:fragment_args_key", SETTING_SHOW_TOUCHES);
            it.putExtra(":settings:fragment_args_key", SETTING_SHOW_TOUCHES);
            it.putExtra(":settings:show_fragment_args", args);
            it.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            app.startActivity(it);
            return true;
        } catch (ActivityNotFoundException ignored) {
            try {
                Intent fallback = new Intent(Settings.ACTION_SETTINGS);
                fallback.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                app.startActivity(fallback);
                return true;
            } catch (Throwable t) {
                Log.w(TAG, "打开系统设置失败: " + t.getMessage());
                return false;
            }
        } catch (Throwable t) {
            Log.w(TAG, "打开开发者选项失败: " + t.getMessage());
            return false;
        }
    }

    private static android.view.Display defaultDisplay(Context ctx) {
        if (ctx == null)
            return null;
        final DisplayManager dm = (DisplayManager) ctx.getApplicationContext().getSystemService(
            Context.DISPLAY_SERVICE);
        return (dm == null) ? null : dm.getDisplay(android.view.Display.DEFAULT_DISPLAY);
    }

    /**
     * Measures {width, height, dpi, rotation} in a single pass for {@link #captureSize(Context)}.
     *
     * Display.Mode reports the panel's natural physical orientation, so falling back to Mode
     * requires swapping dimensions according to getRotation(). Current logical display dimensions
     * are queried from Display.getRealSize() with MaximumWindowMetrics (API 30+) and rotated
     * Display.Mode as fallbacks.
     */
    private static int[] measureCapture(Context ctx) {
        final android.view.Display d = defaultDisplay(ctx);
        if (d == null) {
            lastError = "measureCapture：获取默认显示设备失败（DISPLAY_SERVICE 为空）";
            Log.e(TAG, lastError);
            return new int[] { 0, 0, 0, 0 };
        }

        int w = 0, h = 0, mw = 0, mh = 0, bwm = 0, bhm = 0;
        final int rot = d.getRotation();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            final android.view.Display.Mode m = d.getMode();
            if (m != null) {
                mw = m.getPhysicalWidth();
                mh = m.getPhysicalHeight();
            }
        }
        /* Display.Mode reports unrotated panel pixels and does not account for panel installOrientation
         * (common on tablets whose physical panel is portrait with ROTATION_90/270 installOrientation).
         * Display.getRealSize() reads DisplayInfo.logicalWidth/Height directly in the display's true
         * current orientation (unaffected by wm density or OBS's sensorLandscape activity orientation).
         * MaximumWindowMetrics (API 30+) is queried as fallback and for diagnostic comparison because
         * some Android 11-16 ROMs constrain ApplicationContext/DisplayContext WindowMetrics to the
         * app's locked orientation while OBS is in the background. */
        android.graphics.Point rs = new android.graphics.Point();
        d.getRealSize(rs);
        if (rs.x > 0 && rs.y > 0) {
            w = rs.x;
            h = rs.y;
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            try {
                final Context displayCtx = ctx.getApplicationContext().createDisplayContext(d);
                final android.view.WindowManager wm =
                    (android.view.WindowManager) displayCtx.getSystemService(Context.WINDOW_SERVICE);
                if (wm != null) {
                    final android.graphics.Rect bounds = wm.getMaximumWindowMetrics().getBounds();
                    bwm = bounds.width();
                    bhm = bounds.height();
                    if ((w <= 0 || h <= 0) && bwm > 0 && bhm > 0) {
                        w = bwm;
                        h = bhm;
                    }
                }
            } catch (Throwable t) {
                Log.w(TAG, "getMaximumWindowMetrics 失败: " + t);
            }
        }
        if ((w <= 0 || h <= 0) && mw > 0 && mh > 0) {
            w = mw;
            h = mh;
            if (rot == android.view.Surface.ROTATION_90 || rot == android.view.Surface.ROTATION_270) {
                final int t = w;
                w = h;
                h = t;
            }
        }

        android.util.DisplayMetrics dm = new android.util.DisplayMetrics();
        d.getRealMetrics(dm);
        /* Log only when measured parameters change; native capture sources poll once per second. */
        final int dpi = dm.densityDpi;
        if (w != lastMeasured[0] || h != lastMeasured[1] || dpi != lastMeasured[2] || rot != lastMeasured[3]) {
            lastMeasured = new int[] { w, h, dpi, rot };
            Log.i(TAG, "屏幕采集参数测量：maxMetrics=" + bwm + "x" + bhm + "，getRealSize=" + rs.x + "x" + rs.y
                               + "，mode=" + mw + "x" + mh + "，旋转=" + rot + " -> " + w + "x" + h + "@" + dpi + "dpi");
        }
        return new int[] { w, h, dpi, rot };
    }

    /** 上一次量到的 {宽, 高, dpi, 旋转档}，只给上面那行日志判"要不要说"。 */
    private static int[] lastMeasured = new int[4];

    /**
     * Queries {width, height, dpi, rotation} in a single JNI round-trip.
     * Native capture sources poll this once per second to detect rotation or size changes.
     */
    public static synchronized int[] captureSize(Context ctx) {
        final int[] displaySize = measureCapture(ctx);
        return session == null ? displaySize : session.captureSize(displaySize);
    }

    /**
     * Attach a capture surface, creating at most one mirrored display per consent.
     * On scene activation or rotation, reuse it via resize()/setSurface().
     * Return the consent generation on success, or zero on failure.
     * A video-only restart can require the generation that owns its audio session.
     */
    public static synchronized int startCapture(Context ctx, Surface s, int w, int h, int dpi,
                                                int expectedGeneration) {
        if (projection == null || (expectedGeneration != 0 && expectedGeneration != consentGen)) {
            lastError = "startCapture：屏幕共享授权已失效或变更";
            Log.e(TAG, lastError);
            return 0;
        }
        if (s == null || w <= 0 || h <= 0) {
            lastError = "startCapture：参数不成立 surface=" + s + " " + w + "x" + h;
            Log.e(TAG, lastError);
            return 0;
        }
        if (captureSurface != null && captureSurface != s) {
            lastError = "已有屏幕源正在采集，请复用已有源，或停用它再启用另一屏幕源";
            return 0;
        }
        try {
            // Android 14+: one createVirtualDisplay per consent, including scene reactivation.
            // Resizing/replacing an ImageReader must reuse that display.
            session.attach(s, w, h, (dpi > 0) ? dpi : 160);
            applySurfaceFrameRate(s, captureFps);
        } catch (Throwable t) {
            final String error = "屏幕投影启动失败: " + t + "。请停用并重新启用屏幕源，重新授权共享。";
            lastError = error;
            Log.e(TAG, lastError, t);
            // A failed create may already consume the token. Never retry it in a loop.
            stopProjection("投影面创建或重接失败");
            lastError = error;
            return 0;
        }
        lastError = "<none>";
        lastAction = "VirtualDisplay 已创建 " + w + "x" + h + "@" + dpi;
        Log.i(TAG, lastAction);
        captureSurface = s;
        return consentGen;
    }

    /** Pause delivery while retaining the one display allocated to this consent. */
    public static synchronized void stopCapture(String why, int expectedGeneration) {
        if (captureSurface == null || expectedGeneration != consentGen)
            return;
        try {
            if (session != null) session.detach();
        } catch (Throwable t) {
            lastError = "VirtualDisplay.setSurface(null) 失败: " + t;
            Log.e(TAG, lastError, t);
            stopProjection("暂停投影面失败");
        }
        releaseCaptureSurface();
        Log.i(TAG, "投影面已暂停，保留同一授权的显示（" + why + "）");
    }

    private static void releaseCaptureSurface() {
        Surface old = captureSurface;
        captureSurface = null;
        if (old != null) old.release();
    }

    private static void releaseDisplay() {
        ObsProjectionSession<Surface> old = session;
        session = null;
        try {
            if (old != null) old.release();
        } catch (Throwable t) {
            Log.e(TAG, "释放投影显示失败", t);
        } finally {
            releaseCaptureSurface();
        }
    }

    public static synchronized String captureError() {
        return lastError;
    }

    /** 投影面在不在（诊断用；真正的采集判据还是 hasProjection()）。 */
    public static synchronized boolean hasCapture() {
        return session != null && session.isAttached();
    }

    /**
     * Releases the active MediaProjection token and display (invoked when the last screen capture
     * source is destroyed). Idempotent: returns false if neither a token nor a pending consent
     * exists.
     */
    public static boolean stopProjection(String why) {
        final MediaProjection toStop;
        synchronized (ObsProjectionHost.class) {
            if (projection == null && !wantProjection && !consentRequestPending)
                return false;
            ++consentGen;
            consentRequestPending = false;
            restoreTouchCursor(null);
            releaseDisplay();
            toStop = projection;
            projection = null;
            wantProjection = false; // 意图位跟着一起落，否则保活服务会一直白占 mediaProjection 那一档
            lastAction = "MediaProjection 投影已释放（" + why + "）";
            Log.i(TAG, lastAction);
        }
        if (toStop != null) {
            try {
                toStop.stop();
            } catch (Throwable t) {
                lastError = "MediaProjection.stop() 抛异常: " + t;
                Log.e(TAG, lastError, t);
            }
        }
        ObsForegroundService.projectionEnded();
        notifyProjectionChanged();
        return true;
    }

    /**
     * Reports whether the foreground service needs the mediaProjection type.
     * Checks both {@code wantProjection} and {@code projection} because the foreground type must
     * be active before {@code getMediaProjection()} is called.
     */
    public static boolean projectionActive() {
        return wantProjection || projection != null;
    }

    /** 一行状态快照，进 native 的 blog。 */
    public static synchronized String describe() {
        /* Log resultCode as a human-readable string because Activity.RESULT_OK == -1 matches
         * the initial sentinel value of lastResultCode. */
        String verdict;
        if (consentResults == 0)
            verdict = "未收到结果";
        else if (lastResultCode == Activity.RESULT_OK)
            verdict = "RESULT_OK";
        else if (lastResultCode == Activity.RESULT_CANCELED)
            verdict = "RESULT_CANCELED";
        else
            verdict = "其它";
        return "令牌=" + (projection != null ? "有" : "无") + " 意图=" + (wantProjection ? "要投影" : "无")
               + " 面=" + (session != null && session.hasDisplay() ? (session.isAttached() ? "已建" : "暂停") : "无") + " 发起=" + consentRequests + " 收到结果=" + consentResults
               + " 最后一次 resultCode=" + verdict + "(" + lastResultCode + ")"
               + " 动作=" + lastAction + " 错误=" + lastError;
    }

    /* ===================== 透明授权代理 Activity 回调 coordination ===================== */

    static synchronized boolean beginConsentActivity(int generation) {
        if (consentGen == 0 && generation != 0) {
            consentGen = generation;
            consentRequestPending = true;
        }
        if (generation != consentGen || !consentRequestPending || projection != null)
            return false;
        pendingActivityLaunchMs = 0;
        return true;
    }

    static synchronized MediaProjectionManager acquireProjectionManager(Context app, int generation) {
        /* 用 applicationContext 拿管理器：代理 Activity 收完结果就 finish，
         * 而令牌交换排在服务改档之后（那一刻实例可能已经离场），静态字段不能握着 Activity 的 Context。 */
        sMpm = (MediaProjectionManager) app.getSystemService(Context.MEDIA_PROJECTION_SERVICE);
        if (sMpm == null) {
            lastError = "获取 MediaProjectionManager 失败，当前设备可能不支持屏幕采集";
            abortConsent(generation);
            Log.e(TAG, lastError);
            return null;
        }
        return sMpm;
    }

    static void onConsentLaunchFailed(int generation, Throwable t) {
        lastError = "发起系统录屏授权请求时发生异常: " + t;
        abortConsent(generation);
        Log.e(TAG, lastError, t);
    }

    static void onConsentActivityResult(Context app, int generation, int resultCode, Intent data) {
        final boolean startFgs;
        final boolean notify;
        synchronized (ObsProjectionHost.class) {
            if (generation != consentGen || !consentRequestPending || wantProjection)
                return;
            consentResults++;
            lastResultCode = resultCode;
            if (resultCode != Activity.RESULT_OK || data == null) {
                lastAction = "用户取消或拒绝了屏幕采集授权";
                Log.i(TAG, lastAction);
                notify = consentRequestFailedLocked();
                startFgs = false;
            } else {
                wantProjection = true;
                // Android requires this foreground service type before exchanging the result for a token.
                Log.i(TAG, "已获取屏幕录制授权，正在更新前台服务类型以创建投影对象");
                startFgs = true;
                notify = true;
            }
        }
        if (startFgs) {
            ObsForegroundService.ensureProjectionForeground(
                app, generation, () -> takeToken(app, resultCode, data, generation));
        }
        if (notify) {
            notifyProjectionChanged();
        }
    }

    /**
     * Exchanges the consent result for a MediaProjection token.
     * Android 14+ enforces FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION inside
     * MediaProjectionManager.getMediaProjection() (throwing SecurityException otherwise),
     * so foreground promotion must complete before calling this method.
     */
    private static void takeToken(Context app, int resultCode, Intent data, int generation) {
        boolean established = false;
        boolean gaveUp = false;
        synchronized (ObsProjectionHost.class) {
            if (generation != consentGen || !consentRequestPending)
                return;
            try {
                MediaProjection p = sMpm.getMediaProjection(resultCode, data);
                if (p == null) {
                    lastError = "getMediaProjection 返回 null";
                    Log.e(TAG, lastError);
                    giveUpTokenLocked("getMediaProjection 返回 null");
                    gaveUp = true;
                } else {
                    /* Verify token identity in onStop() before clearing state: when a replacement
                     * token is issued, the system revokes the previous token asynchronously and a
                     * stale onStop() must not clear the new token or downgrade the FGS type. */
                    final MediaProjection mine = p;
                    p.registerCallback(new MediaProjection.Callback() {
                        @Override
                        public void onCapturedContentResize(int width, int height) {
                            synchronized (ObsProjectionHost.class) {
                                if (projection != mine || session == null) return;
                                if (session.contentResized(width, height))
                                    Log.i(TAG, "采集内容尺寸=" + width + "x" + height +
                                        "；采集源将按内容比例重接现有投影显示");
                            }
                            // Native polls captureSize(). It replaces its Surface and reuses the
                            // same VirtualDisplay, applying the user's 1080p/native size limit.
                        }

                        @Override
                        public void onStop() {
                            final boolean current;
                            final String line;
                            synchronized (ObsProjectionHost.class) {
                                current = (projection == mine);
                                if (current) {
                                    restoreTouchCursor(null);
                                    releaseDisplay();
                                    projection = null;
                                    wantProjection = false;
                                    lastAction = "系统已停止 MediaProjection 会话（onStop）";
                                    line = lastAction;
                                } else {
                                    line = "这份 onStop 不是现在手里那一份令牌 ⇒ 忽略，不动现在的态"
                                           + "（两种来源：换发时被系统顶掉的旧令牌，或我们主动交还、格子已清空的那一份）";
                                }
                            }
                            if (current) {
                                Log.w(TAG, line);
                                ObsForegroundService.projectionEnded();
                                notifyProjectionChanged();
                            } else {
                                Log.i(TAG, line);
                            }
                        }
                    }, null);
                    final boolean recreateOnResize = Build.VERSION.SDK_INT < Build.VERSION_CODES.UPSIDE_DOWN_CAKE;
                    session = new ObsProjectionSession<>((surface, width, height, density) -> {
                        final VirtualDisplay vd = mine.createVirtualDisplay("obs-screen", width, height, density,
                            DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR, surface, null, null);
                        if (vd == null) return null;
                        return new ObsProjectionSession.Display<Surface>() {
                            public void resize(int w, int h, int dpi) { vd.resize(w, h, dpi); }
                            public void surface(Surface target) { vd.setSurface(target); }
                            public void release() { vd.release(); }
                        };
                    }, recreateOnResize);
                    projection = p;
                    consentRequestPending = false;
                    lastAction = "已获取 MediaProjection 授权（API " + Build.VERSION.SDK_INT + "）";
                    Log.i(TAG, lastAction + " " + describe());
                    established = true;
                }
            } catch (Throwable t) {
                lastError = "取令牌/registerCallback 抛异常: " + t;
                Log.e(TAG, lastError, t);
                giveUpTokenLocked("取令牌抛异常");
                gaveUp = true;
            }
        }
        if (established) {
            /* Clear the pending-projection continuation once the token is established so later
             * projection failures do not stop an active streaming/recording keep-alive service. */
            ObsForegroundService.projectionEstablished();
        } else if (gaveUp) {
            ObsForegroundService.releaseProjectionForeground(app, generation);
            notifyProjectionChanged();
        }
    }

    /** 同意已经给了、令牌却没拿到：先在锁内落回状态，释放锁后再通知前台服务。 */
    private static void giveUpTokenLocked(String why) {
        projection = null;
        wantProjection = false;
        consentRequestPending = false;
        Log.w(TAG, "屏幕投影已中止（" + why + "），已更新前台服务状态");
    }

    private static boolean consentRequestFailedLocked() {
        final boolean changed = wantProjection;
        wantProjection = false;
        consentRequestPending = false;
        return changed;
    }

    static void abortConsent(int generation) {
        final boolean changed;
        synchronized (ObsProjectionHost.class) {
            if (generation != consentGen)
                return;
            changed = consentRequestFailedLocked();
        }
        if (changed) notifyProjectionChanged();
    }

    static void projectionForegroundFailed(int generation) {
        final boolean changed;
        synchronized (ObsProjectionHost.class) {
            if ((generation != 0 && generation != consentGen) || !consentRequestPending)
                return;
            changed = consentRequestFailedLocked();
        }
        if (changed) notifyProjectionChanged();
    }
}
